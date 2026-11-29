/* The Meets / On's Bluetooth module, as the firmware's own driver uses it (ARM code at 2019c4b4.. in the On Magic v058).
 *
 * The module does the Bluetooth service by itself (GATT service FFF0: FFF1 notifies, FFF2 is written): the firmware only names it,
 * switches advertising on and passes data through. This is that module's side of the SPI port at C0080000 (MeetsCore.on_module gives
 * each byte the firmware sends and takes the byte that comes back). Worked out on the PC from the driver's code, 2026-11-21; the chip
 * itself is not identified.
 *
 * On the wire, one frame after the other (the select line, GPIO 0x3C, is low for a frame; the frames tell their own length):
 *   reg | 1, then 2 bytes back          read a 16-bit register, high byte first.
 *                                       0x0A = status: 0x4000 busy, 0x8040 just switched on, 0x8400 running,
 *                                              0x0004 a central is connected (the game answers a read request only then:
 *                                              routine 2019df44 sets its flag F801393C, which 2000e0cc checks; 2026-11-21)
 *                                       0x08 = bits 6-11: the length of the message that waits for the firmware
 *   0x20 | reg | 1, then 2 bytes        write a register (the driver writes 0x0010 to 4 and 6 after taking a message)
 *   0xA0 | n, then n bytes              a message for the module (n = 0 stands for 32)
 *   0x60 | n, then n bytes back         n bytes of the message that waits (the driver's buffer overflows above 36: never more than 32)
 * Messages from the firmware:
 *   25 38 01 00, then 55 01 00 00 <address> <value> four times     start-up: 00608048 = FFFB, 00201F14 = 0, 00201E9C = 0, 00200384 = 1.
 *                                       The status goes from 0x8040 to 0x8400 when 00200384 is written. The two oldest builds (Meets
 *                                       Fairy v030, Magic v031) send no 25 38 first and write only the first and the last word:
 *                                       counting four writes, as this did until 24 November, left them waiting, and they gave up
 *                                       after four tries of 7 s without ever advertising (found with the owner's Meets Fairy save
 *                                       on the PC; with the address rule all 12 builds name the module and switch advertising on)
 *   55 <w> 00 00 <address> <w words>    in general: w 32-bit words into the module's memory. More than one frame long when w is
 *                                       above 6: the frames that follow are the rest of the block, not messages.
 *   the CAMERA item (and whatever else uses the game's second driver, 2019f84c in the On Wonder Garden v063; found 2026-11-28):
 *                                       after a reset it loads a program into the module instead: 00201F14 = 0, 00201E9C = 0, 0x900
 *                                       bytes to 00200500 in blocks of 16 words, 00201F80 = 00200500 (run it), waits up to 2 s for
 *                                       status 0x8000; then 0x1500 bytes to 00200500, 00701018 = 0, 00201F80 = 0, waits for status
 *                                       0x8400. With no answer it printed "BLE Initial Fail" and waited for ever (the game hung at
 *                                       READY?). After that it only listens: 01 1D 20 01 25 (receiver test, channel 37) for 10 s,
 *                                       01 1F 20 00 (test end); nothing is answered here, and the game takes its picture.
 *   25 31 <n> <name>                    the name to advertise ("TMGC_meets")
 *   25 3E 01 <0/1>                      advertising off / on          25 5F 00    drop the connection
 *   25 35 .. / 25 30 .. / 25 40 ..      settings (advertising interval, connection parameters): taken and ignored here
 *   22 <n> <data>                       data for the connected central (a notification on FFF1)
 * Messages for the firmware (meets_module_queue):
 *   26 FF 11   a central connected      26 FF 19   it is gone         22 <n> <data>   data the central wrote to FFF2
 *   26 22 00   the data message the firmware sent last has gone out (meets_module_delivered): the firmware sends its next one only
 *              after this (it counts the message as pending in F801393F until then; found 2026-11-21: without it MyMeets'
 *              read request went unanswered)
 */
#ifndef MEETS_MODULE_H
#define MEETS_MODULE_H

#include <stdint.h>
#include <string.h>

#define MEETS_MODULE_QUEUE 64
#define MEETS_MODULE_MAX   32            /* the longest message either way */

typedef struct MeetsModule {
    int      pos, kind, n;               /* where in a frame; kind: 1 register read, 2 message in, 3 message out, 4 register write */
    uint8_t  msg[MEETS_MODULE_MAX];
    uint16_t status, regval;
    int      mem_writes;                 /* start-up: memory writes seen */
    int      block_left;                 /* bytes of a memory block (55 ...) that still come in further frames */
    uint8_t  q[MEETS_MODULE_QUEUE][MEETS_MODULE_MAX], qlen[MEETS_MODULE_QUEUE];   /* messages waiting for the firmware */
    int      qhead, qtail, qpos;
    uint32_t bytes;                      /* bytes exchanged so far (it stands still once the firmware has switched the module off) */
    void   (*on_message)(struct MeetsModule *m, void *user, const uint8_t *msg, int n);   /* a whole message from the firmware */
    void    *user;
} MeetsModule;

