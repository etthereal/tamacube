/* u'nSP 2.0 (GeneralPlus / Sunplus) CPU core, platform independent: used by the PC test harness and (later) the ESP32 firmware.
 * Instruction semantics follow MAME's unsp core (src/devices/cpu/unsp, GPL-2.0+, Segher Boessenkool / Ryan Holtz / David Haywood), rewritten as a small
 * interpreter with the memory system left to the host (callbacks + the word-addressed 22-bit space the CPU sees). */
#ifndef UNSP_CORE_H
#define UNSP_CORE_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
enum { U_SP = 0, U_R1, U_R2, U_R3, U_R4, U_BP, U_SR, U_PC };
#define U_N 0x0200u
#define U_Z 0x0100u
#define U_S 0x0080u
#define U_C 0x0040u

typedef struct UnspCore UnspCore;
struct UnspCore {
    uint32_t r[16];                   /* sp r1 r2 r3 r4 bp sr pc, then r8..r15 (ISA 2.0) ; SR = DS(6) N Z S C CS(6) */
    uint32_t sb, aq, fra, bnk, ine, pri, fir_move, enable_irq, enable_fiq, irq, fiq, sirq;
    uint32_t secbank[4];
    uint32_t divq_bit, divq_dividend, divq_divisor, divq_a;
    uint64_t instr;                   /* instructions executed */
    uint64_t cycles;                  /* approximate CPU cycles (MAME's per-instruction counts) */
    int      stop;                    /* set by hooks to end unsp_run early */
    uint64_t limit;                   /* cycle count at which translated code hands control back (see unsp_run_lim) */
    uint32_t vectorbase;              /* 0xfff0: BRK +5, FIQ +6, RESET +7, IRQ0..7 +8..+15 */
    /* memory: the host provides the 16-bit word space (addresses are word addresses, 22 bits used) */
    uint16_t (*rd)(UnspCore *c, uint32_t a);
    void     (*wr)(UnspCore *c, uint32_t a, uint16_t v);
    void     *user;
    void     (*on_unknown)(UnspCore *c, uint16_t op, uint32_t pc);   /* illegal / unimplemented opcode (default: counted and ignored) */
    uint32_t unknown_n;
    /* hooks: called before each instruction fetch when hookmask[pc & 0xff] is set (host debugging, HLE, idle gates) */
    uint8_t  hookmask[256];           /* hook filter: low address byte ... */
    uint8_t  hookhi[256];             /* ... and ((a >> 8) ^ (a >> 16)) & 0xff: both must be set (hook_add) */
    int      (*hook)(UnspCore *c, uint32_t lpc);                    /* return 1 = the host handled it (skip executing the instruction) */
};

void unsp_reset(UnspCore *c);                                       /* registers cleared, PC = word at vectorbase+7 */
uint64_t unsp_run(UnspCore *c, uint32_t count);                      /* run up to count instructions; returns the number executed */
uint64_t unsp_run_lim(UnspCore *c, uint32_t count, uint64_t cycle_limit);   /* the same, also stopping once c->cycles reaches cycle_limit */
int unsp_fast_init(UnspCore *c, int enable);                         /* predecoded fast interpreter loop (needs -DUNSP_FAST) */
int unsp_tr_init(UnspCore *c, int enable);                           /* switch the ahead-of-time translated code on (returns the number of entry points, 0 = not available) */
extern uint64_t unsp_tr_calls, unsp_tr_verified, unsp_tr_bad, unsp_tr_skipped;
extern uint32_t unsp_prof_tr, unsp_prof_int, unsp_prof_nint;
void unsp_irq_line(UnspCore *c, int line, int state);
int unsp_irq_takeable(UnspCore *c);                                 /* would the CPU take a pending interrupt right now */
void unsp_host_retf(UnspCore *c);                                   /* pop SR, PC like RETF (the host replaced a function)  */               /* line 0 = FIQ, 1..8 = IRQ0..7 (level, polled before each instruction) */
static inline uint32_t unsp_lpc(const UnspCore *c) { return ((c->r[U_SR] & 0x3f) << 16) | (c->r[U_PC] & 0xffff); }
#ifdef __cplusplus
}
#endif
#endif
