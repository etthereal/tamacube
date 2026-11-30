/* The record search of the P's and the 4U, done natively.
 *
 * Both games keep a table of 100-byte records in their flash (the P's 150 of them, the 4U 100) and look through all of it very often:
 * the P's about 20 times a second in its room, 137 times a second while the egg is waiting, 50 times a second after a connection
 * attempt, and at every attention call. One pass is about 18 instructions per record, which made this loop 60 to 75% of everything the
 * interpreter ran in those scenes (the 4U's attention call played 30% slow because of it, November 2026).
 *
 * The loop is the same code in both games but for three registers (the 4U: pointer r8, result r0, index r3; the P's: r12, r11, r13):
 *
 *   head:  ld.w r4,[ptr] ; cmp r4,r6 ; jreq.d take ; cmp r6,0 ; jrge next        the record's key is r6, or r6 is negative (any key)
 *   take:  ld.w r4,[ptr+4]                                                        its kind: 0, 1, 2 or anything else
 *          ... kind 0 / 1 / 2 with bit 2 / 8 / 4 of r7 set: found when r5 == r9 or r9 < 0, else r5 += 1
 *          ... any other kind with bit 1 of r7 set: found
 *          found: ld.w res,0
 *          cmp res,0 ; jreq done
 *   next:  sub idx,1 ; sub ptr,0x64 ; cmp idx,0 ; jrge head
 *   done:
 *
 * Here the records that neither match nor count (they change nothing but idx and ptr) are passed at once, with the cycles the game's
 * code would have taken for each of them: one cycle per instruction halfword, the timing of these games. A record that would be found
 * or counted is left to the game's own code, and so is the record during which the next peripheral tick falls: the tick, and with it
 * every interrupt, comes at the same cycle count as without this, so a run with the shortcut is cycle for cycle the run without it.
 * Used by app/emulation.cpp; found by its code bytes, so a ROM without the loop simply runs as it is. */
#ifndef RECSEARCH_H
#define RECSEARCH_H

#include "emu.h"

#define RECSEARCH_WORDS 46
#define RECSEARCH_RECORD_BYTES 0x64u
#define RECSEARCH_MAX_INDEX 0xFFFFu          /* an index above this is not this loop's: left to the game's code */

/* The loop as in the 4U. Words 0, 6 and 43 carry the pointer's register, 38 and 39 the result's, 41 and 44 the index's. */
static const uint16_t recsearch_code[RECSEARCH_WORDS] = {
    0x3084, 0x2A64, 0x1903, 0x6806, 0x0A25, 0xC004, 0x3084, 0x6814, 0x190F, 0x6814, 0x0906, 0x6824, 0x6804, 0x1807, 0x1F15, 0x2E74,
    0x190A, 0x2E74, 0x1F12, 0x7014, 0x2E74, 0x1F06, 0x7024, 0x2E74, 0x1F03, 0x7084, 0x7044, 0x6804, 0x190B, 0x2A95, 0x1908, 0x6809,
    0x0C06, 0x1F06, 0x6015, 0x7014, 0x6804, 0x1802, 0x6C00, 0x6800, 0x1806, 0x6413, 0xC001, 0x6648, 0x6803, 0x0AD3};

struct RecSearch {
    uint32_t pc;                 /* the loop's first instruction; 1 (an address no code runs from) while not found */
    uint8_t  ptr, res, idx;      /* register numbers */
    uint8_t  mode;               /* 0 off, 1 on, 2 verify: the game's code runs and is compared with what was worked out */
    uint32_t calls, entries;     /* for the reports: times records were passed, and how many */
    uint32_t ok, bad;            /* verify mode */
    uint32_t cycles_off;         /* verify mode: passes whose cycle count was not the one worked out */
    uint64_t verify_cycles, verify_entries;
    struct { uint8_t active; uint32_t sp, idx, ptr, r4, entries; uint64_t cycles, charge; } verify;
};
static struct RecSearch recsearch = {1, 8, 0, 3, 1};

