/* Fast-forward for the 4U's wait for the end of a tune.
 *
 * After a confirming key the 4U and the 4U+ start a short tune and wait until it is over (the routine at 024dd6e4 on the 4U):
 *
 *     024dd6e4  xld.w  %r4,0x14e6       sound switched off: no wait
 *     024dd6e8  ld.ub  %r4,[%r4]
 *     024dd6ea  cmp    %r4,0x0
 *     024dd6ec  jreq   024dd6fa
 *     024dd6ee  xld.w  %r5,0x84268      the flag the sound interrupt sets when the tune has ended
 *     024dd6f4  ld.w   %r4,[%r5]
 *     024dd6f6  cmp    %r4,0x0
 *     024dd6f8  jreq   024dd6f4
 *     024dd6fa  ret
 *
 * A quarter of a second of the toy's time in a three-instruction loop: about 140,000 instructions for the board's interpreter, which
 * takes it half a second. It runs on every letter confirmed in the name entry, on RESET, on the first screens after it (a board
 * recording, 2026-12-03: the game at 0.82 to 0.9 of real time there).
 *
 * A round reads the flag and writes nothing; r4 and the flags it leaves are set again by the next round before anything uses them.
 * Only an interrupt can set the flag, and interrupts only come up at a tick. So at the top of the loop, with the flag still 0, whole
 * rounds pass at once up to just before the next tick: the cycle count moves on exactly as if they had run, and the last round before
 * each tick always runs for real. The time of a round is measured from the game's own rounds, not assumed. Interrupts arrive at the same
 * cycle counts as without the skip, so the tune and everything after it keep their times.
 *
 * (The P's has the same loop; it is left as it is.)
 */
#ifndef TUNEWAIT_H
#define TUNEWAIT_H

#include "emu.h"

#define TUNEWAIT_SEARCH_LO    0x024c0000u   /* the 4U has the loop at 024dd6f4, the 4U+ at 0250dc20 */
#define TUNEWAIT_SEARCH_BYTES 0x00080000u
#define TUNEWAIT_ROUND_MAX    64u           /* a round is three instructions: anything longer is not one */

struct TuneWait {
    int enabled, found;
    uint32_t head, flag;                  /* the top of the loop, and the flag it waits for */
    uint32_t round_cycles;                /* measured: 0 until two rounds in a row took the same time */
    uint32_t candidate;
    uint64_t seen_cycles, seen_tick;      /* the last arrival at the top */
    uint32_t entered, skipped;            /* for the reports: arrivals with a skip, rounds skipped */
};
static struct TuneWait tunewait;

/* Call once after the game is loaded: on only for the 4U and the 4U+, and only when exactly one loop of this shape is found. */
static inline int tunewait_init(Emu *e)
{
    memset(&tunewait, 0, sizeof tunewait);
    if (!e->dev.nfc_pn512) return 0;
    if (TUNEWAIT_SEARCH_LO < e->dev.rom_base || TUNEWAIT_SEARCH_LO + TUNEWAIT_SEARCH_BYTES > e->dev.rom_base + e->dev.rom_size) return 0;
    int found = 0;
    uint32_t head = 0, flag = 0;
    for (uint32_t a = TUNEWAIT_SEARCH_LO + 16; a + 8 <= TUNEWAIT_SEARCH_LO + TUNEWAIT_SEARCH_BYTES; a += 2) {
        /* ld.w r4,[r5] ; cmp r4,0 ; jreq top ; ret */
        if (mem_read16(e, a) != 0x3054 || mem_read16(e, a + 2) != 0x6804 || mem_read16(e, a + 4) != 0x18fe || mem_read16(e, a + 6) != 0x0640) continue;
        /* before it: xld.w r4,switch ; ld.ub r4,[r4] ; cmp r4,0 ; jreq out ; xld.w r5,flag (two extension words) */
        const uint16_t e0 = mem_read16(e, a - 16), l0 = mem_read16(e, a - 14), e1 = mem_read16(e, a - 6), e2 = mem_read16(e, a - 4), l1 = mem_read16(e, a - 2);
        if ((e0 & 0xe000u) != 0xc000u || (l0 & 0xfc0fu) != 0x6c04u || mem_read16(e, a - 12) != 0x2444 || mem_read16(e, a - 10) != 0x6804 ||
            mem_read16(e, a - 8) != 0x1807 || (e1 & 0xe000u) != 0xc000u || (e2 & 0xe000u) != 0xc000u || (l1 & 0xfc0fu) != 0x6c05u) continue;
        found++;
        head = a;
        flag = ((uint32_t)e1 & 0x1fffu) << 19 | ((uint32_t)e2 & 0x1fffu) << 6 | ((uint32_t)l1 >> 4 & 0x3fu);
    }
    if (found != 1 || (flag & 3u) || flag < e->dev.dstram_base || flag + 4 > e->dev.dstram_base + e->dev.dstram_size) return 0;
    tunewait.head = head;
    tunewait.flag = flag;
    tunewait.found = tunewait.enabled = 1;
    return 1;
}

/* Call before executing an instruction. At the top of the loop with the flag still 0, rounds pass up to just before the next tick
 * (`tick_cycles` after the last); returns 1 when it skipped (the caller executes nothing this step: the top of the loop comes up again). */
static inline int tunewait_step(Emu *e, uint32_t tick_cycles)
{
    if (!tunewait.enabled || e->pc != tunewait.head) return 0;
    if (e->hle_stalled || e->halted || (e->pending_irq && e->f_ie)) return 0;
    if (e->r[5] != tunewait.flag) return 0;
    /* the time of one round, from two arrivals in a row with no tick between them */
    if (e->last_tick == tunewait.seen_tick && e->cycles > tunewait.seen_cycles && e->cycles - tunewait.seen_cycles <= TUNEWAIT_ROUND_MAX) {
        const uint32_t took = (uint32_t)(e->cycles - tunewait.seen_cycles);
        if (!tunewait.round_cycles && took == tunewait.candidate) tunewait.round_cycles = took;
        tunewait.candidate = took;
    }
    tunewait.seen_cycles = e->cycles;
    tunewait.seen_tick = e->last_tick;
    const uint32_t rc = tunewait.round_cycles;
    if (!rc || mem_read32(e, tunewait.flag)) return 0;                             /* not measured yet, or the tune has ended: the loop leaves */
    const uint32_t used = (uint32_t)(e->cycles - e->last_tick);
    if (used + 2 * rc > tick_cycles) return 0;                                    /* room for the skip and one real round before the tick */
    const uint32_t rounds = (tick_cycles - used) / rc - 1;
    if (!rounds) return 0;
    e->cycles += (uint64_t)rounds * rc;
    tunewait.seen_cycles = e->cycles;                                             /* (the next real round is measured from here) */
    tunewait.entered++;
    tunewait.skipped += rounds;
    return 1;
}

#endif
