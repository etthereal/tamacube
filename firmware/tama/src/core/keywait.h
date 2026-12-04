/* Fast-forward for the 4U's key waits.
 *
 * On every press of A, B or C the 4U and the 4U+ go through a short wait in the key interrupt, one loop per key:
 *
 *     [counter] = 0
 *     024d00e6  ld.ub  %r4,[%r7]        r7 = 0x300380, the key port (bit 0 A, bit 1 B, bit 2 C; low while the key is held)
 *     024d00e8  and    %r4,0x1          0x2 in B's loop, 0x4 in C's
 *     024d00ea  cmp    %r4,0x0
 *     024d00ec  jrne   024d00fc         the key let go: out
 *     024d00ee  ld.uh  %r4,[%r5]        r5 = the key's counter (0x1526, 0x1528, 0x152a on the 4U)
 *     024d00f0  add    %r4,0x1
 *     024d00f2  ld.h   [%r5],%r4
 *     024d00f4  ld.uh  %r4,[%r5]
 *     024d00f6  ld.uh  %r4,%r4
 *     024d00f8  cmp    %r4,%r6          r6 = 0x5FF
 *     024d00fa  jrule  024d00e6
 *
 * 1,536 rounds of 11 instructions while the key is held: under a millisecond on the toy, about 17,000 instructions for the board's
 * interpreter on every press. Where keys come fast (the name entry of the first start, 3 presses a second) these loops were half of
 * everything the game ran and it fell to 0.82 of real time (a board recording, 2026-12-03).
 *
 * A round reads the key port and the counter and writes only the counter; everything else it leaves (r4 and the flags) is set again by
 * the next round before it is used. The key port only changes at a tick, never inside one. So at the top of a loop, with its key held,
 * whole rounds pass at once up to just before the next tick: the counter and the cycle count move on exactly as if they had run, and the
 * last rounds always run for real (they leave r4 and the flags as the game expects). The time of a round is measured from the game's own
 * rounds, not assumed. Interrupts arrive at the same cycle counts as without the skip.
 *
 * (The P's has the same three loops; a skip for its A loop was tried on 2026-11-29 and shelved with the work it belonged to.)
 */
#ifndef KEYWAIT_H
#define KEYWAIT_H

#include "emu.h"

#define KEYWAIT_KEYPORT      0x300380u
#define KEYWAIT_LIMIT        0x5ffu
#define KEYWAIT_SEARCH_LO    0x024c0000u   /* the 4U has them at 024d00e6 / 01d6 / 02c8, the 4U+ at 0250011a / 020a / 02fc */
#define KEYWAIT_SEARCH_BYTES 0x00080000u
#define KEYWAIT_MAX          3

struct KeyWait {
    int enabled, count;
    uint32_t head[KEYWAIT_MAX];
    uint8_t bit[KEYWAIT_MAX];             /* the key's bit in the port */
    uint32_t lo, span;                    /* the heads lie in [lo, lo + span] */
    uint32_t round_cycles;                /* measured: 0 until two rounds in a row took the same time */
    uint32_t seen_head, seen_counter, candidate;   /* the last arrival at a top: which loop, its counter, the time of the round before */
    uint64_t seen_cycles, seen_tick;
    uint32_t entered, skipped;            /* for the reports: arrivals with a skip, rounds skipped */
};
static struct KeyWait keywait;

/* Call once after the game is loaded: on only for the 4U and the 4U+, and only when all three loops are found by their code.
 * Returns the number of loops. */
