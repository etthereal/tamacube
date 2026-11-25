/* The 4U's NFC polling loops, without the spinning.
 *
 * While the 4U or 4U+ waits for something on the air (a touch, a store point, another toy) its driver sits in a polling loop that asks the
 * reader chip for three registers, FIFOLevel, Status2 and Error, about 7,000 times a second, and between the request and each answer it
 * counts in a small wait loop. On the toy that is 23 million instructions a second for as long as the reader listens; the board's
 * interpreter does well under a million. Two things are done here, both for the 4U family only and only after the code was found by its
 * own bytes:
 *
 *   1. The wait for an answer ("add r5,1 ; cmp r5,r9 ; jrule ; r4 = [ring count] ; cmp r4,0 ; jreq back", 9 cycles a round): the count can
 *      only change in the serial interrupt, and that is only raised at a peripheral tick, so the rounds up to the next tick are counted in
 *      one go. The registers, the flags and the cycle count end exactly as if the rounds had run.
 *
 *   2. A polling loop that went round and changed nothing: at the top of each such loop (they all start by putting 0x8a 0x88 0x86, the
 *      three read requests, into their buffer) the registers, the driver's variables, the stack next to the loop, the serial port and the
 *      reader chip are compared with what they were at the top of the round before. The same means the round did nothing, and so will
 *      every next one until an interrupt arrives or the chip has something new: until then the time is let pass a tick at a time with
 *      nothing executed, the way the CPU's own halt is run. An interrupt is taken at the top of the loop instead of somewhere inside the
 *      round, at most one round (0.14 ms) late; its handler runs, and the loop is compared again before anything is skipped.
 *      "The round before" has to be a round: the comparison only counts if every instruction since the last top of the loop was inside
 *      the driver and no deeper call had returned past the loop's own stack frame. A loop that is left and entered again in the same
 *      state (a caller that polls once per pass of its own) is never skipped: what its caller does in between is not looked at here.
 *
 *   3. The driver's delay loops ("nop ; add rX,1 ; cmp rX,rN ; jrule back", up to 50,000 rounds: milliseconds at 30 MHz, seconds of the
 *      board's interpreter, with the note that was playing held all that time): once a round has been timed they jump ahead with the
 *      same emulated time, under a tick at a time so interrupts stay on time; the last rounds run.
 *
 * Shared by the firmware (app/emulation.cpp) and the PC harness.
 */
#ifndef NFCSPIN_H
#define NFCSPIN_H

#include <string.h>
#include "emu.h"

#define NFCSPIN_MAX_HEADS    24
#define NFCSPIN_SEARCH_BYTES 0xA000u      /* the driver and the protocol code after it, from the driver's first byte */
#define NFCSPIN_WINDOW_LO    0x4000u      /* the driver's variables: the two serial rings, its tick counter, its buffers and flags */
#define NFCSPIN_WINDOW_BYTES 0x0A00u
#define NFCSPIN_STACK_BYTES  256u
#define NFCSPIN_IO_A         0x300260u    /* interrupt controller */
#define NFCSPIN_IO_A_BYTES   0x40u
#define NFCSPIN_IO_B         0x300B00u    /* the serial port the reader chip is on */
#define NFCSPIN_IO_B_BYTES   0x20u
#define NFCSPIN_WAIT_ROUND_CYCLES 9u

struct NfcSpinChip {                      /* everything of the reader chip a read can show */
    uint8_t reg[0x40];
    uint8_t fifo[PN512_FIFO_N];
    int32_t fifo_n, pend_n, air_n, air_r, tag_out_n, txq_pending;
    uint8_t rx_wait, tag_live;
};

struct NfcSpinShot {
    uint32_t r[16], sp, alr, ahr;
    uint8_t  flags[5];
    uint32_t stack_bytes;
    struct NfcSpinChip chip;
    uint8_t  io_a[NFCSPIN_IO_A_BYTES], io_b[NFCSPIN_IO_B_BYTES];
    uint8_t  window[NFCSPIN_WINDOW_BYTES], stack[NFCSPIN_STACK_BYTES];
};

struct NfcSpin {
    int enabled;
    uint32_t lo;                          /* the driver's first byte */
    uint32_t wait_pc, ring_count;         /* the wait loop's first instruction and the ring count it waits for */
    uint32_t heads[NFCSPIN_MAX_HEADS];
    int head_count;
    uint64_t head_mask;                   /* bit (address / 2) % 64 for each: most instructions are told apart from a loop top by one test */
    uint8_t misses, backoff;              /* comparisons in a row that found a change; then that many loop tops are let go by unlooked at */
    uint32_t at;                          /* the loop top the shot was taken at, 0 = none */
    int armed;
    int in_irq;                           /* an interrupt was let in at the top of a loop that was being skipped ... */
    uint64_t irq_at;                      /* ... at this cycle count: its handler may leave the driver and come back */
    uint64_t skipped_to;                  /* the cycle count the last skip left: unchanged = nothing has run since */
    struct NfcSpinShot *shot;             /* the caller's memory, sizeof(struct NfcSpinShot) */
    uint32_t delay_head;                  /* the delay loop last seen, and when: one round is timed before any is skipped */
    uint64_t delay_at;
    uint32_t wait_skips, wait_rounds, ticks_skipped, arms, shots, delay_skips;   /* for the reports */
};
static struct NfcSpin nfcspin;

