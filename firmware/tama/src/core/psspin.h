/* Fast-forward for the P's (English) link wait loops.
 *
 * While P's waits for the other handheld it sits in two small polling loops (about 25 instructions a round) that call two tiny helpers:
 *
 *   loop A, 0250ad70                      loop B, 0250ac8e
 *     scall 0251861c   r4 = 1 if (key port 0x300380 & 7) == 3, else 0        (both)
 *     leave when halfword [[0x140c]+0x140] is 0x40 or 0x30                   leave when halfword [[0x140c]+0x11c] is 3 or 4
 *     scall 02509e10   r4 = (byte [0x1453] >> 2) & 1, leave when it is set     (both)
 *
 * With none of those true only an interrupt (the infrared UART, a timer) or a key press can change anything, and the interrupt handlers run
 * as soon as the loop is left for one step. So at a peripheral tick the emulator runs on to the top of the loop and, if the loop would go
 * round again, skips the rest of the tick without executing it: the same time passes, the same interrupts arrive at the same tick.
 * A UART byte every 87 us (a tick is 1024 cycles) used to cost about 70 rounds of these loops for each byte, which is most of the board's
 * work in a P's link. Shared by the firmware (app/spinwait.cpp) and the web partner (web/wasm/partner.c).
 */
#ifndef PSSPIN_H
#define PSSPIN_H

#include "emu.h"

#define PSSPIN_VECTOR_EN 0x024fdfe6u    /* the reset vector of the English P's: how it is told apart from the other games */
#define PSSPIN_HELPER_A  0x0251861cu    /* key helper: [A, A_END) */
#define PSSPIN_HELPER_A_END 0x0251863eu
#define PSSPIN_HELPER_B  0x02509e10u    /* flag helper: [B, B_END) */
#define PSSPIN_HELPER_B_END 0x02509e1cu

struct PsSpinLoop {
    uint32_t head, end;            /* the loop's first instruction, and the address after its last (a delay slot included) */
    uint32_t phase_offset;         /* the state halfword [[0x140c] + offset] ... */
    uint16_t leave_a, leave_b;     /* ... that makes the loop leave */
    uint8_t  head_code[12];        /* the code at head and at end - 10, checked before the skip is switched on */
    uint8_t  tail_code[10];
};

static const struct PsSpinLoop psspin_loops[2] = {
    {0x0250ad70u, 0x0250adbau, 0x140u, 0x40, 0x30,
     {0x6c, 0xc0, 0x55, 0x1c, 0x04, 0x68, 0x0d, 0x18, 0x14, 0x30, 0x05, 0xc0},
     {0xf8, 0xdf, 0x2f, 0x1c, 0x44, 0xa5, 0x04, 0x68, 0xdc, 0x18}},       /* ... scall 02509e10 ; ld.ub r4,r4 ; cmp r4,0 ; jreq head */
    {0x0250ac8eu, 0x0250acd4u, 0x11cu, 0x03, 0x04,
     {0x6c, 0xc0, 0xc6, 0x1c, 0x04, 0x68, 0x0d, 0x18, 0x14, 0x30, 0x05, 0xc0},
     {0xa3, 0x1c, 0x44, 0xa5, 0x04, 0x68, 0xdf, 0x19, 0x44, 0x6c}},       /* ... scall 02509e10 ; ld.ub r4,r4 ; cmp r4,0 ; jreq.d head ; (delay slot) ld.w r4,4 */
};

static uint32_t psspin_skipped;          /* ticks skipped, for the reports */
static int psspin_enabled;
static uint32_t psspin_why[8];           /* why a tick was not skipped: 0 not enabled/halted/irq, 1 not in a loop, 2 left the loops while stepping, 3 no head found, 4 key, 5 phase, 6 flag */

static inline int psspin_in_loop(uint32_t pc)
{
    for (int i = 0; i < 2; i++)
        if (pc >= psspin_loops[i].head && pc < psspin_loops[i].end) return 1;
    return (pc >= PSSPIN_HELPER_A && pc < PSSPIN_HELPER_A_END) || (pc >= PSSPIN_HELPER_B && pc < PSSPIN_HELPER_B_END);
}

