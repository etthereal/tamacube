/* PC test harness for the Tamagotchi Smart (u'nSP): loads the 16 MB flash dump, maps it, runs the boot code and logs peripheral accesses.
 * usage: smart_pc rom.bin max_instr [startpc_hex]    env: IOLOG=1 (log every IO access), TRACE=n (disassembly-free pc trace of the first n instr) */
#include "unsp_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "smart_ram.h"
#include "smart_ppu.h"
#include "smart_spu.h"

static uint16_t *flash; static size_t flash_words;
#include "smart_ram.h"
#ifdef SM_RAMSPLIT
uint16_t ram_lo[0x2800], *ram_hi, ram_dummy;
#else
uint16_t ram[0x10000];                   /* internal RAM etc. (page 0, addresses below 0x9000), see rd/wr */
#endif
uint16_t palram[1024];                   /* palette RAM 0x7300..0x73ff, 4 banks selected by 0x703a bits 2-3 */
uint16_t spram[0x800];                   /* sprite RAM 0x7400..0x77ff, 2 banks selected by 0x707e bit 0 */
#ifndef UNSP_HOT
#define UNSP_HOT
#endif
static uint16_t gfx_read(uint32_t a);
static uint16_t io[0x1000];
static uint64_t touch_lo, touch_hi, touch_due; static int touch_pending; static unsigned touch_mask;
static struct { uint64_t lo, hi; unsigned mask; } touches[2]; static int ntouches;
static UNSP_HOT unsigned touch_now(uint64_t t) { unsigned m = 0; for (int i = 0; i < ntouches; i++) if (t >= touches[i].lo && t < touches[i].hi) m |= touches[i].mask; return m; }
static uint64_t cur_instr, press_lo, press_hi; static int press_bit = 12;              /* 0x7000..0x7fff */
static int iolog, trace_n, stuck, halted;
static UNSP_HOT void dma_run(void);
#ifndef SM_FAST
static uint64_t ioreads[0x1000], iowrites[0x1000]; static uint64_t lcdr[0x80], lcdw[0x80]; static uint16_t lcdlast[0x80]; static uint64_t pg_r[64], pg_w[64];
#endif
/* second SPI master (0x7b40..0x7b4b) talking to the SPI NOR flash chip in command mode: JEDEC id, status, write enable, reset */
static int nor_cmd, nor_pos, nor_wel, nor_prog_on; static uint32_t nor_prog_addr; static uint16_t nor_rx;
#ifndef FL_RD
#define FL_RD(w) (flash[(w)])
#define FL_WR(w, v) (flash[(w)] = (v))
#endif
static uint16_t sbus_reg[256] = { 0, 1 };                           /* register bus at 0x79f0..0x79f5 (index 79f1, data 79f2, cmd 79f3: 1 write / 2 read, result 79f5, done 79f4 bit0) */
static const uint8_t nor_id[3] = { 0xC8, 0x18, 0x40 };      /* the firmware keeps byte 1 and byte 2 only: key = manufacturer<<8 | capacity (table in RAM at 0x69d: c218 c818 a118 a117) */
static uint32_t last_pc;
static char lastmsg[128]; static unsigned long repeat;
static void logio(uint32_t a, uint32_t v, uint32_t pc, char kind)
{
    char m[128]; snprintf(m, sizeof m, "%c %04x %04x pc %06x", kind, a, v, pc);
    if (!strcmp(m, lastmsg)) { repeat++; return; }
    if (repeat) { fprintf(stderr, "    ... x%lu more\n", repeat); repeat = 0; }
    strcpy(lastmsg, m); fprintf(stderr, "  %s\n", m);
}

static double chip_base = 0.0;   /* the clock chip's time in seconds at SM_NOWSEC = 0. The chip counts a 32768 Hz crystal: its 48-bit counter
                                   * (regs 0x10..0x15 set it, 0x30..0x35 read it) is seconds * 32768, i.e. 2-second units above a 16-bit fraction.
                                   * With seconds * 65536 the game's clock ran twice as fast. Epoch 2010-01-01: the game's default 0x0a087050 is
                                   * 2020-09-01 10:00. */
static uint64_t half_next = 24000000, half_n = 0; static int shake_on = 0; static double cpu_hz = 48e6;
#ifndef SM_NOWSEC
#define SM_NOWSEC(c) ((double)(c)->cycles / cpu_hz)      /* the chip clock follows emulated time (the ESP32 build follows the wall clock instead) */
#endif
static uint64_t tb_next = 0, tb_period = 0, last_cycles = 0;
/* The microphone: the pet's SPEAK mode (0x090e70) has timer 0x7a20 start a conversion 8,000 times a second (reload 0x7a25 = -6000 counts of
 * 48 MHz, 0x7a21 bit 13 = running) and takes each sample in IRQ1 (0x9060: 0x78a1 bit 0, the sample from 0x79b4, the flag in 0x79b3 bit 15
 * written back to clear it; bit 14 = interrupt on). Without that interrupt the mode never ended: not by the button, not by waiting. There
 * is no microphone here, so every sample is 0, which is silence (the game calls a sample loud above 0x3fff either way from 0). Not in the
 * saved state: adc_set() works it out from the registers again. (Not inlined: io_write is in the board's instruction RAM, which is full.) */
static uint64_t adc_period = 0, adc_next = 0;
static __attribute__((noinline)) void adc_set(void)
{
    uint64_t p = ((io[0xa21] & 0x2000) && (io[0x9b3] & 0x4000)) ? (uint64_t)(cpu_hz * (double)(0x10000u - io[0xa25]) / 48e6) : 0;
    if (p && p < 1000) p = 1000;
    if (p != adc_period) { adc_period = p; adc_next = last_cycles + p; }
}
/* I2C master at 0x78c0..0x78c6 talking to the real-time clock chip (7-bit slave 0x30). The firmware: write session = [reg pointer][data...], read session = bytes from the pointer, auto-increment.
 * The time lives in regs 0x28..0x2d as six nibbles of a 24-bit seconds counter (reg 0x28 high nibble = bits 0-3, reg 0x29 low nibble = bits 4-7, 0x2a high = bits 8-11, 0x2b low = 12-15, 0x2c high = 16-19, 0x2d low = 20-23); reg 0x27 reads xF (clock valid). */
static struct { int arm, started, mode, nb; uint8_t reg; uint8_t regs[256]; } i2c;
static double rtc_base = 0;                                   /* counter value at SM_NOWSEC = 0 (set when the firmware writes the time; the host keeps it across restarts with sm_rtc_set_counter) */
static UNSP_HOT uint32_t rtc_counter(UnspCore *c) { double t = rtc_base + SM_NOWSEC(c); return t < 0 ? 0 : ((uint32_t)t) & 0xffffff; }   /* the same time base it is set with (the wall clock on the ESP32) */
/* storage log (diagnostics, the host's serial 'N' / 'n'): the game's flash-chip commands (not its status reads) and its DMA transfers
 * into anything but RAM, palette and sprites (into the chip's registers, or above 0x9000 where nothing is written) */