static inline void nfcspin_chip(Emu *e, struct NfcSpinChip *c)
{
    const Pn512 *n = &e->nfc;
    memset(c, 0, sizeof *c);
    memcpy(c->reg, n->reg, sizeof c->reg);
    if (n->fifo_n > 0) memcpy(c->fifo, n->fifo, (size_t)(n->fifo_n < PN512_FIFO_N ? n->fifo_n : PN512_FIFO_N));
    c->fifo_n = n->fifo_n; c->pend_n = n->pend_n; c->air_n = n->air_n; c->air_r = n->air_r; c->tag_out_n = n->tag_out_n;
    c->txq_pending = n->txq_w - n->txq_r;
    c->rx_wait = n->rx_wait; c->tag_live = (uint8_t)n->tag_live;
}

static inline void nfcspin_take(Emu *e, struct NfcSpinShot *s)
{
    memcpy(s->r, e->r, sizeof s->r);
    s->sp = e->sp; s->alr = e->alr; s->ahr = e->ahr;
    s->flags[0] = e->f_n; s->flags[1] = e->f_z; s->flags[2] = e->f_v; s->flags[3] = e->f_c; s->flags[4] = e->f_ie;
    nfcspin_chip(e, &s->chip);
    memcpy(s->io_a, &e->ioram[NFCSPIN_IO_A - e->dev.io_base], NFCSPIN_IO_A_BYTES);
    memcpy(s->io_b, &e->ioram[NFCSPIN_IO_B - e->dev.io_base], NFCSPIN_IO_B_BYTES);
    memcpy(s->window, &e->a0ram[NFCSPIN_WINDOW_LO - e->dev.a0ram_base], NFCSPIN_WINDOW_BYTES);
    const uint32_t top = e->dev.a0ram_base + e->dev.a0ram_size;
    s->stack_bytes = 0;
    if (e->sp >= e->dev.a0ram_base && e->sp < top) {
        s->stack_bytes = top - e->sp < NFCSPIN_STACK_BYTES ? top - e->sp : NFCSPIN_STACK_BYTES;
        memcpy(s->stack, &e->a0ram[e->sp - e->dev.a0ram_base], s->stack_bytes);
    }
}

static inline int nfcspin_same(Emu *e, const struct NfcSpinShot *s)
{
    if (memcmp(s->r, e->r, sizeof s->r) || s->sp != e->sp || s->alr != e->alr || s->ahr != e->ahr) return 0;
    if (s->flags[0] != e->f_n || s->flags[1] != e->f_z || s->flags[2] != e->f_v || s->flags[3] != e->f_c || s->flags[4] != e->f_ie) return 0;
    struct NfcSpinChip chip;
    nfcspin_chip(e, &chip);
    if (memcmp(&chip, &s->chip, sizeof chip)) return 0;
    if (memcmp(s->io_a, &e->ioram[NFCSPIN_IO_A - e->dev.io_base], NFCSPIN_IO_A_BYTES)) return 0;
    if (memcmp(s->io_b, &e->ioram[NFCSPIN_IO_B - e->dev.io_base], NFCSPIN_IO_B_BYTES)) return 0;
    if (memcmp(s->window, &e->a0ram[NFCSPIN_WINDOW_LO - e->dev.a0ram_base], NFCSPIN_WINDOW_BYTES)) return 0;
    const uint32_t top = e->dev.a0ram_base + e->dev.a0ram_size;
    if (!s->stack_bytes || e->sp < e->dev.a0ram_base || e->sp >= top) return 0;
    return !memcmp(s->stack, &e->a0ram[e->sp - e->dev.a0ram_base], s->stack_bytes);
}

/* Call once after a game is loaded. `lo` is the first byte of the NFC driver, `shot` memory for one struct NfcSpinShot (it may be NULL:
 * then only the wait loop is done). Returns the number of polling loops found; nothing is switched on unless the wait loop is there. */