#define RECSEARCH_DONE(rs) ((rs)->pc + 2u * RECSEARCH_WORDS)   /* the "cmp res,0" after the loop */

/* The register field of word `at` (bits 4-7 for the loads from [ptr], bits 0-3 for the others). */
static inline int recsearch_shift(int at) { return at == 0 || at == 6 ? 4 : 0; }
static inline int recsearch_has_reg(int at) { return at == 0 || at == 6 || at == 38 || at == 39 || at == 41 || at == 43 || at == 44; }

/* Is the loop at `a`? Fills in the three registers. */
static inline int recsearch_at(Emu *e, uint32_t a, struct RecSearch *rs)
{
    uint8_t reg[RECSEARCH_WORDS];
    for (int k = 0; k < RECSEARCH_WORDS; k++) {
        const uint16_t w = mem_read16(e, a + 2u * (uint32_t)k);
        if (!recsearch_has_reg(k)) { if (w != recsearch_code[k]) return 0; continue; }
        const int s = recsearch_shift(k);
        if ((w & ~(0xFu << s)) != (recsearch_code[k] & ~(0xFu << s))) return 0;
        reg[k] = (uint8_t)((w >> s) & 0xFu);
    }
    if (reg[6] != reg[0] || reg[43] != reg[0] || reg[39] != reg[38] || reg[44] != reg[41]) return 0;
    const uint8_t p = reg[0], r = reg[38], i = reg[41];
    /* r4 to r7 and r9 are the loop's own; the three must be others, and different ones */
    if (p == r || p == i || r == i) return 0;
    for (int k = 0; k < 3; k++) { const uint8_t x = k == 0 ? p : k == 1 ? r : i; if ((x >= 4 && x <= 7) || x == 9) return 0; }
    rs->ptr = p; rs->res = r; rs->idx = i;
    return 1;
}

/* Call once after the game is loaded. `lo` to `hi`: where to look. `one_cycle_timing`: the game runs at one cycle per halfword
 * (the cycles charged here assume it). Returns 1 when the loop was found. */
static inline int recsearch_init(Emu *e, uint32_t lo, uint32_t hi, int one_cycle_timing)
{
    const uint8_t mode = recsearch.mode;
    memset(&recsearch, 0, sizeof recsearch);
    recsearch.pc = 1; recsearch.mode = mode;
    if (!one_cycle_timing) return 0;
    for (uint32_t a = lo; a + 2u * RECSEARCH_WORDS <= hi; a += 2) {
        if (mem_read16(e, a + 2) != recsearch_code[1] || mem_read16(e, a + 4) != recsearch_code[2]) continue;
        if (recsearch_at(e, a, &recsearch)) { recsearch.pc = a; return 1; }
    }
    return 0;
}

/* The cycles the game's code takes for the record at `ptr` when it changes nothing, or 0 when the record would be found or counted
 * (then the game's code has to run it). r6 and r7 as the loop has them. *r4: what the code leaves in its work register. */
static inline uint32_t recsearch_record(Emu *e, uint32_t ptr, uint32_t r6, uint32_t r7, uint32_t *r4)
{
    const uint32_t key = mem_read32(e, ptr);
    if (key != r6 && (int32_t)r6 >= 0) {
        *r4 = key;
        return 10;                                         /* ld cmp jreq.d cmp jrge ; sub ext sub cmp jrge */
    }
    uint32_t cycles = key == r6 ? 4 : 5;                   /* ld cmp jreq.d cmp (; jrge not taken) */
    *r4 = 0;                                               /* r7 and the kind's bit, which is 0 for a record that changes nothing */
    const int32_t kind = (int32_t)mem_read32(e, ptr + 4);
    cycles += 5;                                           /* ext ld ; cmp ; jreq.d cmp */
    uint32_t bit;
    if (kind == 1)      { cycles += 3; bit = 8; }          /* ld jp.d and */
    else if (kind == 2) { cycles += 2 + 2 + 1; bit = 4; }  /* jrgt.d cmp ; jreq.d ld ; and */
    else if (kind == 0) { cycles += 2 + 2 + 3; bit = 2; }  /* jrgt.d cmp ; cmp jreq ; ld jp.d and */
    else {                                                 /* any other kind: found when bit 1 of r7 is set */
        if (r7 & 1u) return 0;
        cycles += kind > 2 ? 2 + 2 + 2 : 2 + 2 + 2 + 1;    /* jrgt.d cmp ; jreq.d ld ; jp.d and   or   jrgt.d cmp ; cmp jreq ; jp.d ld ; and */
        return cycles + 2 + 2 + 5;                         /* cmp jreq ; cmp jreq ; sub ext sub cmp jrge */
    }
    if (r7 & bit) return 0;                                /* found, or counted in r5 */
    return cycles + 3 + 2 + 5;                             /* cmp jreq.d cmp ; cmp jreq ; sub ext sub cmp jrge */
}