typedef struct { uint8_t kind, b; uint16_t pad; uint32_t x, y, z, pc; } IoLog;
static IoLog *iolog2; static unsigned io2_n, io2_w, io2_r, io2_left;
static __attribute__((noinline)) void io2_note(UnspCore *c, int kind, unsigned b, uint32_t x, uint32_t y, uint32_t z)
{
    if (!io2_left || io2_w - io2_r >= io2_n) return;
    io2_left--; IoLog *e = &iolog2[io2_w++ % io2_n];
    e->kind = (uint8_t)kind; e->b = (uint8_t)b; e->x = x; e->y = y; e->z = z; e->pc = unsp_lpc(c);
}
static UNSP_HOT uint8_t rtc_read_reg(UnspCore *c, uint8_t r)
{
    uint32_t n = rtc_counter(c);
    switch (r) {
    case 0x27: return 0x0f;
    case 0x28: return (uint8_t)(((n >> 0) & 0xf) << 4) | 0x0f;
    case 0x29: return (uint8_t)((n >> 4) & 0xf);
    case 0x2a: return (uint8_t)(((n >> 8) & 0xf) << 4) | 0x0f;
    case 0x2b: return (uint8_t)((n >> 12) & 0xf);
    case 0x2c: return (uint8_t)(((n >> 16) & 0xf) << 4) | 0x0f;
    case 0x2d: return (uint8_t)((n >> 20) & 0xf);
    case 0xa8: case 0xa9: case 0xaa: case 0xab: case 0xac: case 0xad: {                 /* the motion sensor on the same bus: 3 axes x 16 bit, little endian; at rest only gravity on z */
        int axis = (r - 0xa8) >> 1; int16_t val = axis == 2 ? 0x1000 : 0;
        if (shake_on) { static uint32_t xs = 2463534242u; xs ^= xs << 13; xs ^= xs >> 17; xs ^= xs << 5; val = (int16_t)((int)(xs % 0x6000) - 0x3000); }
        if (r & 1) { return (uint8_t)((uint16_t)val >> 8); } else return (uint8_t)(val & 0xff); }
    default: return i2c.regs[r];
    }
}
static UNSP_HOT void rtc_write_reg(UnspCore *c, uint8_t r, uint8_t v)
{
    i2c.regs[r] = v;
    if (getenv("I2CLOG")) fprintf(stderr, "  RTC write reg %02x <- %02x pc %06x instr %llu" "%c", r, v, last_pc, (unsigned long long)c->instr, 10);
    if (r == 0x2d) {                                          /* the last nibble pair of a time set: take the whole counter */
        uint32_t n = (i2c.regs[0x28] >> 4) | ((uint32_t)(i2c.regs[0x29] & 0xf) << 4) | ((uint32_t)(i2c.regs[0x2a] >> 4) << 8) | ((uint32_t)(i2c.regs[0x2b] & 0xf) << 12) |
                     ((uint32_t)(i2c.regs[0x2c] >> 4) << 16) | ((uint32_t)(i2c.regs[0x2d] & 0xf) << 20);
        rtc_base = (double)n - SM_NOWSEC(c);
        if (getenv("I2CLOG")) fprintf(stderr, "  RTC time set: counter %06x" "%c", n, 10);
    }
}
/* The TamaSma Card slot. A card is an SPI NOR flash chip (1 or 2 MB; the 1996 VR card 128 KB) on the chip's SPI port, 0x7940..0x7945: a
 * byte written to 0x7942 is clocked out and the byte that came back joins a receive queue of 8, read at 0x7944; 0x7943 holds how many wait
 * and 0x7945 bit 3 says 8 do. Port A bit 12 (0x7871) is the card's chip select, low = selected. There is no card-detect line: the game reads the
 * header and looks for "BANDAINTPD_0_0_0TAMASUMA_TIM0000" at byte 0x10 (0x0708a9). Bit 9 of port A's pins (0x7870) must stay high: the game
 * refuses a download when it is low (0x091481), and at start-up waits for ever (0x089f6e). The game's driver is at 0x009db1..0x009ff7 (0x9f id, 0x05 status, 0x06 write enable, 0x03 / 0x13 read,
 * 0x02 / 0x12 program, 0x20 / 0x21 / 0xd8 / 0xdc / 0x60 erase, 0xb9 / 0xab power down and up), its byte routines at 0x08f796..0x08f898.
 * Other code uses the same port with the card deselected and gets the old placeholder answers.
 * The host hands the card over 4 KB at a time (sm_card_insert): page(n) returns the n-th 4 KB of the card's image, good until the next
 * call, or 0 when it cannot be read (the game then reads 0). A program or an erase changes the bytes the host returned; what
 * becomes of them is the host's business. On a download the game reads the whole card twice, then erases its first 4 KB and writes the
 * header back with this toy's id in bytes 4..7 and a new check value at 0x40 ("THIS CARD: MAX 3 USES").
 * Nothing here is in the saved state: after a resume the slot is empty. */