static inline int nfcspin_init(Emu *e, uint32_t lo, void *shot)
{
    static const uint16_t wait_code[8] = {0x6015, 0x2a95, 0x1606, 0xc009, 0xb0b7, 0xc009, 0x24b4, 0x1e2e};  /* add r5,1 ; cmp r5,r9 ; jrule +6 ; the time-out's way out */
    static const uint16_t head_code[11] = {0xdffe, 0x6ca4, 0x3414, 0xdffe, 0x6c84, 0xc001, 0x3414, 0xdffe, 0x6c64, 0xc002, 0x3414};
    memset(&nfcspin, 0, sizeof nfcspin);
    if (!e->dev.nfc_pn512) return 0;
    if (NFCSPIN_WINDOW_LO < e->dev.a0ram_base || NFCSPIN_WINDOW_LO + NFCSPIN_WINDOW_BYTES > e->dev.a0ram_base + e->dev.a0ram_size) return 0;
    if (NFCSPIN_IO_A < e->dev.io_base || NFCSPIN_IO_B + NFCSPIN_IO_B_BYTES > e->dev.io_base + e->dev.io_size) return 0;
    nfcspin.lo = lo;
    for (uint32_t a = lo; a < lo + NFCSPIN_SEARCH_BYTES; a += 2) {
        const uint16_t w = mem_read16(e, a);
        if (w == wait_code[0] && !nfcspin.wait_pc) {
            int k = 1;
            while (k < 8 && mem_read16(e, a + 2u * (uint32_t)k) == wait_code[k]) k++;
            /* ... then "xld.w r4,ring" (one extension word and ld.w r4,imm6), "xld.w r4,[r4+4]", "cmp r4,0", "jreq" back to the top */
            const uint16_t ext = mem_read16(e, a + 16), ld = mem_read16(e, a + 18);
            if (k == 8 && (ext & 0xE000) == 0xC000 && (ld & 0xFC0F) == 0x6C04 && mem_read16(e, a + 20) == 0xc004 &&
                mem_read16(e, a + 22) == 0x3044 && mem_read16(e, a + 24) == 0x6804 && mem_read16(e, a + 26) == 0x18f3) {
                nfcspin.wait_pc = a;
                nfcspin.ring_count = (((uint32_t)ext & 0x1FFFu) << 6 | ((uint32_t)ld >> 4 & 0x3Fu)) + 4u;
            }
        }
        if (w == head_code[0] && nfcspin.head_count < NFCSPIN_MAX_HEADS) {
            int k = 1;
            while (k < 11 && mem_read16(e, a + 2u * (uint32_t)k) == head_code[k]) k++;
            if (k == 11) {
                nfcspin.heads[nfcspin.head_count++] = a;
                nfcspin.head_mask |= 1ull << ((a >> 1) & 63u);
            }
        }
    }
    if (!nfcspin.wait_pc || nfcspin.ring_count < e->dev.a0ram_base || nfcspin.ring_count + 4 > e->dev.a0ram_base + e->dev.a0ram_size) {
        memset(&nfcspin, 0, sizeof nfcspin);
        return 0;
    }
    nfcspin.shot = (struct NfcSpinShot *)shot;
    if (!shot) nfcspin.head_count = 0, nfcspin.head_mask = 0;
    nfcspin.enabled = 1;
    return nfcspin.head_count;
}

/* Call before executing an instruction. Returns 1 when the rest of the tick was let pass at the top of a polling loop that does nothing:
 * the caller does not execute. Returns 0 otherwise (a wait loop's rounds may have been counted; the caller executes as usual). */