/* Call after an instruction has run (the CPU may now stand at the loop's head). `tick_cycles`: the peripheral tick's length. */
static inline void recsearch_step(Emu *e, uint32_t tick_cycles)
{
    struct RecSearch *rs = &recsearch;
    if (rs->verify.active) {
        if (e->pc != RECSEARCH_DONE(rs) || e->sp != rs->verify.sp) return;
        /* the cycles are not compared: an interrupt taken during the pass adds its handler's (see cycles_off in the report) */
        const int same = e->r[rs->idx] == rs->verify.idx && e->r[rs->ptr] == rs->verify.ptr && e->r[4] == rs->verify.r4;
        if (same) rs->ok++; else rs->bad++;
        if (e->cycles - rs->verify.cycles != rs->verify.charge) rs->cycles_off++;
        rs->verify_cycles += e->cycles - rs->verify.cycles;
        rs->verify_entries += rs->verify.entries;
        rs->verify.active = 0;
        return;
    }
    if (e->pc != rs->pc || !rs->mode || (e->pending_irq && e->f_ie) || e->r[rs->idx] > RECSEARCH_MAX_INDEX) return;
    const uint32_t r6 = e->r[6], r7 = e->r[7];
    uint32_t idx = e->r[rs->idx], ptr = e->r[rs->ptr], entries = 0, r4 = 0;
    uint64_t charge = 0;
    /* verify: the whole of a pass in which nothing is found is worked out, the game's code runs it, and the two are compared at the end */
    const uint64_t room = rs->mode == 2 ? ~0ull : (e->cycles - e->last_tick < tick_cycles ? tick_cycles - (e->cycles - e->last_tick) : 0);
    for (;;) {
        uint32_t work;
        const uint32_t c = recsearch_record(e, ptr, r6, r7, &work);
        if (!c || charge + c >= room) break;               /* the game's code runs this record: it matters, or the tick falls in it */
        charge += c; entries++; r4 = work;
        idx--; ptr -= RECSEARCH_RECORD_BYTES;
        if ((int32_t)idx < 0) break;                       /* the table's end: the loop falls through to "done" */
    }
    if (rs->mode == 2) {
        if ((int32_t)idx >= 0) return;                     /* something is found in this pass: not compared */
        rs->calls++; rs->entries += entries;
        rs->verify.active = 1; rs->verify.sp = e->sp; rs->verify.idx = idx; rs->verify.ptr = ptr; rs->verify.r4 = r4;
        rs->verify.entries = entries; rs->verify.cycles = e->cycles; rs->verify.charge = charge;
        return;
    }
    if (!entries) return;
    rs->calls++; rs->entries += entries;
    e->r[rs->idx] = idx; e->r[rs->ptr] = ptr; e->r[4] = r4;
    e->cycles += charge;
    e->f_n = (uint8_t)(idx >> 31); e->f_z = idx == 0; e->f_v = 0; e->f_c = 0;   /* what the last "cmp idx,0" leaves */
    if ((int32_t)idx < 0)
        e->pc = RECSEARCH_DONE(rs);                        /* the table's end; else the CPU stays at the head, with the next record */
}

#endif