typedef struct { uint8_t *(*page)(uint32_t n); uint8_t *cur; uint32_t curn, bytes, addr, writes, reads; uint8_t cmd, n, need, wel, cnt, rd, fifo[16]; } SmCard;
static SmCard *cd;
#define CARD_SEL() (!(io[0x871] & 0x1000))
static __attribute__((noinline)) uint8_t *card_at(uint32_t a)                       /* the byte of the card at an address, or 0 */
{
    uint32_t n = (a % cd->bytes) >> 12;
    if (n != cd->curn || !cd->cur) { cd->cur = cd->page(n); cd->curn = n; }
    return cd->cur ? cd->cur + (a & 0xfff) : 0;
}
static __attribute__((noinline)) void card_tx(uint8_t b)
{
    uint8_t out = 0, *p;                                                          /* the data line reads low when nothing drives it: an empty slot answers 0 ("CANNOT READ CARD") */
    if (cd->page) {
        if (cd->n == 0) {
            cd->cmd = b; cd->addr = 0;
            cd->need = (b == 0x03 || b == 0x02 || b == 0x20 || b == 0xd8) ? 3 : (b == 0x13 || b == 0x12 || b == 0x21 || b == 0xdc) ? 4 : 0;
            if (b == 0x06) cd->wel = 1; else if (b == 0x04) cd->wel = 0;
            else if ((b == 0x60 || b == 0xc7) && cd->wel) { for (uint32_t a = 0; a < cd->bytes; a += 0x1000) if ((p = card_at(a)) != 0) memset(p, 0xff, 0x1000); cd->writes++; }
        } else if (cd->n <= cd->need) {
            cd->addr = (cd->addr << 8) | b;
            if (cd->n == cd->need && cd->wel && cd->cmd != 0x03 && cd->cmd != 0x13 && cd->cmd != 0x02 && cd->cmd != 0x12) {
                uint32_t size = (cd->cmd == 0xd8 || cd->cmd == 0xdc) ? 0x10000 : 0x1000, base = (cd->addr % cd->bytes) & ~(size - 1);
                for (uint32_t a = base; a < base + size && a < cd->bytes; a += 0x1000) if ((p = card_at(a)) != 0) memset(p, 0xff, 0x1000);
                cd->writes++;
            }
        } else if (cd->cmd == 0x03 || cd->cmd == 0x13) { if ((p = card_at(cd->addr++)) != 0) out = *p; cd->reads++; }
        else if ((cd->cmd == 0x02 || cd->cmd == 0x12) && cd->wel) { if ((p = card_at(cd->addr++)) != 0) *p &= b; cd->writes++; }
        if (cd->n) {
            if (cd->cmd == 0x9f) { unsigned cap = 0; while ((1u << cap) < cd->bytes) cap++; out = cd->n == 1 ? 0xc8 : cd->n == 2 ? 0x40 : (uint8_t)cap; }   /* a GigaDevice part of the card's size */
            else if (cd->cmd == 0x05) out = cd->wel ? 2 : 0;                                                                              /* never busy */
        }
        if (cd->n < 255) cd->n++;
    }
    if (cd->cnt < 16) { cd->fifo[(cd->rd + cd->cnt) & 15] = out; cd->cnt++; }
}
static __attribute__((noinline)) uint16_t card_reg(uint32_t a, uint16_t v)          /* a read of the port's registers 0x7943..0x7945 */
{
    if (!CARD_SEL()) return a == 0x7945 ? (uint16_t)(v | 0x08) : a == 0x7943 ? 1 : 0xe000;   /* not the card: data ready, done, and a high reading, as before the card slot */
    if (a == 0x7943) return cd->cnt;
    if (a == 0x7945) return (uint16_t)((v & ~8u) | (cd->cnt >= 8 ? 8 : 0));
    if (!cd->cnt) return 0;
    v = cd->fifo[cd->rd]; cd->rd = (cd->rd + 1) & 15; cd->cnt--; return v;
}
static __attribute__((noinline)) void card_wr(uint32_t a, uint16_t v)               /* a write to the port (0x7940..0x7947) or to port A's outputs (0x7871): all of it, io_write does nothing more */
{
    io[a & 0xfff] = v;
    if (a == 0x7942 && CARD_SEL()) card_tx((uint8_t)v);
    else if (a == 0x7871 && (v & 0x1000)) {                                         /* chip select high: the command is over */
        if (cd->n && cd->cmd != 0x06 && cd->cmd != 0x05 && cd->cmd != 0x03 && cd->cmd != 0x13 && cd->cmd != 0x9f) cd->wel = 0;   /* a program or an erase uses up the write enable */
        cd->n = 0; cd->cnt = 0; cd->rd = 0;
    } else if (a == 0x7945) io[0x945] = v & ~0x100;                                 /* its start bit clears itself */
#ifndef SM_FAST
    iowrites[a & 0xfff]++;
#endif
}
static UNSP_HOT uint16_t io_read(UnspCore *c, uint32_t a)
{
    uint32_t i = a & 0xfff;
#ifndef SM_FAST
    ioreads[i]++;
#endif
    uint16_t v = io[i];
    switch (a) {
    case 0x780f: v = (v & ~7) | 2; break;                 /* boot: waits for (reg & 7) == 2 */
    case 0x79f4: v |= 1; break;                           /* boot: ready bit polled */
    case 0x7b40: v ^= 0x4000; io[i] = v; v |= 0x8001; break;            /* busy/idle flag: toggles on every read (all the firmware's waits are satisfied within two reads) */
    case 0x7b46: v = nor_rx; break;
    case 0x7870: v = 0xffff; if (press_lo && cur_instr >= press_lo && cur_instr < press_hi) v &= ~(1u << press_bit); break;                       /* port A inputs: all high (no key pressed / idle level) */
    case 0x7943: case 0x7944: case 0x7945: v = card_reg(a, v); break;   /* the SPI port: the TamaSma Card, see SmCard */
    case 0x7a04: { static uint16_t t; t += 200; v = t; break; }        /* free-running timer counter (placeholder: advances per read) */
    case 0x7abf: v |= 1; break;                            /* 0x7a80.. block: operation-done flag */
    case 0x7af0: v = (uint16_t)((v << 8) | (v >> 8)); break;        /* byte-swap register (the firmware's checksum loop adds the low byte of the swapped read-back) */
    case 0x79a2: { static int init; static uint16_t a2; if (!init) { init = 1; const char *e = getenv("A2VAL"); a2 = e ? (uint16_t)strtoul(e, 0, 0) : 0x7000; } v = a2; break; }
    case 0x7ac9: { int ch = ((io[0xac1] >> 4) & 0xf) - 8; int on = ch >= 0 && ch < 4 && (touch_now(cur_instr) >> ch & 1); v = on ? 14 : 1; break; }       /* capacitive touch scan: sample count of the selected channel (idle 1, finger down 14) */
    case 0x786e: if (touch_now(cur_instr) & 16) v &= ~4u; else v |= 4u; break;        /* the same button as 0x7868: going to sleep, the game waits here (0x3f832) for it to be let go, then halts */
    case 0x7868: if (touch_now(cur_instr) & 16) v &= ~4u; else v |= 4u; break;        /* the one real button (middle, under the screen): bit 2, active low (TOUCHES mask 16) */
    case 0x78a1: v = (uint16_t)((v & ~0x403) | ((io[0xb2] & 0x8000) ? 0x400 : 0) | ((sbus_reg[0x40] & 0x0f) ? 0x02 : 0) | ((io[0x9b3] & 0x8000) ? 0x01 : 0)); break;
    case 0x79b4: v = 0; break;                             /* the microphone's sample: silence */
    case 0x78c3: if (i2c.started && i2c.mode == 2) { v = rtc_read_reg(c, i2c.reg++); io[i] = v; } break;
    case 0x78b2: v = io[0xb2]; break;                      /* TimeBase C with its bit-15 tick flag (kept in io[0xb2]): the interrupt routine at 0x911c reads it here */
    case 0x78ec: v = (io[0x8e8] & 7) ? (uint16_t)(c->cycles / 8) : (uint16_t)(uint64_t)((double)c->cycles * (48e6 / cpu_hz)); break;
        /* free-running timer counter (the firmware's delay loops wait for it to change). With clock source 0 (0x78e8 = 0xa060) it counts the
         * chip's 48 MHz: before Connect > SPEAK / LISTEN the game times it against the TimeBase C ticks (0x074012: 384 ticks, each 43,124 to
         * 50,624 counts apart) and, at any other rate or without the flag above, waited there for ever on a black screen */
    case 0x79a1: v = (v | 0x8000) & ~0x30; break;          /* SPI flash controller: command done, no error */
    }
    { static int init; static uint32_t lo, hi; static uint64_t from; if (!init) { init = 1; const char *e = getenv("IORLOG"); if (e) { sscanf(e, "%x-%x:%llu", &lo, &hi, (unsigned long long *)&from); } } if (hi && a >= lo && a <= hi && cur_instr >= from) fprintf(stderr, "  IORD %04x = %04x pc %06x instr %llu\n", a, v, last_pc, (unsigned long long)cur_instr); }
    if (iolog) logio(a, v, last_pc, 'R');
    { static uint32_t la, lp, lv; static unsigned long cnt;                  /* the same register polled from the same place over and over: report it and stop */
      if (a == la && last_pc == lp && v == lv) { if (++cnt == 20000) { fprintf(stderr, "stuck polling %04x (value %04x) at pc %06x\n", a, v, last_pc); stuck = 1; } } else { la = a; lp = last_pc; lv = v; cnt = 0; } }
    return v;
}
static UNSP_HOT void io_write(UnspCore *c, uint32_t a, uint16_t v)
{
    if ((a & 0xfff8) == 0x7940 || a == 0x7871) { card_wr(a, v); return; }      /* the SPI port and the card's chip select: see SmCard */
#ifndef SM_FAST
    iowrites[a & 0xfff]++;
#endif

    if (a == 0x7a00 || a == 0x7a08 || a == 0x7a10 || a == 0x7a18) { io[a & 0xfff] = (uint16_t)(((io[a & 0xfff] & 0x8000) & ~v) | (v & 0x7fff)); }
    else if (a == 0x78b2) { io[0xb2] = v & 0x7fff; tb_period = (v & 0x2000) ? (uint64_t)(cpu_hz / (double)(128u << (v & 3))) : 0; tb_next = last_cycles + tb_period; }        /* TimeBase C: bit 13 enable, bits 1:0 = 128/256/512/1024 Hz, any write clears the bit-15 flag */
    else if (a == 0x79b3) { io[0x9b3] = (uint16_t)(((io[0x9b3] & 0x8000) & ~v) | (v & 0x7fff)); adc_set(); unsp_irq_line(c, 2, (io[0x9b3] & 0xc000) == 0xc000); }   /* the microphone: bit 15 = a sample is ready, write 1 to clear */
    else if (a == 0x7a21 || a == 0x7a25) { io[a & 0xfff] = v; adc_set(); }
    else if (a == 0x78a0 || a == 0x78a1 || a == 0x78a2 || a == 0x78ab) io[a & 0xfff] &= ~v;                /* interrupt status: write 1 to clear */
    else if (a == 0x781f) io[0x81f] = (uint16_t)((v & ~0x80u) | (io[0x81f] & 0x80u & ~v));  /* bit 7: the button woke the chip; write 1 to clear */
    else if (a == 0x780d && v == 0x500a && (io[0x86f] & 4)) { halted = 1; c->stop = 1; }    /* the chip stops until the button or the motion sensor wakes it (bit 2 of 0x786f: the button may) */
    else io[a & 0xfff] = v;
    if (a == 0x79f3) { unsigned idx = io[0x9f1] & 0xff; if (v == 1) { sbus_reg[idx] = io[0x9f2]; if (idx == 0x15) { double sec = sbus_reg[0x12] | ((uint32_t)sbus_reg[0x13] << 8) | ((uint32_t)sbus_reg[0x14] << 16) | ((uint32_t)sbus_reg[0x15] << 24); double fr = (sbus_reg[0x10] | ((uint32_t)sbus_reg[0x11] << 8)) / 65536.0; chip_base = (sec + fr) * 2.0 - SM_NOWSEC(c); } if (getenv("BUSLOG") && cur_instr > strtoull(getenv("BUSLOG"), 0, 0)) fprintf(stderr, "  chip reg %02x <- %04x instr %llu" "%c", idx, io[0x9f2], (unsigned long long)cur_instr, 10); } else if (v == 2) { if (getenv("BUSRLOG") && cur_instr > strtoull(getenv("BUSRLOG"), 0, 0)) fprintf(stderr, "  chip read %02x instr %llu pc %06x" "%c", idx, (unsigned long long)cur_instr, last_pc, 10); if (idx >= 0x30 && idx <= 0x35) { double t = chip_base + SM_NOWSEC(c); if (t < 0) t = 0; t *= 0.5; uint32_t sec = (uint32_t)t; uint32_t fr = (uint32_t)((t - sec) * 65536.0); uint8_t b[6] = { (uint8_t)fr, (uint8_t)(fr >> 8), (uint8_t)sec, (uint8_t)(sec >> 8), (uint8_t)(sec >> 16), (uint8_t)(sec >> 24) }; io[0x9f5] = b[idx - 0x30]; } else io[0x9f5] = sbus_reg[idx]; } }
    /* a touch scan start (0x7ac0) is never answered: sm_input() writes the filter's result itself, and the scan's interrupts and samples would cost 4-8% of the instructions */
    if (a == 0x7ac5) io[0x8a1] &= ~0x80;
    if (a == 0x78c1) { if (v == 0xd0 || v == 0x90) { i2c.arm = v == 0xd0 ? 1 : 2; i2c.started = 0; } else if (v == 0xf0 && i2c.arm == 1) { i2c.started = 1; i2c.mode = 1; i2c.nb = 0; } else if (v == 0xb0 && i2c.arm == 2) { i2c.started = 1; i2c.mode = 2; } }
    if (a == 0x78c3 && i2c.started && i2c.mode == 1) { if (i2c.nb == 0) i2c.reg = (uint8_t)v; else rtc_write_reg(c, i2c.reg++, (uint8_t)v); i2c.nb++; }
    if (a == 0x7a80 && (v & 1)) { if (io2_left && (io[0xa82] | ((uint32_t)io[0xa85] << 16)) >= 0x7800) io2_note(c, 'D', io[0xa80] & 0xff, io[0xa81] | ((uint32_t)io[0xa84] << 16), io[0xa82] | ((uint32_t)io[0xa85] << 16), io[0xa83] | ((uint32_t)io[0xa86] << 16)); dma_run(); }
    if (a == 0x7b41 && getenv("NORLOG")) fprintf(stderr, "  NOR cmd %04x addr %04x%04x len %04x (pc %06x)\n", v, io[0xb44], io[0xb43], io[0xb47], last_pc);
    if (a == 0x7b41 && io2_left && (v & 0xff) != 0x05 && (v & 0xff) != 0x35) io2_note(c, 'N', v & 0xff, io[0xb43] | ((uint32_t)io[0xb44] << 16), io[0xb47], RAM(0x477));   /* z: the game's program-source pointer */
    if (a == 0x7b41) {                                   /* NOR command: erase / program act on the flash image (the firmware stores its saves in the last sectors) */
        uint32_t addr = io[0xb43] | ((uint32_t)io[0xb44] << 16); int cmdb = v & 0xff;
        if ((cmdb == 0x20 || cmdb == 0x21 || cmdb == 0x52 || cmdb == 0xd8) && nor_wel) {
            uint32_t size = cmdb == 0x52 ? 0x8000 : cmdb == 0xd8 ? 0x10000 : 0x1000; uint32_t base = addr & ~(size - 1);
            for (uint32_t o = 0; o < size; o += 2) if ((base + o) / 2 < flash_words) FL_WR((base + o) / 2, 0xffff);
            nor_wel = 0;
        }
        if ((cmdb == 0x02 || cmdb == 0x12) && nor_wel) { nor_prog_addr = addr; nor_prog_on = 1; } else if (cmdb != 0x05) nor_prog_on = 0;
        nor_cmd = v & 0xff; nor_pos = 0; if (nor_cmd == 0x06) nor_wel = 1; if (nor_cmd == 0x04) nor_wel = 0; }
    if (a == 0x7b46) {                                  /* one byte clocked: the next byte of the response comes back */
        uint8_t b = 0;
        if (nor_cmd == 0x9f && nor_pos < 3) b = nor_id[nor_pos];
        else if (nor_cmd == 0x05 || nor_cmd == 0x35) b = nor_wel ? 2 : 0;
        nor_pos++; nor_rx = b;
    }
    if (a == 0x7b45 && nor_prog_on) {                   /* TX byte of a page program */
        uint32_t w = nor_prog_addr / 2; if (w < flash_words) { uint16_t cur = FL_RD(w); uint16_t bv = (uint16_t)(v & 0xff); FL_WR(w, (nor_prog_addr & 1) ? (uint16_t)((cur & 0x00ff) | (((cur >> 8) & bv) << 8)) : (uint16_t)((cur & 0xff00) | ((cur & 0xff) & bv))); }
        nor_prog_addr++;
    }
    if (a == 0x7819) io[a & 0xfff] = v & ~2;           /* flash cache/XIP control: the command bit clears itself */
    if (iolog) logio(a, v, last_pc, 'W');
}
static UNSP_HOT uint16_t mem24(uint32_t a)                       /* DMA / debugger view of the 24-bit word address space */
{
    if (a < 0x7000) return RAM(a);
    if (a < 0x9000) return RAM(a);
    { uint32_t f = a - 0x9000; return f < flash_words ? FL_RD(f) : 0xffff; }
}
static UNSP_HOT void dma_run(void)
{
    uint32_t src = io[0xa81] | ((uint32_t)io[0xa84] << 16), dst = io[0xa82] | ((uint32_t)io[0xa85] << 16), len = io[0xa83] | ((uint32_t)io[0xa86] << 16);
    if (len > 0x20000) len = 0x20000;
    int fixed = (io[0xa80] & 0x80) != 0;                  /* ctl bit 7: fixed source address (fill) */
    for (uint32_t i = 0; i < len; i++) {
        uint16_t v = mem24(fixed ? src : src + i); uint32_t d = dst + i;
        if (d >= 0x7300 && d < 0x7400) palram[(d & 0xff) | ((RAM(0x703a) & 0xc) << 6)] = v;
        else if (d >= 0x7400 && d < 0x7800) spram[(d & 0x3ff) + ((RAM(0x707e) & 1) ? 0x400 : 0)] = v;
        else if (d < 0x7800 || (d >= 0x8000 && d < 0x9000)) RAM(d) = v;
    }
    if (getenv("DMALOG")) fprintf(stderr, "  DMA %06x -> %06x  %x words (ctl %04x)\n", src, dst, len, io[0xa80]);
}
static uint16_t gfx_read(uint32_t a) { return mem24(a & 0x7ffffff); }
static Spu spu; static uint64_t spu_next; static double spu_acc; static int16_t *wavbuf; static size_t wavn, wavcap; static int wav_on;
static uint16_t spu_mem(void *u, uint32_t a) { (void)u; return mem24(a & 0x3fffff); }
static inline int is_spu(uint32_t a) { return (a >= 0x7b80 && a < 0x7bc0) || (a >= 0x7c00 && a < 0x8000); }
#ifdef UNSP_PROF
uint32_t prof_rdf_n, prof_rdf_c, prof_rdo_n, prof_rdo_c;
static uint16_t rd_inner(UnspCore *c, uint32_t a);
static UNSP_HOT uint16_t rd(UnspCore *c, uint32_t a)
{
    uint32_t p0 = SM_NOW(); uint16_t v = rd_inner(c, a); uint32_t d = SM_NOW() - p0;
    if ((a & 0x3fffff) >= 0x9000) { prof_rdf_n++; prof_rdf_c += d; } else { prof_rdo_n++; prof_rdo_c += d; }
    return v;
}
static UNSP_HOT uint16_t rd_inner(UnspCore *c, uint32_t a)
#else
static UNSP_HOT uint16_t rd(UnspCore *c, uint32_t a)
#endif
{
    a &= 0x3fffff;
#ifdef SM_FAST
    if (a < 0x7000) return RAM(a);
    if (a >= 0x9000) { uint32_t f = a - 0x9000; return f < flash_words ? FL_RD(f) : 0xffff; }
#endif
#ifndef SM_FAST
    if (a >= 0x7000 && a < 0x7080) lcdr[a - 0x7000]++;
#endif
    if (a >= 0x7300 && a < 0x7400) return palram[(a & 0xff) | ((RAM(0x703a) & 0xc) << 6)];
    if (a >= 0x7400 && a < 0x7800) return spram[(a & 0x3ff) + ((RAM(0x707e) & 1) ? 0x400 : 0)];
    if (a < 0x7800) { if (iolog && a >= 0x7040 && a < 0x7090) logio(a, RAM(a), last_pc, 'r'); return RAM(a); }
    if (is_spu(a)) return spu_read(&spu, a);
    if (a < 0x8000) return io_read(c, a);
    if (a < 0x9000) return RAM(a);
#ifndef SM_FAST
    pg_r[(a >> 16) & 63]++;
#endif
    { uint32_t f = a - 0x9000; return f < flash_words ? FL_RD(f) : 0xffff; }
}
static uint32_t wwatch_lo, wwatch_hi; static int wwatch_n;
/* The LCD panel's own picture memory, read back with its "memory read" command (0x2e): the camera's photos are copies of it.
 * 0x705b holds the byte; writing 0x7050 sends it (0x208d / 0xa089 as a command, 0xa0a9 as data) or, with 0x20b7, clocks one byte
 * back into 0x705c. After 0x2e the panel answers a dummy byte, then red, green and blue (6 bits each, at the top) for every pixel in turn. */
