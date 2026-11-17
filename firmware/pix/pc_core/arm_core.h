// ARMv7-M (Cortex-M3 class, Thumb-2) interpreter for the Tamagotchi Pix PC core.
#ifndef ARM_CORE_H
#define ARM_CORE_H
#include <stdint.h>

#ifdef _WIN32
#define ARM_API __declspec(dllexport)
#else
#define ARM_API
#endif

// why arm_run() returned
enum {
    ARM_STOP_BUDGET = 0,    // ran the cycles it was asked for
    ARM_STOP_UNDEF = 1,     // instruction the core does not implement (arm_fault_addr() = its address)
    ARM_STOP_BUS = 2,       // access to an address nothing is mapped at (arm_fault_addr() = that address)
    ARM_STOP_BKPT = 3,      // BKPT instruction
    ARM_STOP_WFI = 4,       // asleep with nothing scheduled that could wake it
    ARM_STOP_BREAK = 5,     // host breakpoint (arm_break_add)
    ARM_STOP_HOST = 6,      // a host callback called arm_stop()
    ARM_STOP_STATE = 7,     // branch to an ARM-state address, or an exception the core cannot take
    ARM_STOP_RESETREQ = 8,  // the program asked for a system reset (AIRCR.SYSRESETREQ)
    ARM_STOP_WATCH = 9,     // write into the watched range (arm_watch)
};

typedef uint32_t (*arm_mmio_rd_fn)(uint32_t addr, uint32_t size);
typedef void (*arm_mmio_wr_fn)(uint32_t addr, uint32_t size, uint32_t value);

ARM_API void arm_init(void);
// Maps `size` bytes at `base`. A NULL `mem` allocates zeroed memory. Returns the memory.
// writable: 0 = read only, 1 = RAM, 2 = NOR flash (a write can only clear bits; the host does the erasing).
ARM_API uint8_t *arm_map(uint32_t base, uint32_t size, uint8_t *mem, int writable);
ARM_API void arm_set_mmio(arm_mmio_rd_fn rd, arm_mmio_wr_fn wr);
ARM_API void arm_reset(uint32_t vtor);
ARM_API int arm_run(uint64_t cycles);
ARM_API void arm_stop(void);

ARM_API uint32_t arm_reg(int n);              // 0..15, 16 = xPSR, 17 = MSP, 18 = PSP, 19 = PRIMASK, 20 = BASEPRI, 21 = CONTROL
ARM_API void arm_set_reg(int n, uint32_t v);
ARM_API uint64_t arm_cycles(void);
ARM_API uint32_t arm_fault_addr(void);
ARM_API uint32_t arm_fault_pc(void);
ARM_API int arm_read(uint32_t addr, uint8_t *out, uint32_t n);   // 0 = all of it was mapped
ARM_API int arm_write(uint32_t addr, const uint8_t *in, uint32_t n);
ARM_API void arm_irq(int n, int level);       // external interrupt n (exception 16 + n): pend it
ARM_API void arm_line(int n, int level);      // external interrupt n as a level: pending for as long as the level is up
ARM_API int arm_break_add(uint32_t addr);
ARM_API void arm_break_clear(void);
ARM_API void arm_watch(uint32_t lo, uint32_t hi);
ARM_API int arm_trace(uint32_t *out, int n);  // the last n instruction addresses, oldest first
ARM_API uint32_t arm_systick_rvr(void);
// The address of the program's idle loop: when the CPU gets there, time jumps to the next SysTick instead of spinning.
ARM_API void arm_idle_at(uint32_t addr);
// since 13 Nov: the idle loop is not skipped while the word at addr is not 0 (FreeRTOS's deleted tasks waiting to be
// freed: the loop's first instruction frees them). 0 = always skipped (as before). arm_init sets 0.
ARM_API void arm_idle_unless(uint32_t addr);
// Guarded idle points (at most 4; arm_init clears them): a loop head where the CPU skips to the next tick when it comes back
// with the same registers and nothing (run boundary, exception, tick, hardware access) happened since its last visit.
ARM_API int arm_idle_add(uint32_t addr);
ARM_API void arm_idle_clear(void);              // also clears the native routines
// Native routines (arm_core.c, "native routines"): exact C transcriptions of routines of the Pix Party firmware, used at their
// entry when their cycles fit before the next event. arm_native_stats(i, out[7]): entry, calls, cycles, declined, and in an
// ARM_NATIVE_VERIFY build checked, mismatched, interrupted.
ARM_API int arm_natives_pix_party(void);
ARM_API void arm_native_stats(int i, uint64_t *out);
ARM_API uint64_t arm_idle_cycles(void);       // cycles skipped that way
ARM_API uint64_t arm_flash_writes(void);      // number of writes into flash regions so far
// Counts of the ways out of the run loop's fast path, since the program started (arm_count(ARM_COUNT_...)).
enum {
    ARM_COUNT_SLOW, ARM_COUNT_SLOW_BUDGET, ARM_COUNT_ATTN_IRQ, ARM_COUNT_ATTN_STOP, ARM_COUNT_ATTN_HW, ARM_COUNT_ATTN_PAGE,
    ARM_COUNT_ATTN_START, ARM_COUNT_IPAGE, ARM_COUNT_IPAGE_HIT, ARM_COUNT_IPAGE_MISS, ARM_COUNT_PAGE_OF, ARM_COUNT_EVICT,
    ARM_COUNT_HW_READ, ARM_COUNT_HW_WRITE, ARM_COUNT_EXC_IN, ARM_COUNT_EXC_OUT, ARM_COUNT_SYSTICK, ARM_COUNT_IDLE,
    ARM_COUNT_GUARD_VISIT, ARM_COUNT_GUARD_SKIP, ARM_COUNT_GUARD_EPOCH, ARM_COUNT_GUARD_REGS,
    // since 11 Nov: the run loop's filter of special pcs: hits, and hits that were no special pc; instructions done on the
    // fast path, and the general way from inside it
    ARM_COUNT_FILTER_HIT, ARM_COUNT_FILTER_FALSE, ARM_COUNT_FAST, ARM_COUNT_GENERAL, ARM_COUNT_N
};
ARM_API uint64_t arm_count(int which);
ARM_API uint32_t arm_state_size(void);         // the core's state as one block, for saving a machine (between arm_run calls)
ARM_API void arm_state_get(void *out);
ARM_API void arm_state_set(const void *in);
ARM_API uint32_t arm_scs(uint32_t addr);        // a system control register (NVIC, SysTick, SCB), read without side effects on the program

#endif