static inline int keywait_init(Emu *e)
{
    /* ld.ub r4,[r7] ; and r4,bit ; cmp r4,0 ; jrne +8 ; ld.uh r4,[r5] ; add r4,1 ; ld.h [r5],r4 ; ld.uh r4,[r5] ; ld.uh r4,r4 ; cmp r4,r6 ; jrule top */
    static const uint16_t code[11] = {0x2474, 0x7004, 0x6804, 0x1a08, 0x2c54, 0x6014, 0x3854, 0x2c54, 0xad44, 0x2a64, 0x16f6};
    memset(&keywait, 0, sizeof keywait);
    if (!e->dev.nfc_pn512) return 0;
    if (KEYWAIT_SEARCH_LO < e->dev.rom_base || KEYWAIT_SEARCH_LO + KEYWAIT_SEARCH_BYTES > e->dev.rom_base + e->dev.rom_size) return 0;
    for (uint32_t a = KEYWAIT_SEARCH_LO; a + sizeof code <= KEYWAIT_SEARCH_LO + KEYWAIT_SEARCH_BYTES; a += 2) {
        if (mem_read16(e, a) != code[0]) continue;
        const uint16_t and_word = mem_read16(e, a + 2);
        const uint32_t bit = (uint32_t)and_word >> 4 & 0x3fu;
        if ((and_word & 0xfc0fu) != code[1] || (bit != 1 && bit != 2 && bit != 4)) continue;
        int k = 2;
        while (k < 11 && mem_read16(e, a + 2u * (uint32_t)k) == code[k]) k++;
        if (k < 11) continue;
        if (keywait.count == KEYWAIT_MAX) { keywait.count = 0; break; }   /* more than the three known: not this skip's game */
        keywait.head[keywait.count] = a;
        keywait.bit[keywait.count++] = (uint8_t)bit;
    }
    if (keywait.count != KEYWAIT_MAX) { memset(&keywait, 0, sizeof keywait); return 0; }
    keywait.lo = keywait.head[0];
    keywait.span = keywait.head[KEYWAIT_MAX - 1] - keywait.head[0];
    keywait.enabled = 1;
    return keywait.count;
}

/* Call before executing an instruction. At the top of a loop with its key held, rounds pass up to just before the next tick
 * (`tick_cycles` after the last); returns 1 when it skipped (the caller executes nothing this step: the top of the loop comes up again). */
static inline int keywait_step(Emu *e, uint32_t tick_cycles)
{
    if (!keywait.enabled || e->pc - keywait.lo > keywait.span) return 0;
    int i = 0;
    while (i < KEYWAIT_MAX && e->pc != keywait.head[i]) i++;
    if (i == KEYWAIT_MAX) return 0;
    if (e->hle_stalled || e->halted || (e->pending_irq && e->f_ie)) return 0;
    const uint32_t at = e->r[5];
    if (e->r[7] != KEYWAIT_KEYPORT || e->r[6] != KEYWAIT_LIMIT) return 0;
    if ((at & 1u) || at < e->dev.a0ram_base || at + 2 > e->dev.a0ram_base + e->dev.a0ram_size) return 0;
    const uint32_t counter = mem_read16(e, at);
    /* the time of one round, from two real rounds in a row of the same loop with no tick between them */
    if (e->pc == keywait.seen_head && counter == keywait.seen_counter + 1 && e->last_tick == keywait.seen_tick && e->cycles > keywait.seen_cycles) {
        const uint32_t took = (uint32_t)(e->cycles - keywait.seen_cycles);
        if (!keywait.round_cycles && took == keywait.candidate) keywait.round_cycles = took;
        keywait.candidate = took;
    }
    keywait.seen_head = e->pc;
    keywait.seen_counter = counter;
    keywait.seen_cycles = e->cycles;
    keywait.seen_tick = e->last_tick;
    const uint32_t rc = keywait.round_cycles;
    if (!rc || (mem_read8(e, KEYWAIT_KEYPORT) & keywait.bit[i])) return 0;       /* not measured yet, or the key let go: the loop leaves */
    if (counter + 2 > KEYWAIT_LIMIT) return 0;                                    /* the last rounds always run */
    const uint32_t used = (uint32_t)(e->cycles - e->last_tick);
    if (used + 2 * rc > tick_cycles) return 0;                                    /* room for the skip and one real round before the tick */
    uint32_t rounds = (tick_cycles - used) / rc - 1;
    if (rounds > KEYWAIT_LIMIT - 1 - counter) rounds = KEYWAIT_LIMIT - 1 - counter;
    if (!rounds) return 0;
    mem_write16(e, at, (uint16_t)(counter + rounds));
    e->cycles += (uint64_t)rounds * rc;
    keywait.seen_counter = counter + rounds;                                      /* (the next real round is measured from here) */
    keywait.seen_cycles = e->cycles;
    keywait.entered++;
    keywait.skipped += rounds;
    return 1;
}

#endif