static uint16_t *lcd_gram; static int lcd_rd_on, lcd_rd_phase; static uint32_t lcd_rd_pos;
/* Renders share the picture chip's line buffer (ppu_linebuf): the host's display task and the camera's read-back above run on different
 * cores, so a render takes this lock (the host provides it: sm_set_render_lock). Without it a photo got lines of the other render in it. */
static void (*render_lock)(int take);
static __attribute__((noinline)) void lcd_ctrl(uint16_t v)   /* not inlined: kept out of the hot write code in internal RAM */
{
    if (v == 0x208d || v == 0xa089) {
        lcd_rd_on = (RAM(0x705b) & 0xff) == 0x2e;
        if (lcd_rd_on) {
            if (!lcd_gram) lcd_gram = (uint16_t *)sm_alloc(128 * 128 * sizeof(uint16_t));   /* PSRAM: only a photo needs it */
            if (lcd_gram) { if (render_lock) render_lock(1); ppu_render_win(lcd_gram, 96, 0, 128, 128); if (render_lock) render_lock(0); }
            lcd_rd_phase = -1; lcd_rd_pos = 0;
        }
    } else if (v == 0x20b7 && lcd_rd_on && lcd_gram) {
        uint8_t b = 0;
        if (lcd_rd_phase >= 0) { uint16_t p = lcd_gram[lcd_rd_pos % (128 * 128)]; b = (uint8_t)(lcd_rd_phase == 0 ? (p >> 8) & 0xf8 : lcd_rd_phase == 1 ? (p >> 3) & 0xfc : (p << 3) & 0xf8); }
        if (++lcd_rd_phase == 3) { lcd_rd_phase = 0; lcd_rd_pos++; }
        RAM(0x705c) = b;
    }
}
static UNSP_HOT void wr(UnspCore *c, uint32_t a, uint16_t v)
{
#ifdef SM_FAST
    a &= 0x3fffff; if (a < 0x7000) { RAM(a) = v; return; }
#endif
    if (wwatch_hi && a >= wwatch_lo && a <= wwatch_hi && wwatch_n < 80) { wwatch_n++; fprintf(stderr, "  WATCH write %04x <- %04x pc %06x instr %llu\n", a, v, last_pc, (unsigned long long)c->instr); }
    a &= 0x3fffff;
    if (a >= 0x7300 && a < 0x7400) { palram[(a & 0xff) | ((RAM(0x703a) & 0xc) << 6)] = v; return; }
    if (a >= 0x7400 && a < 0x7800) { spram[(a & 0x3ff) + ((RAM(0x707e) & 1) ? 0x400 : 0)] = v; return; }
#ifndef SM_FAST
    if (a >= 0x7000 && a < 0x7080) { lcdw[a - 0x7000]++; lcdlast[a - 0x7000] = v; }
#endif

    if (a == 0x7072) {                                      /* video DMA: copy size+1 words from CPU space into sprite RAM (bank per 0x707e) */
        uint32_t src = RAM(0x7070), dst = RAM(0x7071) & 0x3ff, size = v & 0x3ff;
        for (uint32_t i = 0; i <= size; i++) { uint16_t d = mem24((src + i) & 0xffff); if (dst + i < 0x400) spram[(dst + i) + ((RAM(0x707e) & 1) ? 0x400 : 0)] = d; }
        if (getenv("LCDLOG")) fprintf(stderr, "  video DMA src %04x dst %04x size %04x bank %u (pc %06x)\n", src, dst, size, RAM(0x707e) & 1, last_pc);
        RAM(a) = 0; return;
    }
    if (a == 0x7063) { RAM(a) &= ~v; if (iolog) logio(a, v, last_pc, 'w'); return; }          /* display frame flag: write 1 to clear */
    if (a == 0x7050) { RAM(a) = v; lcd_ctrl(v); return; }
    if (a < 0x7800) { RAM(a) = v; if (iolog && a >= 0x7040 && a < 0x7090) logio(a, v, last_pc, 'w'); return; }
    if (is_spu(a)) { spu_write(&spu, a, v); return; }
    if (a < 0x8000) { io_write(c, a, v); return; }
    if (a < 0x9000) { RAM(a) = v; return; }
#ifndef SM_FAST
    pg_w[(a >> 16) & 63]++;
#endif
    if (iolog) fprintf(stderr, "  W(high) %06x <- %04x (pc %06x)\n", a, v, last_pc);
}
static FILE *calllog; static uint32_t lastcall;
static unsigned long isr5n; static unsigned long long isr_at[8];
static uint32_t pcdump[16]; static int npcdump; static uint32_t *prof; static uint64_t prof_from;
static int hook(UnspCore *c, uint32_t lpc) { last_pc = lpc; if (prof && c->instr >= prof_from) prof[lpc & 0x3fffff]++; for (int i = 0; i < npcdump; i++) if (pcdump[i] == lpc) { uint32_t sp = c->r[U_SP]; fprintf(stderr, "  PCDUMP %06x instr %llu r1=%04x r2=%04x r3=%04x r4=%04x sp=%04x stk %04x %04x %04x %04x %04x %04x\n", lpc, (unsigned long long)c->instr, c->r[1], c->r[2], c->r[3], c->r[4], sp, mem24(sp+1), mem24(sp+2), mem24(sp+3), mem24(sp+4), mem24(sp+5), mem24(sp+6)); } cur_instr = c->instr; if (calllog) { uint16_t op = mem24(lpc); if ((op & 0xf3c0) == 0xf040) { uint32_t t = ((op & 0x3f) << 16) | mem24(lpc + 1); if (t != lastcall) { fprintf(calllog, "%llu %06x -> %06x\n", (unsigned long long)c->instr, lpc, t); lastcall = t; } } } if (lpc == 0x90da) { if (isr5n < 8) isr_at[isr5n] = c->instr; isr5n++; } return 0; }

