/* Generic idle-loop detector for the iD L firmware's polling loops.
 *
 * The firmware often waits for an interrupt-driven flag in a loop of a few hundred instructions
 * (menus, countdowns). Interpreting that at 100% CPU is far too slow on the ESP32, but a pass
 * through such a loop changes nothing: if the same point in the code is reached twice with identical
 * registers and RAM, with no hardware register written, and nothing read except the key port, then
 * only an interrupt or a key change can alter the outcome. The emulator then advances whole ticks
 * (timers, RTC, key scan keep running) without executing instructions until one of those happens.
 *
 * Use: call idle_tick() at every periph tick, idle_visit() when pc == idle_cand_pc and
 * idle_cand_armed, and skip instruction execution while idle_mode is set.
 */
#ifndef IDLE_H
#define IDLE_H

#include "emu.h"

#define IDLE_KEYPORT 0x300380u
#define IDLE_OTHER_VISITS 16      /* visits with other registers before a candidate is given up (the maze's inner loop has 8 rounds) */

typedef struct IdleDet {
    uint32_t cand_pc, cand_hash, key;
    uint32_t cand_regs;                   /* the registers' part of the state at the first visit (idle_regs) */
    uint8_t  other;                       /* how often the candidate came up again with other registers (an inner loop, or busy code) */
    uint64_t cand_cyc;
    uint8_t  armed, seen, mode;
    uint8_t  wait, ticks_armed, misses;   /* misses: candidates in a row that were not idle (each costs two 64 KB hashes) */
    uint32_t visits, hits, ticks_idle;
} IdleDet;

/* The registers, the flags and the counts of hardware writes: the part of the state that is cheap to look at. */
static inline uint32_t idle_regs(Emu *e)
{
    uint32_t h = 2166136261u;
    for (int i = 0; i < 16; i++) h = (h ^ e->r[i]) * 16777619u;
    h = (h ^ e->sp) * 16777619u; h = (h ^ e->alr) * 16777619u; h = (h ^ e->ahr) * 16777619u;
    h = (h ^ (uint32_t)(e->f_n | (e->f_z << 1) | (e->f_v << 2) | (e->f_c << 3) | (e->f_ie << 4) | (e->il << 8))) * 16777619u;
    h = (h ^ (uint32_t)(e->lcd_writes + e->io_writes)) * 16777619u;
    return h;
}

static inline uint32_t idle_hash(Emu *e)
{
    uint32_t h = 2166136261u;
    const uint32_t *p = (const uint32_t *)e->a0ram;
    for (int i = 0; i < 0x8000 / 4; i++) h = (h ^ p[i]) * 16777619u;
    p = (const uint32_t *)e->dstram;
    for (int i = 0; i < 0x1000 / 4; i++) h = (h ^ p[i]) * 16777619u;
    p = (const uint32_t *)e->ivram;
    for (int i = 0; i < 0x3000 / 4; i++) h = (h ^ p[i]) * 16777619u;
    for (int i = 0; i < 16; i++) h = (h ^ e->r[i]) * 16777619u;
    h = (h ^ e->sp) * 16777619u; h = (h ^ e->alr) * 16777619u; h = (h ^ e->ahr) * 16777619u;
    h = (h ^ (uint32_t)(e->f_n | (e->f_z << 1) | (e->f_v << 2) | (e->f_c << 3) | (e->f_ie << 4) | (e->il << 8))) * 16777619u;
    h = (h ^ (uint32_t)(e->lcd_writes + e->io_writes)) * 16777619u;
    return h;
}

static inline void idle_disarm(Emu *e, IdleDet *d, int wait)
{
    d->armed = 0; d->seen = 0; d->wait = (uint8_t)wait; e->io_rd_on = 0;
}

/* pc reached the candidate point */
static inline void idle_visit(Emu *e, IdleDet *d)
{
    if (e->hle_stalled) return;               /* waiting out a native renderer's time: pc stands still but this is not a loop */
    if (e->pending_irq && e->f_ie) { idle_disarm(e, d, 0); return; }
    if (!d->seen) {
        d->visits++;
        d->cand_hash = idle_hash(e); d->cand_regs = idle_regs(e); d->cand_cyc = e->cycles; d->seen = 1; d->other = 0;
        e->io_rd_n = 0; e->io_rd_on = 1;
        return;
    }
    /* The candidate is wherever a tick found the CPU, and that is often inside a small inner loop of the polling loop (the iD L 15th's
     * maze game: eight rounds of an item test in every round of its main loop, 58 % of its instructions). There the same place comes
     * up again within the round with other registers, and comparing that visit called the loop "not idle": the game then ran free for
     * the back-off below, 1 to 7 ms at a time, and the board could not keep up (0.6 of real time, 30 November). Only a visit with the
     * first visit's registers can be the same state, so the others are let go by; they cost no hash. IDLE_OTHER_VISITS of them in a
     * row and the place is busy code, not an inner loop of an idle one: the miss it always was, without waiting for the ticks to
     * run out (the 4U's menus lost a little idling to that wait). */
    if (idle_regs(e) != d->cand_regs) {
        if (++d->other >= IDLE_OTHER_VISITS) {
            if (d->misses < 4) d->misses++;
            idle_disarm(e, d, 8 << d->misses);
        }
        return;
    }
    uint32_t h = idle_hash(e);
    d->visits++;
    int quiet = e->f_ie && (e->io_rd_n == 0 || (e->io_rd_n == 1 && e->io_rd[0] == IDLE_KEYPORT));
    if (h == d->cand_hash && quiet) {
        d->hits++;
        d->mode = 1; d->key = mem_read32(e, IDLE_KEYPORT); d->misses = 0;
        idle_disarm(e, d, 0);
    } else {                                  /* not idle: back off before sampling again, longer each time. A long busy loop (the iD L
                                               * 15th's 64 KB flash rewrites) otherwise had the hashes take most of the time: a freeze of seconds */
        if (d->misses < 4) d->misses++;      /* up to 128 ticks: wait is a byte */
        idle_disarm(e, d, 8 << d->misses);
    }
}

/* every periph tick; returns nothing. Handles arming and leaving idle mode. */
static inline void idle_tick(Emu *e, IdleDet *d)
{
    if (d->mode) {
        d->ticks_idle++;
        if ((e->pending_irq && e->f_ie) || mem_read32(e, IDLE_KEYPORT) != d->key) {
            d->mode = 0; d->wait = 0;
        }
        return;
    }
    if (d->armed) {                           /* candidate not revisited quickly enough: give up */
        if (++d->ticks_armed > 3) {
            if (d->seen && d->other) {        /* it kept coming up, never in the first visit's state: a miss, with its back-off (before the
                                               * registers were looked at first, its second visit was that miss) */
                if (d->misses < 4) d->misses++;
                idle_disarm(e, d, 8 << d->misses);
            } else {
                idle_disarm(e, d, 8);
            }
        }
        return;
    }
    if (d->wait) { d->wait--; return; }
    if (e->halted) return;
    d->cand_pc = e->pc; d->armed = 1; d->seen = 0; d->ticks_armed = 0;
}

#endif