/* Call once after the game is loaded: switches the skip on only for the English P's and only when the loops' code is really there. */
static inline int psspin_init(Emu *e)
{
    psspin_enabled = 0;
    psspin_skipped = 0;
    if (mem_read32(e, e->ttbr) != PSSPIN_VECTOR_EN) return 0;
    for (int i = 0; i < 2; i++) {
        const struct PsSpinLoop *l = &psspin_loops[i];
        for (int k = 0; k < 12; k++) if (mem_read8(e, l->head + (uint32_t)k) != l->head_code[k]) return 0;
        for (int k = 0; k < 10; k++) if (mem_read8(e, l->end - 10 + (uint32_t)k) != l->tail_code[k]) return 0;
    }
    psspin_enabled = 1;
    return 1;
}

static inline const struct PsSpinLoop *psspin_at_head(uint32_t pc)
{
    for (int i = 0; i < 2; i++) if (pc == psspin_loops[i].head) return &psspin_loops[i];
    return 0;
}

/* Call before executing an instruction. At the top of a loop that would just go round again the rest of the tick is skipped and 1 is
 * returned: the caller does not execute (the same instruction comes up again after the tick, and the loop is skipped again until an
 * interrupt or a key press arrives). This is what makes the loops cost one round per interrupt instead of one tick's worth. */
static inline int psspin_step(Emu *e, uint32_t tick_cycles)
{
    if (!psspin_enabled) return 0;
    const struct PsSpinLoop *l = psspin_at_head(e->pc);
    if (!l) return 0;
    if (e->hle_stalled || e->halted || (e->pending_irq && e->f_ie)) return 0;
    if ((mem_read8(e, 0x300380u) & 7u) == 3u) return 0;                                  /* the key combination: the loop would leave */
    const uint32_t state = mem_read32(e, 0x140cu);
    const uint16_t phase = mem_read16(e, state + l->phase_offset);
    if (phase == l->leave_a || phase == l->leave_b) return 0;                           /* the loop would leave */
    if ((mem_read8(e, 0x1453u) >> 2) & 1u) return 0;                                    /* the flag it waits for is set */
    if (e->cycles - e->last_tick < tick_cycles) e->cycles = e->last_tick + tick_cycles;  /* nothing can change before the next tick: let it pass */
    psspin_skipped++;
    return 1;
}

/* Call right after a peripheral tick. `tick_cycles` is the tick length (1024 for P's). Returns 1 when it skipped. */
static inline int psspin_tick(Emu *e, uint32_t tick_cycles)
{
    if (!psspin_enabled || e->hle_stalled || e->halted || (e->pending_irq && e->f_ie)) { psspin_why[0]++; return 0; }
    if (!psspin_in_loop(e->pc)) { psspin_why[1]++; return 0; }
    for (int k = 0; k < 80 && !psspin_at_head(e->pc); k++) {   /* on to the top of a loop (the loops are about 25 instructions long) */
        cpu_step(e);
        if (!psspin_in_loop(e->pc) || (e->pending_irq && e->f_ie)) { psspin_why[2]++; return 0; }
    }
    const struct PsSpinLoop *l = psspin_at_head(e->pc);
    if (!l) { psspin_why[3]++; return 0; }
    if ((mem_read8(e, 0x300380u) & 7u) == 3u) { psspin_why[4]++; return 0; }                /* the key combination: the loop would leave */
    const uint32_t state = mem_read32(e, 0x140cu);
    const uint16_t phase = mem_read16(e, state + l->phase_offset);
    if (phase == l->leave_a || phase == l->leave_b) { psspin_why[5]++; return 0; }                           /* the loop would leave */
    if ((mem_read8(e, 0x1453u) >> 2) & 1u) { psspin_why[6]++; return 0; }                                    /* the flag it waits for is set */
    if (e->cycles - e->last_tick < tick_cycles) e->cycles = e->last_tick + tick_cycles;  /* nothing can change before the next tick: let it pass */
    psspin_skipped++;
    return 1;
}

#endif