static void save_ppm(const char *name)
{
    static uint8_t img[320 * 240 * 3]; ppu_render(img, 320, 240);
    FILE *o = fopen(name, "wb"); if (!o) return; fprintf(o, "P6%c320 240%c255%c", 10, 10, 10); fwrite(img, 1, sizeof img, o); fclose(o);
}
#ifndef SM_NO_MAIN
int main(int argc, char **argv)
{
    FILE *f = fopen(argv[1], "rb"); if (!f) return 1;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    flash = malloc(sz); if (fread(flash, 1, sz, f) != (size_t)sz) return 1; fclose(f); flash_words = sz / 2;
    uint64_t max = argc > 2 ? strtoull(argv[2], 0, 0) : 1000000; uint32_t start = argc > 3 ? (uint32_t)strtoul(argv[3], 0, 16) : 0x918e;   /* the dword at 0x903e (flash word 0x3e) is the entry point */
    { const char *e = getenv("TOUCHES"); while (e && *e && ntouches < 1) { unsigned long long a = 0, b = 0; unsigned m = 0; int k = 0; if (sscanf(e, "%llu:%llu:%u%n", &a, &b, &m, &k) < 3) break; touches[ntouches].lo = a; touches[ntouches].hi = b; touches[ntouches].mask = m; ntouches++; e += k; if (*e == ',') e++; } }
    if (getenv("PROF")) { prof = (uint32_t *)calloc(0x400000, 4); prof_from = strtoull(getenv("PROF"), 0, 0); }
    spu.rd = spu_mem; spu_reset(&spu); if (getenv("CPUHZ")) cpu_hz = strtod(getenv("CPUHZ"), 0); if (getenv("WAV")) wav_on = 1;
    if (getenv("SHAKE")) { shake_on = 1; }
    if (getenv("TOUCH")) { unsigned long long a = 0, b = 0; unsigned m = 15; sscanf(getenv("TOUCH"), "%llu:%llu:%u", &a, &b, &m); touches[ntouches].lo = a; touches[ntouches].hi = b; touches[ntouches].mask = m; ntouches++; }
    if (getenv("PRESS")) { sscanf(getenv("PRESS"), "%llu:%llu:%d", (unsigned long long *)&press_lo, (unsigned long long *)&press_hi, &press_bit); }
    if (getenv("WWATCH")) sscanf(getenv("WWATCH"), "%x-%x", &wwatch_lo, &wwatch_hi);
    if (getenv("CALLLOG")) calllog = fopen(getenv("CALLLOG"), "w");
    iolog = getenv("IOLOG") != NULL; trace_n = getenv("TRACE") ? atoi(getenv("TRACE")) : 0;
    RAM_CLEAR();
    UnspCore C; memset(&C, 0, sizeof C);
    { const char *e = getenv("PCDUMP"); while (e && *e && npcdump < 16) { pcdump[npcdump++] = strtoul(e, (char **)&e, 16); if (*e == ',') e++; } }
    C.rd = rd; C.wr = wr; C.vectorbase = 0xfff0; C.hook = hook; memset(C.hookmask, 1, sizeof C.hookmask);
    unsp_reset(&C); C.r[U_PC] = start & 0xffff; C.r[U_SR] = (C.r[U_SR] & ~0x3f) | ((start >> 16) & 0x3f);
    static uint32_t cring[512][3]; unsigned cp = 0; uint32_t prevpc = 0;
    uint64_t snaps[64]; int nsnaps = 0, snapi = 0; { const char *e = getenv("SNAPS"); while (e && *e && nsnaps < 64) { snaps[nsnaps++] = strtoull(e, (char **)&e, 0); if (*e == ',') e++; } } if (!nsnaps) snaps[0] = ~0ull;
    uint32_t skip_lo = 0, skip_hi = 0; if (getenv("CTRLSKIP")) sscanf(getenv("CTRLSKIP"), "%x-%x", &skip_lo, &skip_hi);
    uint32_t watch = getenv("WATCH") ? (uint32_t)strtoul(getenv("WATCH"), 0, 16) : 0;
    uint64_t rtci = getenv("RTCI") ? strtoull(getenv("RTCI"), 0, 0) : 4000000;
    uint64_t t10 = getenv("T10") ? strtoull(getenv("T10"), 0, 0) : 24000, t00 = getenv("T00") ? strtoull(getenv("T00"), 0, 0) : 240000, t08 = getenv("T08") ? strtoull(getenv("T08"), 0, 0) : 2400000;
    uint32_t prev = 0; int same = 0; uint64_t framei = getenv("FRAMEI") ? strtoull(getenv("FRAMEI"), 0, 0) : 200000; uint64_t n = 0; static uint32_t ring[256][8]; unsigned rp = 0; uint32_t wander = getenv("WANDER") ? (uint32_t)strtoul(getenv("WANDER"), 0, 16) : 0x100000;
    while (n < max) {
        uint32_t lpc = unsp_lpc(&C);
        if (trace_n && n < (uint64_t)trace_n) fprintf(stderr, "%08llx pc %06x sp %04x r1 %04x r2 %04x r3 %04x r4 %04x sr %04x\n", (unsigned long long)n, lpc, C.r[0], C.r[1], C.r[2], C.r[3], C.r[4], C.r[6]);
        uint32_t sr1 = C.r[1], sr2 = C.r[2], sr3 = C.r[3], sr4 = C.r[4];
        { uint32_t d = lpc - prevpc; if (d > 3 && !(skip_lo && lpc >= skip_lo && lpc <= skip_hi) && !(cp && cring[(cp - 1) & 511][0] == prevpc && cring[(cp - 1) & 511][1] == lpc)) { uint32_t *q = cring[cp++ & 511]; q[0] = prevpc; q[1] = lpc; q[2] = C.r[0]; } prevpc = lpc; }
        { uint32_t *e = ring[rp++ & 255]; e[0] = lpc; for (int k = 0; k < 7; k++) e[k + 1] = C.r[k]; }
        unsp_run(&C, 1); n++; if (stuck) break;
        while (C.cycles >= spu_next) { int l, r; spu_sample(&spu, &l, &r); spu_next += (uint64_t)0; if (wav_on) { if (wavn + 2 > wavcap) { wavcap = wavcap ? wavcap * 2 : 1 << 20; wavbuf = (int16_t *)realloc(wavbuf, wavcap * 2); } wavbuf[wavn++] = (int16_t)(l > 32767 ? 32767 : l < -32768 ? -32768 : l); wavbuf[wavn++] = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r); } spu_acc += cpu_hz / SPU_RATE; spu_next = (uint64_t)spu_acc; }
        if (watch && n % 5000000 == 0) fprintf(stderr, "  n=%llu pc %06x [%04x]=%04x [%04x]=%04x sp %04x\n", (unsigned long long)n, unsp_lpc(&C), watch, RAM(watch), watch + 1, RAM(watch + 1), C.r[0]);
        if (framei && n % framei == 0) { io[0x8a0] |= 0x2000; RAM(0x7063) |= 1; }               /* display frame interrupt (IRQ5) */
        if (t10 && n % t10 == 0) io[0xa10] |= 0x8000;                                       /* timers 7a00 / 7a08 / 7a10 (IRQ4) */
        if (t00 && n % t00 == 0) io[0xa00] |= 0x8000;
        if (t08 && n % t08 == 0) io[0xa08] |= 0x8000;
        io[0x8a2] = (uint16_t)(((io[0xa00] & 0x8000) ? 0x100 : 0) | ((io[0xa08] & 0x8000) ? 0x200 : 0) | ((io[0xa10] & 0x8000) ? 0x400 : 0));
        unsp_irq_line(&C, 5, io[0x8a2] != 0 || spu_beat_irq(&spu));
        if (rtci && n % rtci == 0) io[0x8a0] |= 0x0001;                                        /* IRQ2: RTC / external chip interrupt */
        unsp_irq_line(&C, 3, (io[0x8a0] & 0x0001) != 0);
        unsp_irq_line(&C, 6, (io[0x8a0] & 0x2000) != 0);
        if (touch_pending && C.cycles >= touch_due) { touch_pending = 0; io[0x8a1] |= 0x80; }
        if (C.cycles >= half_next) { half_next += (uint64_t)(cpu_hz / 2.0); half_n++; sbus_reg[0x40] |= 0x01; if (!(half_n & 1)) sbus_reg[0x40] |= 0x02; if (!(half_n % 120)) sbus_reg[0x40] |= 0x04; }   /* RTC chip: half-second / second / minute flags */
        unsp_irq_line(&C, 8, (sbus_reg[0x40] & 0x0f) != 0);
        last_cycles = C.cycles; if (tb_period && C.cycles >= tb_next) { tb_next += tb_period; io[0xb2] |= 0x8000; }                 /* TimeBase C tick (IRQ6) */
        unsp_irq_line(&C, 7, (io[0x8a1] & 0x80) != 0 || (io[0xb2] & 0x8000) != 0);
        if (n >= snaps[snapi] && snapi < nsnaps) { char nm[64]; snprintf(nm, sizeof nm, "snap_%llu.ppm", (unsigned long long)snaps[snapi]); save_ppm(nm); snapi++; }
        if (unsp_lpc(&C) >= wander) { fprintf(stderr, "pc left the code area (>= %06x) after %llu instructions; last 60 instructions (pc sp r1 r2 r3 r4 bp sr):\n", wander, (unsigned long long)n);
            for (int k = 60; k >= 1; k--) { uint32_t *e = ring[(rp - k) & 255]; fprintf(stderr, "  %06x  sp %04x r1 %04x r2 %04x r3 %04x r4 %04x bp %04x sr %04x\n", e[0], e[1], e[2], e[3], e[4], e[5], e[6], e[7]); } break; }
        if (unsp_lpc(&C) == lpc && C.r[1] == sr1 && C.r[2] == sr2 && C.r[3] == sr3 && C.r[4] == sr4) { same++; if (same > 1000) { fprintf(stderr, "stuck at pc %06x after %llu instr\n", lpc, (unsigned long long)n); break; } } else same = 0;
        (void)prev;
    }
    if (getenv("RING")) { fprintf(stderr, "last 40 instructions:\n"); for (int k = 40; k >= 1; k--) { uint32_t *e = ring[(rp - k) & 255]; fprintf(stderr, "  %06x  sp %04x r1 %04x r2 %04x r3 %04x r4 %04x bp %04x sr %04x\n", e[0], e[1], e[2], e[3], e[4], e[5], e[6], e[7]); } }
    if (getenv("CTRL")) { fprintf(stderr, "last control transfers (from -> to, sp):\n"); for (int k = 90; k >= 1; k--) { uint32_t *q = cring[(cp - k) & 511]; fprintf(stderr, "  %06x -> %06x  sp %04x\n", q[0], q[1], q[2]); } }
    fprintf(stderr, "IRQ5 ISR entries: %lu (first at instr %llu %llu %llu %llu)\n", isr5n, isr_at[0], isr_at[1], isr_at[2], isr_at[3]);
    if (getenv("WAV") && wavn) { FILE *o = fopen(getenv("WAV"), "wb"); uint32_t bytes = (uint32_t)(wavn * 2), rate = 70312, br = rate * 4, v32; uint16_t v16;
        fwrite("RIFF", 1, 4, o); v32 = 36 + bytes; fwrite(&v32, 4, 1, o); fwrite("WAVEfmt ", 1, 8, o); v32 = 16; fwrite(&v32, 4, 1, o); v16 = 1; fwrite(&v16, 2, 1, o); v16 = 2; fwrite(&v16, 2, 1, o);
        fwrite(&rate, 4, 1, o); fwrite(&br, 4, 1, o); v16 = 4; fwrite(&v16, 2, 1, o); v16 = 16; fwrite(&v16, 2, 1, o); fwrite("data", 1, 4, o); fwrite(&bytes, 4, 1, o); fwrite(wavbuf, 2, wavn, o); fclose(o); }
    if (prof) { static uint64_t b[0x4000]; uint64_t tot = 0; for (uint32_t a = 0; a < 0x400000; a++) { b[a >> 8] += prof[a]; tot += prof[a]; }
        for (int k = 0; k < 12; k++) { int bi = 0; for (int j = 0; j < 0x4000; j++) if (b[j] > b[bi]) bi = j; fprintf(stderr, "  PROF %06x-%06x %5.1f%%" "%c", bi << 8, (bi << 8) + 255, 100.0 * b[bi] / tot, 10); b[bi] = 0; } }
    fprintf(stderr, "cycles/instr %.2f (cycles %llu)\n", (double)C.cycles / (double)(n ? n : 1), (unsigned long long)C.cycles);
    fprintf(stderr, "done: %llu instr, pc %06x sp %04x sr %04x unknown ops %u\n", (unsigned long long)n, unsp_lpc(&C), C.r[0], C.r[6], C.unknown_n);
    if (getenv("SAVEDUMP")) { fprintf(stderr, "save area words:"); for (int k = 0; k < 24; k++) fprintf(stderr, " %04x", FL_RD(0x7fe000 + k)); fprintf(stderr, "\n"); }
    if (getenv("STACK")) { fprintf(stderr, "stack from sp %04x:", C.r[0]); for (int k = 1; k <= 40; k++) fprintf(stderr, " %04x", RAM((C.r[0] + k) & 0xffff)); fprintf(stderr, "\n"); }
    if (getenv("PPM")) { save_ppm(getenv("PPM")); fprintf(stderr, "video regs:"); for (int k = 0x7000; k < 0x7090; k++) if (RAM(k)) fprintf(stderr, " %04x=%04x", k, RAM(k)); fprintf(stderr, "\n"); int np = 0; for (int k = 0; k < 1024; k++) if (palram[k]) np++; fprintf(stderr, "palette entries nonzero: %d, sprite words nonzero: ", np); int ns = 0; for (int k = 0; k < 0x800; k++) if (spram[k]) ns++; fprintf(stderr, "%d\n", ns); }
    if (getenv("DUMPRAM")) { FILE *o = fopen(getenv("DUMPRAM"), "wb"); for (uint32_t k_ = 0; k_ < 0x9000; k_++) { uint16_t w_ = RAM(k_); fwrite(&w_, 2, 1, o); } fclose(o); }
    fprintf(stderr, "reads/writes by 64K-word page above 0x9000:\n"); for (int p = 0; p < 64; p++) if (pg_r[p] || pg_w[p]) fprintf(stderr, "  page %02x r %llu w %llu\n", p, (unsigned long long)pg_r[p], (unsigned long long)pg_w[p]);
    fprintf(stderr, "0x7000-0x707f block (reads/writes, last written):\n"); for (int k = 0; k < 0x80; k++) if (lcdr[k] || lcdw[k]) fprintf(stderr, "  %04x r %llu w %llu last %04x\n", 0x7000 + k, (unsigned long long)lcdr[k], (unsigned long long)lcdw[k], lcdlast[k]);
    fprintf(stderr, "IO registers touched (reads/writes):\n");
    for (int i = 0; i < 0x1000; i++) if (ioreads[i] || iowrites[i]) fprintf(stderr, "  %04x r %llu w %llu  last %04x\n", 0x7000 + i, (unsigned long long)ioreads[i], (unsigned long long)iowrites[i], io[i]);
    return 0;
}
#endif
