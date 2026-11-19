/* Fast-forward for a delay loop made of nops.
 *
 * The iD L 15th holds its title screen with
 *
 *     024d0d68  xld.w %r4,0xcd13
 *     024d0d6c  nop  (65 of them)
 *     024d0dee  add %r1,0x1
 *     024d0df0  cmp %r1,%r4
 *     024d0df2  jrle 0x24d0d6c
 *
 * 52,500 rounds of 68 instructions: 0.19 s on the toy, 3.6 million instructions here, several seconds of the board's interpreter.
 * The start-up tune's last note is still sounding when the loop begins (the sound follows the emulator 40 ms behind), and it was held
 * for as long as the emulator crawled through those 40 ms (2026-11-19).
 *
 * Nothing in the loop reads or writes anything but its counter and the flags, so at a peripheral tick whole rounds pass at once: the
 * counter and the cycle count move on exactly as if they had run, the program counter stays where it is in the loop. The flags are
 * not touched: rounds are only skipped when the flags already are what they will be a round later, and the counter stays below the
 * limit, so the last rounds run for real. Interrupts arrive at the same cycle counts as without the skip.
 *
 * One cycle per halfword is assumed (the iD L family's timing: the timing model off). Used by app/spinwait.cpp.
 */
#ifndef DELAYLOOP_H
#define DELAYLOOP_H

#include "emu.h"

#define DELAYLOOP_MIN_NOPS 8u          /* shorter ones are not worth a check at every tick */

struct DelayLoop {
    uint32_t head;                     /* the first nop: where the jump goes back to; 0 = no loop found */
    uint32_t nop_bytes;                /* the nops' length: add, cmp and the jump follow them */
    uint8_t  counter, limit;           /* register numbers */
    uint32_t round_cycles;             /* nops + add + cmp + jump */
};
static struct DelayLoop delayloop;
static uint32_t delayloop_rounds;      /* rounds skipped, for the reports */

/* Looks from `lo` to `hi` for "nop ... nop ; add %rC,1 ; cmp %rC,%rL ; jrle <first nop>". Returns 1 when one is there. */
static inline int delayloop_find(Emu *e, uint32_t lo, uint32_t hi)
{
    delayloop.head = 0;
    delayloop_rounds = 0;
    for (uint32_t a = lo; a + 2 * (DELAYLOOP_MIN_NOPS + 3) <= hi; a += 2) {
        if (mem_read16(e, a) != 0x0000u) continue;
        uint32_t end = a;
        while (end < hi && mem_read16(e, end) == 0x0000u) end += 2;
        const uint32_t nops = (end - a) / 2;
        const uint16_t add = mem_read16(e, end), cmp = mem_read16(e, end + 2), jump = mem_read16(e, end + 4);
        const int back = (int8_t)(jump & 0xFF);                      /* in halfwords, from the jump itself */
        if (nops >= DELAYLOOP_MIN_NOPS && (add & 0xFFF0u) == 0x6010u && (cmp & 0xFF0Fu) == (0x2A00u | (add & 0xFu)) &&
            (jump & 0xFF00u) == 0x0E00u && end + 4 + (uint32_t)(2 * back) == a) {
            delayloop.head = a;
            delayloop.nop_bytes = end - a;
            delayloop.counter = (uint8_t)(add & 0xF);
            delayloop.limit = (uint8_t)((cmp >> 4) & 0xF);
            delayloop.round_cycles = nops + 3;
            return delayloop.counter != delayloop.limit;
        }
        a = end;                                                      /* a run of nops that is not this loop */
    }
    return 0;
}

/* Call right after a peripheral tick. At most `max_cycles` pass (under a tick, so the next tick comes when it would have).
 * Returns the number of rounds skipped. */
static inline uint32_t delayloop_tick(Emu *e, uint32_t max_cycles)
{
    const uint32_t at = e->pc - delayloop.head;                       /* nops, then add at nop_bytes, cmp at + 2, the jump at + 4 */
    if (!delayloop.head || at > delayloop.nop_bytes + 4) return 0;
    if (e->hle_stalled || e->halted || (e->pending_irq && e->f_ie)) return 0;
    /* The flags a round later are the ones there are now, when they are what the instruction before leaves on every round: after the
     * add (the CPU is at the cmp) all clear, anywhere else "cmp counter,limit" with the counter below the limit. */
    if (at == delayloop.nop_bytes + 2) { if (e->f_n || e->f_z || e->f_v || e->f_c) return 0; }
    else if (!(e->f_n && !e->f_z && !e->f_v && e->f_c)) return 0;
    const uint32_t counter = e->r[delayloop.counter], limit = e->r[delayloop.limit];
    if (limit > 0x01000000u || counter + 1 >= limit) return 0;        /* small positive numbers only; the last round always runs */
    uint32_t rounds = limit - 1 - counter;
    if (rounds > max_cycles / delayloop.round_cycles) rounds = max_cycles / delayloop.round_cycles;
    e->r[delayloop.counter] = counter + rounds;
    e->cycles += (uint64_t)rounds * delayloop.round_cycles;
    delayloop_rounds += rounds;
    return rounds;
}

#endif