static inline int nfcspin_step(Emu *e, uint32_t tick_cycles)
{
    if (!nfcspin.enabled) return 0;
    const uint32_t pc = e->pc;
    if (pc - nfcspin.lo >= NFCSPIN_SEARCH_BYTES) {
        if (nfcspin.at && !nfcspin.in_irq) nfcspin.at = 0, nfcspin.armed = 0;                 /* out of the driver: that was not a round */
        return 0;
    }
    if (nfcspin.at && !nfcspin.in_irq && e->sp > nfcspin.shot->sp) nfcspin.at = 0, nfcspin.armed = 0;   /* the loop's function has returned */
    if (pc == nfcspin.wait_pc) {
        /* Here from the "jreq" (or from the check before the loop) with the ring empty: r4 is 0 and the flags are those of "cmp 0,0". */
        if (e->halted || e->hle_stalled || (e->pending_irq && e->f_ie)) return 0;
        if (e->r[4] != 0 || !e->f_z || e->f_n || e->f_v || e->f_c || mem_read32(e, nfcspin.ring_count) != 0) return 0;
        const uint64_t used = e->cycles - e->last_tick;
        if (used + NFCSPIN_WAIT_ROUND_CYCLES >= tick_cycles || e->r[5] >= e->r[9]) return 0;
        uint32_t rounds = (uint32_t)((tick_cycles - 1 - used) / NFCSPIN_WAIT_ROUND_CYCLES);   /* whole rounds that end before the tick is due */
        const uint32_t left = e->r[9] - e->r[5] - 1;                                          /* the last round before the time-out runs itself */
        if (rounds > left) rounds = left;
        if (!rounds) return 0;
        e->r[5] += rounds;
        e->cycles += (uint64_t)rounds * NFCSPIN_WAIT_ROUND_CYCLES;
        nfcspin.wait_skips++;
        nfcspin.wait_rounds += rounds;
        return 0;
    }
    if (!((nfcspin.head_mask >> ((pc >> 1) & 63u)) & 1u)) return 0;
    int head = 0;
    for (int i = 0; i < nfcspin.head_count; i++) if (nfcspin.heads[i] == pc) { head = 1; break; }
    if (!head) return 0;
    if (e->halted || e->hle_stalled) return 0;
    const int quiet = !e->ir_tx_ready_at;                                                     /* no byte on its way to the chip */
    if (nfcspin.in_irq) {
        nfcspin.in_irq = 0;
        if (e->cycles - nfcspin.irq_at > 3000000u) nfcspin.at = 0, nfcspin.armed = 0;         /* 0.1 s: that was more than a handler */
    }
    if (nfcspin.armed && nfcspin.at == pc && nfcspin.skipped_to == e->cycles) {
        /* Nothing has run since the last skip, only a tick: the chip is all that can have changed. */
        struct NfcSpinChip chip;
        nfcspin_chip(e, &chip);
        if (memcmp(&chip, &nfcspin.shot->chip, sizeof chip)) nfcspin.armed = 0;
    } else if (nfcspin.at == pc && quiet && nfcspin_same(e, nfcspin.shot)) {
        if (!nfcspin.armed) nfcspin.arms++;
        nfcspin.armed = 1;                                                                    /* the round that just ended changed nothing */
        nfcspin.misses = 0;
    } else {
        /* A loop whose every round changes something (it counts, or data is coming in) is not worth a 3 KB copy each round. */
        if (nfcspin.at == pc && !nfcspin.backoff && ++nfcspin.misses >= 8) nfcspin.misses = 0, nfcspin.backoff = 64;
        nfcspin.armed = 0;
    }
    if (!nfcspin.armed) {
        nfcspin.at = 0;
        if (nfcspin.backoff) { nfcspin.backoff--; return 0; }
        if (quiet) { nfcspin_take(e, nfcspin.shot); nfcspin.at = pc; nfcspin.shots++; }
        return 0;
    }
    if (e->pending_irq && e->f_ie) {                                                          /* its handler runs now; the loop is compared again after it */
        nfcspin.in_irq = 1;
        nfcspin.irq_at = e->cycles;
        return 0;
    }
    if (e->cycles - e->last_tick < tick_cycles) e->cycles = e->last_tick + tick_cycles;
    nfcspin.skipped_to = e->cycles;
    nfcspin.ticks_skipped++;
    return 1;
}

#define NFCSPIN_DELAY_MAX_CYCLES       1000u   /* per step: under a tick */
#define NFCSPIN_DELAY_MAX_ROUND_CYCLES 40u     /* more than this and something else (an interrupt) ran in that round */

/* Call after executing an instruction. */
static inline void nfcspin_delay(Emu *e)
{
    const uint32_t pc = e->pc;
    if (!nfcspin.enabled || pc - nfcspin.lo >= NFCSPIN_SEARCH_BYTES) return;
    if (mem_read16(e, pc) != 0) return;                                                       /* nop */
    const uint16_t add = mem_read16(e, pc + 2), compare = mem_read16(e, pc + 4), branch = mem_read16(e, pc + 6);
    if ((add & 0xFFF0) != 0x6010) return;                                                     /* add rX,1 */
    const uint32_t x = add & 15u;
    if ((compare & 0xFF0F) != (0x2A00u | x) || (branch != 0x16FD && branch != 0x17FD && branch != 0x0EFD)) return;
    const uint64_t round = e->cycles - nfcspin.delay_at;
    const int timed = nfcspin.delay_head == pc;
    nfcspin.delay_head = pc;
    nfcspin.delay_at = e->cycles;
    if (!timed || (e->pending_irq && e->f_ie)) return;
    if (!round || round > NFCSPIN_DELAY_MAX_ROUND_CYCLES) return;
    const uint32_t limit = e->r[(compare >> 4) & 15];
    if (limit > 0x100000u || e->r[x] + 1 >= limit) return;
    uint32_t rounds = limit - 1 - e->r[x];
    if (rounds > NFCSPIN_DELAY_MAX_CYCLES / (uint32_t)round) rounds = NFCSPIN_DELAY_MAX_CYCLES / (uint32_t)round;
    e->r[x] += rounds;
    e->cycles += (uint64_t)rounds * round;
    nfcspin.delay_at = e->cycles;
    nfcspin.delay_skips++;
}

#endif