/* The module as it is right after power-on or a reset (the callback and its user pointer stay; a connection is gone) */
static inline void meets_module_reset(MeetsModule *m)
{
    m->pos = m->kind = m->n = 0;
    m->status = 0x8040; m->mem_writes = 0; m->block_left = 0;
    m->qhead = m->qtail = m->qpos = 0;
}

/* A message for the firmware (1 to 32 bytes). Returns 0 when the queue is full. Call from the thread that runs the core.
 * The connection events also set the status bit the firmware looks for. */
static inline int meets_module_queue(MeetsModule *m, const uint8_t *msg, int n)
{
    if (n >= 3 && msg[0] == 0x26 && msg[1] == 0xFF) {
        if (msg[2] == 0x11) m->status |= 0x0004;
        else if (msg[2] == 0x19 || msg[2] == 0x10) m->status &= (uint16_t)~0x0004;
    }
    const int next = (m->qtail + 1) % MEETS_MODULE_QUEUE;
    if (n <= 0 || n > MEETS_MODULE_MAX || next == m->qhead) return 0;
    memcpy(m->q[m->qtail], msg, (size_t)n); m->qlen[m->qtail] = (uint8_t)n; m->qtail = next;
    return 1;
}

/* The data message the firmware sent last (22 ...) has gone out to the central: the firmware may send the next one */
static inline void meets_module_delivered(MeetsModule *m)
{
    static const uint8_t done[3] = {0x26, 0x22, 0x00};
    meets_module_queue(m, done, 3);
}

/* The select line went low: a new frame begins whatever came before (optional: frames also end by their length) */
static inline void meets_module_select(MeetsModule *m) { m->pos = 0; m->kind = 0; }

/* A byte from the firmware; returns the byte that goes back */
static inline uint8_t meets_module_byte(MeetsModule *m, uint8_t out)
{
    uint8_t back = 0;
    int length = 3;                      /* of this frame, its first byte included */
    m->bytes++;
    if (m->pos == 0) {
        if ((out & 0xE0) == 0xA0) { m->kind = 2; m->n = (out & 0x1F) ? (out & 0x1F) : 32; }
        else if ((out & 0xE0) == 0x60) { m->kind = 3; m->n = (out & 0x1F) ? (out & 0x1F) : 32; }
        else if ((out & 0xE1) == 0x21) m->kind = 4;
        else if ((out & 0xE1) == 0x01) {
            const int reg = out & 0x1E;
            m->kind = 1;
            m->regval = reg == 0x0A ? m->status : reg == 0x08 && m->qhead != m->qtail ? (uint16_t)((m->qlen[m->qhead] - m->qpos) << 6) : 0;
        } else { m->kind = 0; return 0; }                          /* not a frame the driver sends: wait for one that is */
    } else if (m->kind == 1) {
        back = m->pos == 1 ? (uint8_t)(m->regval >> 8) : (uint8_t)m->regval;
    } else if (m->kind == 2) {
        m->msg[m->pos - 1] = out;
        if (m->pos == m->n) {
            if (m->block_left > 0) {                               /* more of a memory block: data, whatever it looks like */
                m->block_left = m->block_left > m->n ? m->block_left - m->n : 0;
            } else {
                if (m->msg[0] == 0x55 && m->n >= 8) {
                    const uint32_t addr = m->msg[4] | (uint32_t)m->msg[5] << 8 | (uint32_t)m->msg[6] << 16 | (uint32_t)m->msg[7] << 24;
                    const uint16_t state = (uint16_t)(m->status & ~0x0004), link = (uint16_t)(m->status & 0x0004);
                    const int whole = 8 + 4 * m->msg[1];
                    if (whole > m->n) m->block_left = whole - m->n;
                    if (m->msg[1] != 0x01) {
                        /* a block of a program: nothing to answer */
                    } else if (addr == 0x00201F80u) {              /* run what was loaded: first the loader (0x8000), then the program (0x8400) */
                        if (state == 0x8040) m->status = (uint16_t)(0x8000 | link);
                        else if (state == 0x8000) m->status = (uint16_t)(0x8400 | link);
                    } else if (state == 0x8040) {
                        /* running once the word at 0x00200384 is written, the last write of every start-up seen (or after four writes, as before) */
                        if (addr == 0x00200384u || ++m->mem_writes >= 4) m->status = (uint16_t)(0x8400 | link);
                    }
                }
                if (m->on_message) m->on_message(m, m->user, m->msg, m->n);
            }
        }
    } else if (m->kind == 3) {
        if (m->qhead != m->qtail) {
            back = m->q[m->qhead][m->qpos++];
            if (m->qpos >= m->qlen[m->qhead]) { m->qpos = 0; m->qhead = (m->qhead + 1) % MEETS_MODULE_QUEUE; }
        }
    }
    if (m->kind == 2 || m->kind == 3) length = 1 + m->n;
    if (++m->pos >= length) m->pos = 0;
    return back;
}

#endif
