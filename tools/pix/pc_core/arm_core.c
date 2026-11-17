// ARMv7-M (Cortex-M3 class, Thumb-2) interpreter for the Tamagotchi Pix PC core.
// One instruction costs one cycle. Faults are not delivered to the program: the run stops and the host looks.
#include "arm_core.h"
#include <stdlib.h>
#include <string.h>

// A native that runs rarely (around a photo, not every frame). A host short of fast code memory may define this as a
// placement (the board, core_board.h: flash instead of internal RAM); it changes nothing a native does.
#ifndef ARM_COLD
#define ARM_COLD
#endif

#define NEXC 112                // exceptions 0..111: 16 system + 96 external interrupts
#define TRACE_N 4096
#define NEVER UINT64_MAX
#define IDLE_N 4
#define IDLE_WORDS 18

#ifndef ARM_PAGED_MEM
typedef struct { uint32_t base, size; uint8_t *p; int writable, owned; } Region;
static Region regions[24];
static int nregions;
static Region *hot;             // the region the last access hit
#endif

static struct {
    uint32_t r[16];             // r[15] = address of the next instruction
    uint32_t n, z, c, v, q;                     // n: N is its bit 31; z: Z is its being 0 (a result kept as it is); c, v, q: 0 / 1
    uint32_t itstate, ipsr;
    uint32_t primask, faultmask, basepri, control;
    uint32_t msp_bank, psp_bank;    // the stack pointer that is not in r[13] at the moment
    uint64_t cycles;
    int stop, sleeping, irq_check, nactive;
    uint32_t fault_addr, fault_pc;
    uint8_t pending[NEXC], active[NEXC], enabled[NEXC], prio[NEXC];   // at offset 144: word aligned (BYTES4 reads them)
    uint8_t line[NEXC];         // level of an interrupt line a device holds up (arm_line)
    int nlines;
    uint32_t vtor, ccr, aircr, scr, shcsr;
    uint32_t st_csr, st_rvr, st_frozen;
    uint64_t st_zero_at;
    // guarded idle points (arm_idle_add): what the CPU looked like at its last visit to each, and the count of events
    // (runs started, exceptions, ticks, accesses outside memory) at that visit
    uint32_t epoch;
    uint32_t idle_seen[IDLE_N];
    uint32_t idle_snap[IDLE_N][IDLE_WORDS];
} cpu;

static uint32_t cur;            // address of the instruction being executed (cur4: what reading PC gives)
#define cur4 (cur + 4)
// The run loop counts down to its next event (the run's end, the next SysTick) instead of comparing 64-bit counts each
// instruction; anything that needs the loop's attention (an interrupt to check, a stop, sleep, a SysTick change, a
// moved instruction page) sets attn. While a run is on, the cycle count is ev_at - left (cpu.cycles is brought up to
// date at every access outside memory and when the run ends).
static uint32_t left;
static uint64_t ev_at;
static int attn, in_run;
enum { ATTN_IRQ = 1, ATTN_STOP = 2, ATTN_HW = 4, ATTN_PAGE = 8, ATTN_START = 16 };
// Counts of the ways out of the fast path (arm_count): cheap increments in slow paths only.
static uint64_t counts[ARM_COUNT_N];
#define COUNT(i) (counts[i]++)
static arm_mmio_rd_fn mmio_rd;
static arm_mmio_wr_fn mmio_wr;
// ARM_NO_DEBUG leaves out the instruction trace (16 KB and a store per instruction) and the breakpoint check: arm_trace()
// then gives nothing and arm_break_add() is refused. The PC build (pix_win.dll) keeps them; pix_cpu.c leaves them out.
#ifndef ARM_NO_DEBUG
static uint32_t trace[TRACE_N];
static uint32_t trace_i;
#endif
static uint32_t breaks[16];
static int nbreaks, break_skip;
static uint32_t watch_lo = 1, watch_hi = 0;
static uint64_t flash_writes;               // writes into flash regions, so the host can tell that there is something to save
static uint32_t idle_pc = 0xffffffff;      // reaching this address means: nothing to do until the next interrupt
// ... unless the word at idle_unless (0 = none) is not 0: FreeRTOS's count of deleted tasks waiting for the idle task to
// free them (uxDeletedTasksWaitingCleanUp). The firmware's idle loop is `bl prvCheckTasksWaitingTermination` at idle_pc
// itself, so skipping it unconditionally never freed a task that deleted itself (README "Download codes", "The host's
// hook": the code reader's task, 10,480 bytes of the FreeRTOS heap per visit). Set by the machine; not in the state.
static uint32_t idle_unless;
static int idle_busy(void);
static uint64_t idle_cycles;
// Guarded idle points: loops that only wait for the tick count (or another thing only an interrupt changes). The CPU skips
// to the next tick at such a point when it is there again with exactly the same registers and nothing has happened in
// between: no run boundary, exception, tick or access outside memory. The iteration it saw then would only repeat itself.
static uint32_t idle_tab[IDLE_N];
static int nidle;
static int nnat;                                  // native routines set (see "native routines")
// The pcs where the run loop must look before it interprets: the idle loop, the guarded idle points and the natives. A
// 1024-bit filter by (pc >> 1) & 1023 (a miss is the common case and costs one bit test); on a hit, a 64-entry table by
// (pc >> 1) & 63, open addressing, says what it is (or that the filter hit by chance).
static uint32_t filt[32];
#define FILT(pc) (filt[((pc) >> 6) & 31] >> (((pc) >> 1) & 31) & 1)
#define SPEC_N 128
enum { SPEC_NONE, SPEC_IDLE, SPEC_GUARD, SPEC_NATIVE };
static struct { uint32_t pc; uint8_t kind, idx; } spec[SPEC_N];
static void spec_rebuild(void);

#define REG(i) ((i) == 15 ? cur4 : cpu.r[i])
#define NZ(x) do { uint32_t _x = (x); cpu.n = _x; cpu.z = _x; } while (0)
#define FN() (cpu.n >> 31)                      // the N and Z flags as 0 / 1
#define FZ() (cpu.z == 0)

static void stop(int why, uint32_t addr) {
    if (!cpu.stop) { cpu.stop = why; cpu.fault_addr = addr; cpu.fault_pc = cur; }
    attn |= ATTN_STOP;
}

// ---------------------------------------------------------------- memory

#ifdef ARM_PAGED_MEM
// Memory in 4 KB pages that the machine (arm_mem.h) hands out, behind a direct-mapped cache of page pointers. A cache
// entry's rtag is the page's address when the page can be read through p, its wtag the same when it is plain RAM that
// can be written through p (flash, read-only and watched pages go the slow way). An empty entry holds the address of a
// page that never maps to it, so one subtraction and one comparison test both the page and the access's end.
#include "arm_mem.h"
#define TLB_BITS 8
#define TLB_N (1u << TLB_BITS)
// The areas start at 0x00, 0x08, 0x10, 0x18, 0x20, 0x30 and 0x60 << 24: the top byte spreads their first pages apart.
#define TLB_IX(a) ((((a) >> 12) ^ ((a) >> 24)) & (TLB_N - 1))
typedef struct { uint32_t rtag, wtag; uint8_t *p; } Tlb;
static Tlb tlb[TLB_N];

// Instruction pages have a small cache of their own, so that code and data pages do not push each other out of the one
// above and a branch into a page already seen costs a compare: tag = the page's address (1 = empty), p = its memory.
#define IC_N 64
#define IC_IX(a) ((((a) >> 12) ^ ((a) >> 24)) & (IC_N - 1))
typedef struct { uint32_t tag; uint8_t *p; } Ic;
static Ic icache[IC_N];

static void fetch_forget(void);
// The last page found not to exist (outside the write watch) when a store of 0 went there: another store of 0 into it
// changes nothing, so it needs no lookup (the firmware's start-up clears its RAM a byte at a time). 1 = none.
static uint32_t zero_pg = 1;
void arm_tlb_flush(void) {
    for (uint32_t i = 0; i < TLB_N; i++) tlb[i].rtag = tlb[i].wtag = ((i + 1) & (TLB_N - 1)) << 12, tlb[i].p = 0;
    for (uint32_t i = 0; i < IC_N; i++) icache[i].tag = 1, icache[i].p = 0;
    fetch_forget();
    zero_pg = 1;
}

static inline uint8_t *ptr(uint32_t a, uint32_t size) {
    Tlb *e = &tlb[TLB_IX(a)];
    uint32_t d = a - e->rtag;
    return d <= 4096 - size ? e->p + d : 0;
}
static inline uint8_t *wptr_fast(uint32_t a, uint32_t size) {
    Tlb *e = &tlb[TLB_IX(a)];
    uint32_t d = a - e->wtag;
    return d <= 4096 - size ? e->p + d : 0;
}

// A page that does not exist yet is read through a page of zeros; writing to it goes the slow way, which creates it.
// Both pages here are constants (in flash on the board, not in RAM); nothing writes through them.
static const uint8_t zero_page[4096];

// Instructions come from one page for long stretches: the page of the last fetch is kept apart from the cache. When it
// is empty it points at a page of BKPT at 0xFFFFF000, so a jump there stops the run as BKPT (not as a bus error).
#define BK8 0x00, 0xbe, 0x00, 0xbe, 0x00, 0xbe, 0x00, 0xbe
#define BK64 BK8, BK8, BK8, BK8, BK8, BK8, BK8, BK8
#define BK512 BK64, BK64, BK64, BK64, BK64, BK64, BK64, BK64
static const uint8_t bkpt_page[4096] = {BK512, BK512, BK512, BK512, BK512, BK512, BK512, BK512};
static uint32_t itag = 0xFFFFF000u;
static uint8_t *ip = (uint8_t *)bkpt_page;
static void fetch_forget(void) { itag = 0xFFFFF000u; ip = (uint8_t *)bkpt_page; attn |= ATTN_PAGE; }

// The page that holds a, entered into the cache when it exists. kind as in arm_mem.h.
static uint8_t *page_of(uint32_t a, int *kind, int *area) {
    uint8_t *p = armmem_lookup(a & ~0xfffu, kind, area);
    COUNT(ARM_COUNT_PAGE_OF);
    if (p || *kind == ARMMEM_ZERO) {
        uint32_t pg = a & ~0xfffu;
        Tlb *e = &tlb[TLB_IX(a)];
        if (e->p && e->rtag != pg) COUNT(ARM_COUNT_EVICT);      // another page was here

        e->p = p ? p : (uint8_t *)zero_page; e->rtag = pg;
        e->wtag = (*kind == ARMMEM_RAM && !(pg + 4096 > watch_lo && pg < watch_hi)) ? pg : (((TLB_IX(a) + 1) & (TLB_N - 1)) << 12);
    }
    return p;
}

static void tlb_drop(uint32_t a) {
    zero_pg = 1;
    uint32_t i = TLB_IX(a);
    tlb[i].rtag = tlb[i].wtag = ((i + 1) & (TLB_N - 1)) << 12; tlb[i].p = 0;
    Ic *c = &icache[IC_IX(a)];
    if (c->tag == (a & ~0xfffu)) c->tag = 1, c->p = 0;
    if (itag == (a & ~0xfffu)) fetch_forget();
}
void arm_tlb_drop(uint32_t page) {
    Tlb *e = &tlb[TLB_IX(page)];
    if (e->rtag == (page & ~0xfffu)) tlb_drop(page);   // only the data entry: a noted page stays readable everywhere
}
#else
static Region *find(uint32_t a) {
    for (int i = 0; i < nregions; i++) if (a - regions[i].base < regions[i].size) return &regions[i];
    return 0;
}

static inline uint8_t *ptr(uint32_t a, uint32_t size) {
    Region *g = hot;
    if (!g || a - g->base > g->size - size || a < g->base) {
        g = find(a);
        if (!g || a - g->base > g->size - size) return 0;
        hot = g;
    }
    return g->p + (a - g->base);
}
#endif

static uint32_t scs_read(uint32_t a);
static inline uint32_t rd32(uint32_t a);
static inline void wr32(uint32_t a, uint32_t v);
static void scs_write(uint32_t a, uint32_t size, uint32_t v);

static uint32_t slow_read(uint32_t a, uint32_t size) {
    cpu.epoch++;
    COUNT(ARM_COUNT_HW_READ);
    if (in_run) cpu.cycles = ev_at - left;
    if ((a >> 12) == 0xE000E) {
        uint32_t w = scs_read(a & ~3u) >> (8 * (a & 3));
        return size == 4 ? w : w & ((1u << (8 * size)) - 1);
    }
    if ((a >> 25) == 0x21) {                    // bit-band alias of the peripheral region: one word per bit
        uint32_t off = a - 0x42000000;
        return (rd32(0x40000000 + ((off >> 5) & ~3u)) >> ((off >> 2) & 31)) & 1;
    }
    if (a >= 0x40000000 && a < 0x60000000 && mmio_rd) return mmio_rd(a, size);
    stop(ARM_STOP_BUS, a);
    return 0;
}

static void slow_write(uint32_t a, uint32_t size, uint32_t v) {
    cpu.epoch++;
    COUNT(ARM_COUNT_HW_WRITE);
    if (in_run) cpu.cycles = ev_at - left;
    attn |= ATTN_HW;                            // SysTick or interrupt settings may have changed
    if ((a >> 12) == 0xE000E) { scs_write(a, size, v); return; }
    if ((a >> 25) == 0x21) {
        uint32_t off = a - 0x42000000, w = 0x40000000 + ((off >> 5) & ~3u), bit = 1u << ((off >> 2) & 31), x = rd32(w);
        wr32(w, (v & 1) ? x | bit : x & ~bit);
        return;
    }
    if (a >= 0x40000000 && a < 0x60000000 && mmio_wr) { mmio_wr(a, size, v); return; }
    stop(ARM_STOP_BUS, a);
}

#ifdef ARM_PAGED_MEM
// A NOR flash page: a write can only clear bits (the machine erases).
static void flash_program(uint8_t *p, uint32_t v, uint32_t n) { for (uint32_t i = 0; i < n; i++) p[i] &= (uint8_t)(v >> (8 * i)); flash_writes++; }

// An access that does not fit in one page belongs to one piece of memory when both its pages are of the same area.
static int same_area(uint32_t a, uint32_t size) {
    int k1, k2, a1, a2;
    armmem_lookup(a & ~0xfffu, &k1, &a1);
    armmem_lookup((a + size - 1) & ~0xfffu, &k2, &a2);
    return k1 != ARMMEM_NONE && k2 != ARMMEM_NONE && a1 == a2;
}

static uint32_t rd_slow(uint32_t a, uint32_t size) {
    int kind, area;
    if ((a & 0xfff) <= 4096 - size) {
        uint8_t *p = page_of(a, &kind, &area);
        if (p) { uint32_t v = 0; memcpy(&v, p + (a & 0xfff), size); return v; }
        if (kind == ARMMEM_ZERO) return 0;
        return slow_read(a, size);
    }
    if (!same_area(a, size)) return slow_read(a, size);
    uint32_t v = 0;
    for (uint32_t i = 0; i < size; i++) {
        uint8_t *p = page_of(a + i, &kind, &area);
        if (p) v |= (uint32_t)p[(a + i) & 0xfff] << (8 * i);
    }
    return v;
}

// A store into memory of the given kind (p = its page, 0 for a page that does not exist yet).
static void mem_store(uint32_t a, uint32_t size, uint32_t v, int kind, uint8_t *p) {
    if (kind == ARMMEM_RO) { stop(ARM_STOP_BUS, a); return; }
    if (a + size > watch_lo && a < watch_hi) stop(ARM_STOP_WATCH, a);
    if (kind == ARMMEM_ZERO) {
        if (!(size == 4 ? v : v & ((1u << (8 * size)) - 1))) {         // zero into a page that does not exist: it stays zero
            uint32_t pg = a & ~0xfffu;
            if (!(pg + 4096 > watch_lo && pg < watch_hi)) zero_pg = pg;
            return;
        }
        zero_pg = 1;
        int area;
        armmem_alloc(a & ~0xfffu);
        tlb_drop(a);
        p = page_of(a, &kind, &area);
        if (!p) return;
    }
    if (kind == ARMMEM_FLASH) { flash_program(p + (a & 0xfff), v, size); armmem_flash_written(a); return; }
    if (kind == ARMMEM_RAM_NOTE) { armmem_noted(a & ~0xfffu); tlb_drop(a); }
    memcpy(p + (a & 0xfff), &v, size);
}

static void wr_slow(uint32_t a, uint32_t size, uint32_t v) {
    int kind, area;
    uint32_t m = size == 4 ? v : v & ((1u << (8 * size)) - 1);
    if ((a & 0xfff) <= 4096 - size) {
        if (!m && (a & ~0xfffu) == zero_pg) return;
        uint8_t *p = page_of(a, &kind, &area);
        if (kind == ARMMEM_NONE) { if (!cpu.stop) slow_write(a, size, m); return; }
        mem_store(a, size, v, kind, p);
        return;
    }
    if (!same_area(a, size)) { if (!cpu.stop) slow_write(a, size, m); return; }
    for (uint32_t i = 0; i < size; i++) {
        uint8_t *p = page_of(a + i, &kind, &area);
        mem_store(a + i, 1, v >> (8 * i), kind, p);
    }
}

#ifdef ARM_PROFILE
// Measurement only (a separate build): data accesses by the top byte of their address, instructions by address.
static uint64_t prof_data[256][2];                  // [address >> 24][write]
static uint32_t prof_pc_boot[0x10000 / 2], prof_pc_main[0x100000 / 2];
static uint64_t prof_pc_other;
#define PROF_D(a, w) (prof_data[(a) >> 24][w]++)
static inline void prof_pc(uint32_t pc) {
    if (pc < 0x10000) prof_pc_boot[pc >> 1]++;
    else if (pc - 0x10000000u < 0x100000u) prof_pc_main[(pc - 0x10000000u) >> 1]++;
    else prof_pc_other++;
}
ARM_API void *arm_prof(int which) {
    switch (which) { case 0: return prof_data; case 1: return prof_pc_boot; case 2: return prof_pc_main; case 3: return &prof_pc_other; }
    return 0;
}
ARM_API void arm_prof_reset(void) {
    memset(prof_data, 0, sizeof prof_data); memset(prof_pc_boot, 0, sizeof prof_pc_boot);
    memset(prof_pc_main, 0, sizeof prof_pc_main); prof_pc_other = 0;
}
#else
#define PROF_D(a, w) ((void)0)
#endif

// An aligned access is one load or store on the host (a host that needs aligned accesses gets them); an unaligned one goes
// byte by byte through memcpy. The pages are 4 KB aligned, so an address aligned in the toy is aligned in the page.
#if defined(__GNUC__)
typedef uint32_t __attribute__((may_alias)) u32a;
typedef uint16_t __attribute__((may_alias)) u16a;
#define LD32(p) (*(const u32a *)(const void *)(p))
#define LD16(p) (*(const u16a *)(const void *)(p))
#define ST32(p, v) (*(u32a *)(void *)(p) = (v))
#define ST16(p, v) (*(u16a *)(void *)(p) = (uint16_t)(v))
#else
static inline uint32_t LD32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint32_t LD16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
#define ST32(p, v) do { uint32_t _v = (v); memcpy((p), &_v, 4); } while (0)
#define ST16(p, v) do { uint16_t _v = (uint16_t)(v); memcpy((p), &_v, 2); } while (0)
#endif
static inline uint32_t rd32(uint32_t a) {
    PROF_D(a, 0); uint8_t *p = ptr(a, 4);
    if (p) { if (!(a & 3)) return LD32(p); uint32_t v; memcpy(&v, p, 4); return v; }
    return rd_slow(a, 4);
}
static inline uint32_t rd16(uint32_t a) {
    PROF_D(a, 0); uint8_t *p = ptr(a, 2);
    if (p) { if (!(a & 1)) return LD16(p); uint16_t v; memcpy(&v, p, 2); return v; }
    return rd_slow(a, 2);
}
static inline uint32_t rd8(uint32_t a) { PROF_D(a, 0); uint8_t *p = ptr(a, 1); if (p) return *p; return rd_slow(a, 1); }
static inline void wr32(uint32_t a, uint32_t v) {
    PROF_D(a, 1); uint8_t *p = wptr_fast(a, 4);
    if (p) { if (!(a & 3)) ST32(p, v); else memcpy(p, &v, 4); }
    else wr_slow(a, 4, v);
}
static inline void wr16(uint32_t a, uint32_t v) {
    PROF_D(a, 1); uint8_t *p = wptr_fast(a, 2);
    if (p) { if (!(a & 1)) ST16(p, v); else { uint16_t h = (uint16_t)v; memcpy(p, &h, 2); } }
    else wr_slow(a, 2, v);
}
static inline void wr8(uint32_t a, uint32_t v) { PROF_D(a, 1); uint8_t *p = wptr_fast(a, 1); if (p) *p = (uint8_t)v; else wr_slow(a, 1, v); }

// An instruction that ends in the next page.
static int fetch_slow(uint32_t pc, uint32_t *op, uint32_t *op2) {
    int kind, area;
    uint8_t *p = page_of(pc, &kind, &area);
    if (!p && kind == ARMMEM_ZERO) { *op = *op2 = 0; return 1; }     // a page never written: all zeros
    if (!p || (pc & 0xfff) > 4094) return 0;
    *op = p[pc & 0xfff] | p[(pc & 0xfff) + 1] << 8;
    if ((*op >> 11) < 0x1d) { *op2 = 0; return 1; }
    p = page_of(pc + 2, &kind, &area);
    if (!p) return 0;
    *op2 = p[(pc + 2) & 0xfff] | p[((pc + 2) & 0xfff) + 1] << 8;
    return 1;
}
#else
static inline uint32_t rd32(uint32_t a) { uint8_t *p = ptr(a, 4); if (p) { uint32_t v; memcpy(&v, p, 4); return v; } return slow_read(a, 4); }
static inline uint32_t rd16(uint32_t a) { uint8_t *p = ptr(a, 2); if (p) { uint16_t v; memcpy(&v, p, 2); return v; } return slow_read(a, 2); }
static inline uint32_t rd8(uint32_t a) { uint8_t *p = ptr(a, 1); if (p) return *p; return slow_read(a, 1); }

static inline uint8_t *wptr(uint32_t a, uint32_t size) {
    uint8_t *p = ptr(a, size);
    if (p && !hot->writable) { stop(ARM_STOP_BUS, a); return 0; }
    if (p && a + size > watch_lo && a < watch_hi) stop(ARM_STOP_WATCH, a);
    return p;
}
// A region mapped with writable = 2 is NOR flash: a write can only clear bits (the host erases).
static void flash_program(uint8_t *p, uint32_t v, uint32_t n) { for (uint32_t i = 0; i < n; i++) p[i] &= (uint8_t)(v >> (8 * i)); flash_writes++; }
static inline void wr32(uint32_t a, uint32_t v) { uint8_t *p = wptr(a, 4); if (p) { if (hot->writable == 2) flash_program(p, v, 4); else memcpy(p, &v, 4); } else if (!cpu.stop) slow_write(a, 4, v); }
static inline void wr16(uint32_t a, uint32_t v) { uint8_t *p = wptr(a, 2); if (p) { if (hot->writable == 2) flash_program(p, v, 2); else { uint16_t h = (uint16_t)v; memcpy(p, &h, 2); } } else if (!cpu.stop) slow_write(a, 2, v & 0xffff); }
static inline void wr8(uint32_t a, uint32_t v) { uint8_t *p = wptr(a, 1); if (p) { if (hot->writable == 2) flash_program(p, v, 1); else *p = (uint8_t)v; } else if (!cpu.stop) slow_write(a, 1, v & 0xff); }
#endif

// ---------------------------------------------------------------- status register and stacks

static uint32_t get_xpsr(void) {
    return FN() << 31 | FZ() << 30 | cpu.c << 29 | cpu.v << 28 | cpu.q << 27 | (cpu.itstate & 3) << 25 | 1u << 24 |
           (cpu.itstate >> 2) << 10 | cpu.ipsr;
}
static void set_flags(uint32_t x) {
    cpu.n = x & 0x80000000u; cpu.z = !((x >> 30) & 1); cpu.c = (x >> 29) & 1; cpu.v = (x >> 28) & 1; cpu.q = (x >> 27) & 1;
}
static int psp_active(void) { return cpu.ipsr == 0 && (cpu.control & 2); }
static uint32_t get_msp(void) { return psp_active() ? cpu.msp_bank : cpu.r[13]; }
static uint32_t get_psp(void) { return psp_active() ? cpu.r[13] : cpu.psp_bank; }
static void set_msp(uint32_t v) { if (psp_active()) cpu.msp_bank = v; else cpu.r[13] = v; }
static void set_psp(uint32_t v) { if (psp_active()) cpu.r[13] = v; else cpu.psp_bank = v; }

// ---------------------------------------------------------------- exceptions

// Four bytes of the interrupt tables as one word (they are word aligned in the struct): 0 = none of the four set.
#if defined(__GNUC__)
typedef uint32_t __attribute__((may_alias)) arm_w32;
#define BYTES4(p) (*(const arm_w32 *)(const void *)(p))
#else
static uint32_t BYTES4(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
#endif

static int prio_of(int n) { return n == 1 ? -3 : n == 2 ? -2 : n == 3 ? -1 : cpu.prio[n]; }

static int exec_prio(void) {
    int p = 256;
    if (cpu.nactive)                            // four at a time: most of the 112 are 0
        for (int w = 0; w < NEXC; w += 4) {
            if (!BYTES4(cpu.active + w)) continue;
            for (int n = w ? w : 1; n < w + 4; n++) if (cpu.active[n] && prio_of(n) < p) p = prio_of(n);
        }
    if (cpu.basepri && (int)cpu.basepri < p) p = (int)cpu.basepri;
    if (cpu.primask && p > 0) p = 0;
    if (cpu.faultmask && p > -1) p = -1;
    return p;
}

static void exception_entry(int n, uint32_t ret_addr) {
    cpu.epoch++;
    COUNT(ARM_COUNT_EXC_IN);
    uint32_t sp = cpu.r[13], xpsr = get_xpsr() & ~0x200u, frame;
    if ((cpu.ccr & 0x200) && (sp & 4)) { frame = (sp - 0x20) & ~4u; xpsr |= 0x200; } else frame = sp - 0x20;
    wr32(frame, cpu.r[0]); wr32(frame + 4, cpu.r[1]); wr32(frame + 8, cpu.r[2]); wr32(frame + 12, cpu.r[3]);
    wr32(frame + 16, cpu.r[12]); wr32(frame + 20, cpu.r[14]); wr32(frame + 24, ret_addr); wr32(frame + 28, xpsr);
    uint32_t lr = cpu.ipsr ? 0xFFFFFFF1 : (cpu.control & 2) ? 0xFFFFFFFD : 0xFFFFFFF9;
    cpu.r[13] = frame;
    if (psp_active()) { cpu.psp_bank = cpu.r[13]; cpu.r[13] = cpu.msp_bank; }
    cpu.ipsr = (uint32_t)n; cpu.control &= ~2u;
    cpu.r[14] = lr; cpu.itstate = 0;
    if (!cpu.active[n]) cpu.nactive++;
    cpu.active[n] = 1; cpu.pending[n] = 0;
    cpu.r[15] = rd32(cpu.vtor + 4 * (uint32_t)n) & ~1u;
    cpu.irq_check = 1, attn |= ATTN_IRQ;
}

static void exc_return(uint32_t v) {
    cpu.epoch++;
    COUNT(ARM_COUNT_EXC_OUT);
    uint32_t n = cpu.ipsr, mode = v & 0xf;
    if (!n || (mode != 1 && mode != 9 && mode != 0xd)) { stop(ARM_STOP_STATE, v); return; }
    if (cpu.active[n]) { cpu.active[n] = 0; cpu.nactive--; }
    if (mode == 0xd) { cpu.msp_bank = cpu.r[13]; cpu.r[13] = cpu.psp_bank; cpu.control |= 2; }
    else if (mode == 9) cpu.control &= ~2u;
    uint32_t f = cpu.r[13];
    cpu.r[0] = rd32(f); cpu.r[1] = rd32(f + 4); cpu.r[2] = rd32(f + 8); cpu.r[3] = rd32(f + 12);
    cpu.r[12] = rd32(f + 16); cpu.r[14] = rd32(f + 20);
    uint32_t pc = rd32(f + 24), xpsr = rd32(f + 28);
    cpu.r[13] = f + 0x20 + ((xpsr & 0x200) ? 4 : 0);
    set_flags(xpsr);
    cpu.itstate = ((xpsr >> 25) & 3) | ((xpsr >> 10) & 0x3f) << 2;
    cpu.ipsr = xpsr & 0x1ff;
    cpu.r[15] = pc & ~1u;
    cpu.irq_check = 1, attn |= ATTN_IRQ;
}

static void check_irqs(void) {
    cpu.irq_check = 0;
    int best = 0, bp = 256;
    if (cpu.nlines) for (int n = 16; n < NEXC; n++) if (cpu.line[n]) cpu.pending[n] = 1;
    for (int w = 0; w < NEXC; w += 4) {          // four at a time, in the same order as one by one
        if (!BYTES4(cpu.pending + w)) continue;
        for (int n = w ? w : 2; n < w + 4; n++)
            if (cpu.pending[n] && (n < 16 || cpu.enabled[n]) && prio_of(n) < bp) { bp = prio_of(n); best = n; }
    }
    if (!best) return;
    cpu.sleeping = 0;
    if (bp < exec_prio()) exception_entry(best, cpu.r[15]);
}

static void branch_x(uint32_t target) {         // BX, BLX, and loads into PC
    if ((target & 0xF0000000) == 0xF0000000 && cpu.ipsr) { exc_return(target); return; }
    if (!(target & 1)) { stop(ARM_STOP_STATE, target); return; }
    cpu.r[15] = target & ~1u;
}

// ---------------------------------------------------------------- system control space (SysTick, NVIC, SCB)

static void systick_fire(void) {
    cpu.epoch++;
    COUNT(ARM_COUNT_SYSTICK);
    cpu.st_csr |= 0x10000;
    if (cpu.st_csr & 2) { cpu.pending[15] = 1; cpu.irq_check = 1, attn |= ATTN_IRQ; }
    cpu.st_zero_at = cpu.st_rvr ? cpu.st_zero_at + cpu.st_rvr + 1 : NEVER;
}

static uint32_t bits_of(const uint8_t *a, int first) {
    uint32_t w = 0;
    for (int i = 0; i < 32; i++) if (first + i < NEXC && a[first + i]) w |= 1u << i;
    return w;
}

static uint32_t scs_read(uint32_t a) {
    uint32_t v;
    if (a >= 0xE000E100 && a < 0xE000E400) {
        int first = 16 + 32 * (int)((a & 0x7f) >> 2);
        if (a < 0xE000E200) return bits_of(cpu.enabled, first);
        if (a < 0xE000E300) return bits_of(cpu.pending, first);
        return bits_of(cpu.active, first);
    }
    if (a >= 0xE000E400 && a < 0xE000E400 + NEXC - 16) { memcpy(&v, &cpu.prio[16 + (a - 0xE000E400)], 4); return v; }
    if (a >= 0xE000ED18 && a < 0xE000ED24) { memcpy(&v, &cpu.prio[4 + (a - 0xE000ED18)], 4); return v; }
    switch (a) {
    case 0xE000E004: return 2;
    case 0xE000E010: v = cpu.st_csr; cpu.st_csr &= ~0x10000u; return v;
    case 0xE000E014: return cpu.st_rvr;
    case 0xE000E018: return (cpu.st_csr & 1) ? (uint32_t)(cpu.st_zero_at - cpu.cycles) & 0xffffff : cpu.st_frozen;
    case 0xE000ED00: return 0x412FC231;         // Cortex-M3 r2p1
    case 0xE000ED04: {
        v = cpu.ipsr;
        int best = 0, bp = 256, ext = 0;
        for (int w = 0; w < NEXC; w += 4) {         // four at a time: most are 0
            if (!BYTES4(cpu.pending + w)) continue;
            for (int n = w < 2 ? 2 : w; n < w + 4; n++) {
                if (!cpu.pending[n]) continue;
                if (n >= 16) ext = 1;
                if ((n < 16 || cpu.enabled[n]) && prio_of(n) < bp) { bp = prio_of(n); best = n; }
            }
        }
        v |= (uint32_t)best << 12;
        if (ext) v |= 1u << 22;
        if (cpu.pending[15]) v |= 1u << 26;
        if (cpu.pending[14]) v |= 1u << 28;
        if (cpu.nactive <= 1) v |= 1u << 11;
        return v; }
    case 0xE000ED08: return cpu.vtor;
    case 0xE000ED0C: return 0xFA050000 | (cpu.aircr & 0x700);
    case 0xE000ED10: return cpu.scr;
    case 0xE000ED14: return cpu.ccr;
    case 0xE000ED24: return cpu.shcsr;
    }
    return 0;
}

static void scs_write32(uint32_t a, uint32_t v) {
    if (a >= 0xE000E100 && a < 0xE000E300) {
        int first = 16 + 32 * (int)((a & 0x7f) >> 2);
        uint8_t *arr = a < 0xE000E200 ? cpu.enabled : cpu.pending;
        uint8_t to = !(a & 0x80);               // +0x00 sets, +0x80 clears
        for (int i = 0; i < 32; i++) if ((v >> i & 1) && first + i < NEXC) arr[first + i] = to;
        cpu.irq_check = 1, attn |= ATTN_IRQ;
        return;
    }
    switch (a) {
    case 0xE000E010:
        if ((v & 1) && !(cpu.st_csr & 1)) cpu.st_zero_at = cpu.cycles + (cpu.st_frozen ? cpu.st_frozen : cpu.st_rvr + 1);
        if (!(v & 1) && (cpu.st_csr & 1)) { cpu.st_frozen = (uint32_t)(cpu.st_zero_at - cpu.cycles) & 0xffffff; cpu.st_zero_at = NEVER; }
        cpu.st_csr = (cpu.st_csr & 0x10000) | (v & 7);
        break;
    case 0xE000E014: cpu.st_rvr = v & 0xffffff; break;
    case 0xE000E018:
        cpu.st_frozen = 0; cpu.st_csr &= ~0x10000u;
        if (cpu.st_csr & 1) cpu.st_zero_at = cpu.cycles + cpu.st_rvr + 1;
        break;
    case 0xE000ED04:
        if (v & 1u << 28) cpu.pending[14] = 1;
        if (v & 1u << 27) cpu.pending[14] = 0;
        if (v & 1u << 26) cpu.pending[15] = 1;
        if (v & 1u << 25) cpu.pending[15] = 0;
        if (v & 1u << 31) cpu.pending[2] = 1;
        cpu.irq_check = 1, attn |= ATTN_IRQ;
        break;
    case 0xE000ED08: cpu.vtor = v & ~0x7fu; break;
    case 0xE000ED0C:
        if ((v >> 16) == 0x05FA) { cpu.aircr = v & 0x700; if (v & 4) stop(ARM_STOP_RESETREQ, a); }
        break;
    case 0xE000ED10: cpu.scr = v; break;
    case 0xE000ED14: cpu.ccr = v; break;
    case 0xE000ED24: cpu.shcsr = v; break;
    case 0xE000EF00:                            // STIR: external interrupt v & 0x1FF made pending, as a write of its bit to ISPR
        if ((v & 0x1ff) < NEXC - 16) { cpu.pending[16 + (v & 0x1ff)] = 1; cpu.irq_check = 1, attn |= ATTN_IRQ; }
        break;
    }
}

static void scs_write(uint32_t a, uint32_t size, uint32_t v) {
    for (uint32_t i = 0; i < size; i++) {       // the priority bytes can be written one at a time
        uint32_t b = a + i;
        if (b >= 0xE000E400 && b < 0xE000E400 + NEXC - 16) cpu.prio[16 + (b - 0xE000E400)] = (uint8_t)(v >> (8 * i));
        else if (b >= 0xE000ED18 && b < 0xE000ED24) cpu.prio[4 + (b - 0xE000ED18)] = (uint8_t)(v >> (8 * i));
        else goto other;
    }
    cpu.irq_check = 1, attn |= ATTN_IRQ;
    return;
other:
    if (size == 4) { scs_write32(a, v); return; }
    uint32_t w = a & ~3u, sh = 8 * (a & 3), mask = ((1u << (8 * size)) - 1) << sh;
    if ((w >= 0xE000E100 && w < 0xE000E300) || w == 0xE000ED04) scs_write32(w, v << sh);     // write-one-to-act registers
    else scs_write32(w, (scs_read(w) & ~mask) | (v << sh & mask));
}

// ---------------------------------------------------------------- arithmetic helpers

static inline uint32_t add_c(uint32_t a, uint32_t b, uint32_t cin, uint32_t setf) {
    uint32_t r = a + b + cin;                   // 32-bit only: the carry out is r < a, or r == a with a carry in
    if (setf) { cpu.c = cin ? r <= a : r < a; cpu.v = (~(a ^ b) & (a ^ r)) >> 31; cpu.n = r; cpu.z = r; }
    return r;
}

// type 0 LSL, 1 LSR, 2 ASR, 3 ROR, 4 RRX. An amount of 0 leaves value and carry alone.
static uint32_t shift_c(uint32_t v, uint32_t type, uint32_t amt, uint32_t *c) {
    if (type == 4) { uint32_t r = (v >> 1) | (*c << 31); *c = v & 1; return r; }
    if (!amt) return v;
    switch (type) {
    case 0:
        if (amt < 32) { *c = (v >> (32 - amt)) & 1; return v << amt; }
        *c = amt == 32 ? v & 1 : 0; return 0;
    case 1:
        if (amt < 32) { *c = (v >> (amt - 1)) & 1; return v >> amt; }
        *c = amt == 32 ? v >> 31 : 0; return 0;
    case 2:
        if (amt < 32) { *c = (v >> (amt - 1)) & 1; return (uint32_t)((int32_t)v >> amt); }
        *c = v >> 31; return (v >> 31) ? 0xffffffff : 0;
    default: {
        uint32_t s = amt & 31, r = s ? (v >> s) | (v << (32 - s)) : v;
        *c = r >> 31; return r; }
    }
}

static uint32_t shift_imm(uint32_t v, uint32_t type, uint32_t imm5, uint32_t *c) {
    if (type == 0) return shift_c(v, 0, imm5, c);
    if (type == 3) return imm5 ? shift_c(v, 3, imm5, c) : shift_c(v, 4, 1, c);
    return shift_c(v, type, imm5 ? imm5 : 32, c);
}

static uint32_t expand_imm_c(uint32_t imm12, uint32_t *c) {
    uint32_t b = imm12 & 0xff;
    if (!(imm12 & 0xc00)) {
        switch ((imm12 >> 8) & 3) {
        case 0: return b;
        case 1: return b << 16 | b;
        case 2: return b << 24 | b << 8;
        default: return b << 24 | b << 16 | b << 8 | b;
        }
    }
    uint32_t rot = imm12 >> 7, u = 0x80 | (imm12 & 0x7f), r = (u >> rot) | (u << (32 - rot));
    *c = r >> 31;
    return r;
}

static inline int cond_ok(uint32_t c) {
    int r;
    switch (c >> 1) {
    case 0: r = FZ(); break;
    case 1: r = cpu.c; break;
    case 2: r = FN(); break;
    case 3: r = cpu.v; break;
    case 4: r = cpu.c && cpu.z; break;
    case 5: r = FN() == cpu.v; break;
    case 6: r = FN() == cpu.v && cpu.z; break;
    default: return 1;
    }
    return (c & 1) ? !r : r;
}

static uint32_t msr_read(uint32_t sysm) {
    switch (sysm) {
    case 0: case 1: case 2: case 3: return (get_xpsr() & 0xf8000000) | ((sysm & 1) ? cpu.ipsr : 0);
    case 5: return cpu.ipsr;
    case 6: case 7: return (sysm & 1) ? cpu.ipsr : 0;
    case 8: return get_msp();
    case 9: return get_psp();
    case 16: return cpu.primask;
    case 17: case 18: return cpu.basepri;
    case 19: return cpu.faultmask;
    case 20: return cpu.control;
    }
    return 0;
}

// Anything pending, or a level line up? (When not, a change of the masks cannot let an exception in: no check needed.)
static int irq_any(void) {
    if (cpu.nlines) return 1;
    for (int w = 0; w < NEXC; w += 4) if (BYTES4(cpu.pending + w)) return 1;
    return 0;
}

static void msr_write(uint32_t sysm, uint32_t mask, uint32_t v) {
    switch (sysm) {
    case 0: case 1: case 2: case 3: if (mask & 2) set_flags(v); break;
    case 8: set_msp(v & ~3u); break;
    case 9: set_psp(v & ~3u); break;
    case 16: cpu.primask = v & 1; break;
    case 17: cpu.basepri = v & 0xff; break;
    case 18: if ((v & 0xff) && ((v & 0xff) < cpu.basepri || !cpu.basepri)) cpu.basepri = v & 0xff; break;
    case 19: cpu.faultmask = v & 1; break;
    case 20: {
        int was = psp_active();
        cpu.control = cpu.ipsr ? (cpu.control & 2) | (v & 1) : v & 3;
        int now = psp_active();
        if (was && !now) { cpu.psp_bank = cpu.r[13]; cpu.r[13] = cpu.msp_bank; }
        if (!was && now) { cpu.msp_bank = cpu.r[13]; cpu.r[13] = cpu.psp_bank; }
        break; }
    }
    if (irq_any()) cpu.irq_check = 1, attn |= ATTN_IRQ;      // (the FreeRTOS critical sections: BASEPRI, many a frame)
}

// ---------------------------------------------------------------- 16-bit instructions

__attribute__((noinline)) static void exec16(uint32_t op, uint32_t setf) {
    uint32_t *r = cpu.r;
    uint32_t rd, rm, a, b, res, c, addr;
    switch (op >> 11) {
    case 0: case 1: case 2: {                   // LSL, LSR, ASR by immediate
        rd = op & 7; a = r[(op >> 3) & 7]; c = cpu.c;
        res = shift_imm(a, op >> 11, (op >> 6) & 31, &c);
        r[rd] = res;
        if (setf) { NZ(res); cpu.c = c; }
        break; }
    case 3:                                     // ADD, SUB of a register or a 3-bit immediate
        a = r[(op >> 3) & 7]; b = (op >> 6) & 7;
        if (!(op & 0x400)) b = r[b];
        r[op & 7] = (op & 0x200) ? add_c(a, ~b, 1, setf) : add_c(a, b, 0, setf);
        break;
    case 4: rd = (op >> 8) & 7; r[rd] = op & 0xff; if (setf) NZ(r[rd]); break;
    case 5: add_c(r[(op >> 8) & 7], ~(op & 0xff), 1, 1); break;
    case 6: rd = (op >> 8) & 7; r[rd] = add_c(r[rd], op & 0xff, 0, setf); break;
    case 7: rd = (op >> 8) & 7; r[rd] = add_c(r[rd], ~(op & 0xff), 1, setf); break;
    case 8:
        if (!(op & 0x400)) {
            rd = op & 7; a = r[rd]; b = r[(op >> 3) & 7]; c = cpu.c;
            switch ((op >> 6) & 15) {
            case 0: res = a & b; break;
            case 1: res = a ^ b; break;
            case 2: res = shift_c(a, 0, b & 0xff, &c); break;
            case 3: res = shift_c(a, 1, b & 0xff, &c); break;
            case 4: res = shift_c(a, 2, b & 0xff, &c); break;
            case 5: r[rd] = add_c(a, b, cpu.c, setf); return;
            case 6: r[rd] = add_c(a, ~b, cpu.c, setf); return;
            case 7: res = shift_c(a, 3, b & 0xff, &c); break;
            case 8: NZ(a & b); return;
            case 9: r[rd] = add_c(~b, 0, 1, setf); return;
            case 10: add_c(a, ~b, 1, 1); return;
            case 11: add_c(a, b, 0, 1); return;
            case 12: res = a | b; break;
            case 13: res = a * b; break;
            case 14: res = a & ~b; break;
            default: res = ~b; break;
            }
            r[rd] = res;
            if (setf) { NZ(res); cpu.c = c; }
        } else {
            rd = (op & 7) | ((op >> 4) & 8); rm = (op >> 3) & 15;
            switch ((op >> 8) & 3) {
            case 0: res = REG(rd) + REG(rm); if (rd == 15) r[15] = res & ~1u; else r[rd] = res; break;
            case 1: add_c(REG(rd), ~REG(rm), 1, 1); break;
            case 2: res = REG(rm); if (rd == 15) r[15] = res & ~1u; else r[rd] = res; break;
            default:
                a = REG(rm);
                if (op & 0x80) r[14] = (cur + 2) | 1;
                branch_x(a);
                break;
            }
        }
        break;
    case 9: rd = (op >> 8) & 7; r[rd] = rd32((cur4 & ~3u) + ((op & 0xff) << 2)); break;
    case 10: case 11:
        addr = r[(op >> 3) & 7] + r[(op >> 6) & 7]; rd = op & 7;
        switch ((op >> 9) & 7) {
        case 0: wr32(addr, r[rd]); break;
        case 1: wr16(addr, r[rd]); break;
        case 2: wr8(addr, r[rd]); break;
        case 3: r[rd] = (uint32_t)(int8_t)rd8(addr); break;
        case 4: r[rd] = rd32(addr); break;
        case 5: r[rd] = rd16(addr); break;
        case 6: r[rd] = rd8(addr); break;
        default: r[rd] = (uint32_t)(int16_t)rd16(addr); break;
        }
        break;
    case 12: wr32(r[(op >> 3) & 7] + ((op >> 6) & 31) * 4, r[op & 7]); break;
    case 13: r[op & 7] = rd32(r[(op >> 3) & 7] + ((op >> 6) & 31) * 4); break;
    case 14: wr8(r[(op >> 3) & 7] + ((op >> 6) & 31), r[op & 7]); break;
    case 15: r[op & 7] = rd8(r[(op >> 3) & 7] + ((op >> 6) & 31)); break;
    case 16: wr16(r[(op >> 3) & 7] + ((op >> 6) & 31) * 2, r[op & 7]); break;
    case 17: r[op & 7] = rd16(r[(op >> 3) & 7] + ((op >> 6) & 31) * 2); break;
    case 18: wr32(r[13] + (op & 0xff) * 4, r[(op >> 8) & 7]); break;
    case 19: r[(op >> 8) & 7] = rd32(r[13] + (op & 0xff) * 4); break;
    case 20: r[(op >> 8) & 7] = (cur4 & ~3u) + (op & 0xff) * 4; break;
    case 21: r[(op >> 8) & 7] = r[13] + (op & 0xff) * 4; break;
    case 22: case 23:
        switch ((op >> 8) & 15) {
        case 0: if (op & 0x80) r[13] -= (op & 0x7f) * 4; else r[13] += (op & 0x7f) * 4; break;
        case 1: case 3: case 9: case 11:        // CBZ, CBNZ
            if ((r[op & 7] == 0) != ((op >> 11) & 1)) r[15] = cur4 + (((op >> 3) & 0x1f) << 1 | ((op >> 9) & 1) << 6);
            break;
        case 2:
            a = r[(op >> 3) & 7];
            switch ((op >> 6) & 3) {
            case 0: r[op & 7] = (uint32_t)(int16_t)a; break;
            case 1: r[op & 7] = (uint32_t)(int8_t)a; break;
            case 2: r[op & 7] = a & 0xffff; break;
            default: r[op & 7] = a & 0xff; break;
            }
            break;
        case 4: case 5: {                       // PUSH
            uint32_t list = (op & 0xff) | ((op & 0x100) << 6), n = 0;
            for (int i = 0; i < 15; i++) n += (list >> i) & 1;
            addr = r[13] - 4 * n;
            r[13] = addr;
            for (int i = 0; i < 15; i++) if (list >> i & 1) { wr32(addr, r[i]); addr += 4; }
            break; }
        case 6:                                 // CPS
            if ((op & 0xffe0) != 0xb660) { stop(ARM_STOP_UNDEF, cur); break; }
            if (op & 2) cpu.primask = (op >> 4) & 1;
            if (op & 1) cpu.faultmask = (op >> 4) & 1;
            if (irq_any()) cpu.irq_check = 1, attn |= ATTN_IRQ;
            break;
        case 10:
            a = r[(op >> 3) & 7];
            switch ((op >> 6) & 3) {
            case 0: r[op & 7] = a >> 24 | (a >> 8 & 0xff00) | (a << 8 & 0xff0000) | a << 24; break;
            case 1: r[op & 7] = (a >> 8 & 0x00ff00ff) | (a << 8 & 0xff00ff00); break;
            case 3: r[op & 7] = (uint32_t)(int16_t)((a >> 8 & 0xff) | (a << 8 & 0xff00)); break;
            default: stop(ARM_STOP_UNDEF, cur); break;
            }
            break;
        case 12: case 13: {                     // POP
            uint32_t pcv = 0;
            addr = r[13];
            for (int i = 0; i < 8; i++) if (op >> i & 1) { r[i] = rd32(addr); addr += 4; }
            if (op & 0x100) { pcv = rd32(addr); addr += 4; }
            r[13] = addr;
            if (op & 0x100) branch_x(pcv);
            break; }
        case 14: stop(ARM_STOP_BKPT, op & 0xff); break;
        case 15:
            if (op & 15) cpu.itstate = op & 0xff;       // IT
            else if ((op & 0xf0) == 0x30) cpu.sleeping = 1, cpu.irq_check = 1, attn |= ATTN_IRQ;     // WFI
            break;                                      // NOP, YIELD, WFE, SEV
        default: stop(ARM_STOP_UNDEF, cur); break;
        }
        break;
    case 24: {                                  // STMIA
        rd = (op >> 8) & 7; addr = r[rd];
        for (int i = 0; i < 8; i++) if (op >> i & 1) { wr32(addr, r[i]); addr += 4; }
        r[rd] = addr;
        break; }
    case 25: {                                  // LDMIA
        rd = (op >> 8) & 7; addr = r[rd];
        for (int i = 0; i < 8; i++) if (op >> i & 1) { r[i] = rd32(addr); addr += 4; }
        if (!(op >> rd & 1)) r[rd] = addr;
        break; }
    case 26: case 27:
        c = (op >> 8) & 15;
        if (c == 15) { cpu.pending[11] = 1; cpu.irq_check = 1, attn |= ATTN_IRQ; }       // SVC
        else if (c == 14) stop(ARM_STOP_UNDEF, cur);
        else if (cond_ok(c)) r[15] = cur4 + (uint32_t)((int32_t)(int8_t)op * 2);
        break;
    case 28: r[15] = cur4 + (uint32_t)(((int32_t)(op << 21)) >> 20); break;
    default: stop(ARM_STOP_UNDEF, cur); break;
    }
}

// ---------------------------------------------------------------- 32-bit instructions

static void dp32(uint32_t op, uint32_t s, uint32_t rd, uint32_t rn, uint32_t b, uint32_t carry) {
    uint32_t a = REG(rn), res;
    switch (op) {
    case 0: res = a & b; if (rd == 15) goto test; break;
    case 1: res = a & ~b; break;
    case 2: res = rn == 15 ? b : (a | b); break;
    case 3: res = rn == 15 ? ~b : (a | ~b); break;
    case 4: res = a ^ b; if (rd == 15) goto test; break;
    case 8: if (rd == 15) { if (s) add_c(a, b, 0, 1); else stop(ARM_STOP_UNDEF, cur); return; } cpu.r[rd] = add_c(a, b, 0, s); return;
    case 10: cpu.r[rd] = add_c(a, b, cpu.c, s); return;
    case 11: cpu.r[rd] = add_c(a, ~b, cpu.c, s); return;
    case 13: if (rd == 15) { if (s) add_c(a, ~b, 1, 1); else stop(ARM_STOP_UNDEF, cur); return; } cpu.r[rd] = add_c(a, ~b, 1, s); return;
    case 14: cpu.r[rd] = add_c(~a, b, 1, s); return;
    default: stop(ARM_STOP_UNDEF, cur); return;
    }
    cpu.r[rd] = res;
    if (s) { NZ(res); cpu.c = carry; }
    return;
test:
    if (!s) { stop(ARM_STOP_UNDEF, cur); return; }
    NZ(res); cpu.c = carry;
}

__attribute__((noinline)) static void exec32(uint32_t h1, uint32_t h2) {
    uint32_t *r = cpu.r;
    uint32_t rn = h1 & 15, rd = (h2 >> 8) & 15, rt = h2 >> 12, rm = h2 & 15;
    uint32_t a, b, c, res, addr, imm;

    if ((h1 & 0x1800) == 0x0800) {
        if (h1 & 0x0400) goto undef;                    // coprocessor
        if (h1 & 0x0200) {                              // data processing, shifted register
            c = cpu.c;
            b = shift_imm(REG(rm), (h2 >> 4) & 3, ((h2 >> 12) & 7) << 2 | ((h2 >> 6) & 3), &c);
            dp32((h1 >> 5) & 15, (h1 >> 4) & 1, rd, rn, b, c);
            return;
        }
        if (!(h1 & 0x0040)) {                           // LDM, STM, PUSH, POP
            uint32_t mode = (h1 >> 7) & 3, n = 0, base = r[rn], wb;
            if (mode != 1 && mode != 2) goto undef;
            for (int i = 0; i < 16; i++) n += (h2 >> i) & 1;
            addr = mode == 2 ? base - 4 * n : base;
            wb = mode == 2 ? base - 4 * n : base + 4 * n;
            if (h1 & 0x10) {
                uint32_t pcv = 0;
                for (int i = 0; i < 15; i++) if (h2 >> i & 1) { r[i] = rd32(addr); addr += 4; }
                if (h2 & 0x8000) pcv = rd32(addr);
                if ((h1 & 0x20) && !(h2 >> rn & 1)) r[rn] = wb;
                if (h2 & 0x8000) branch_x(pcv);
            } else {
                for (int i = 0; i < 15; i++) if (h2 >> i & 1) { wr32(addr, r[i]); addr += 4; }
                if (h1 & 0x20) r[rn] = wb;
            }
            return;
        }
        if (!(h1 & 0x0100) && !(h1 & 0x0020)) {         // exclusive access and table branch
            if (!(h1 & 0x0080)) {
                addr = r[rn] + (h2 & 0xff) * 4;
                if (h1 & 0x10) r[rt] = rd32(addr); else { wr32(addr, r[rt]); r[rd] = 0; }
                return;
            }
            switch (((h1 & 0x10) << 4) | ((h2 >> 4) & 15)) {
            case 0x100: r[15] = cur4 + 2 * rd8(REG(rn) + r[rm]); return;
            case 0x101: r[15] = cur4 + 2 * rd16(REG(rn) + 2 * r[rm]); return;
            case 0x104: r[rt] = rd8(r[rn]); return;
            case 0x105: r[rt] = rd16(r[rn]); return;
            case 0x004: wr8(r[rn], r[rt]); r[rm] = 0; return;
            case 0x005: wr16(r[rn], r[rt]); r[rm] = 0; return;
            }
            goto undef;
        }
        {                                               // LDRD, STRD
            uint32_t base = rn == 15 ? (cur4 & ~3u) : r[rn], off;
            imm = (h2 & 0xff) << 2;
            off = (h1 & 0x80) ? base + imm : base - imm;
            addr = (h1 & 0x100) ? off : base;
            if (h1 & 0x10) {
                a = rd32(addr); b = rd32(addr + 4);
                if (h1 & 0x20) r[rn] = off;
                r[rt] = a; r[rd] = b;
            } else {
                wr32(addr, r[rt]); wr32(addr + 4, r[rd]);
                if (h1 & 0x20) r[rn] = off;
            }
            return;
        }
    }

    if ((h1 & 0x1800) == 0x1000) {
        if (h2 & 0x8000) {                              // branches and system instructions
            uint32_t S = (h1 >> 10) & 1, J1 = (h2 >> 13) & 1, J2 = (h2 >> 11) & 1;
            if (h2 & 0x1000) {                          // B, BL
                imm = S << 24 | (!(J1 ^ S)) << 23 | (!(J2 ^ S)) << 22 | (h1 & 0x3ff) << 12 | (h2 & 0x7ff) << 1;
                if (h2 & 0x4000) r[14] = cur4 | 1;
                r[15] = cur4 + (uint32_t)((int32_t)(imm << 7) >> 7);
                return;
            }
            if (h2 & 0x4000) goto undef;
            if ((h1 & 0x0380) != 0x0380) {              // conditional branch
                imm = S << 20 | J2 << 19 | J1 << 18 | (h1 & 0x3f) << 12 | (h2 & 0x7ff) << 1;
                if (cond_ok((h1 >> 6) & 15)) r[15] = cur4 + (uint32_t)((int32_t)(imm << 11) >> 11);
                return;
            }
            switch ((h1 >> 4) & 0x7f) {
            case 0x38: case 0x39: msr_write(h2 & 0xff, (h2 >> 10) & 3, r[rn]); return;
            case 0x3a: if ((h2 & 0xff) == 3) cpu.sleeping = 1, cpu.irq_check = 1, attn |= ATTN_IRQ; return;
            case 0x3b: return;                          // CLREX, DSB, DMB, ISB
            case 0x3e: case 0x3f: r[rd] = msr_read(h2 & 0xff); return;
            }
            goto undef;
        }
        imm = ((h1 >> 10) & 1) << 11 | ((h2 >> 12) & 7) << 8 | (h2 & 0xff);
        if (!(h1 & 0x0200)) {                           // data processing, modified immediate
            c = cpu.c;
            b = expand_imm_c(imm, &c);
            dp32((h1 >> 5) & 15, (h1 >> 4) & 1, rd, rn, b, c);
            return;
        }
        {                                               // data processing, plain immediate
            uint32_t lsb = ((h2 >> 12) & 7) << 2 | ((h2 >> 6) & 3), w = h2 & 31;
            switch ((h1 >> 4) & 0x1f) {
            case 0x00: r[rd] = (rn == 15 ? (cur4 & ~3u) : r[rn]) + imm; return;
            case 0x04: r[rd] = rn << 12 | imm; return;
            case 0x0a: r[rd] = (rn == 15 ? (cur4 & ~3u) : r[rn]) - imm; return;
            case 0x0c: r[rd] = (r[rd] & 0xffff) | (rn << 12 | imm) << 16; return;
            case 0x10: case 0x12: {                     // SSAT
                if ((h1 & 0x20) && !lsb) goto undef;
                int32_t x = (h1 & 0x20) ? (int32_t)r[rn] >> lsb : (int32_t)(r[rn] << lsb);
                int32_t hi = (int32_t)((1u << w) - 1), lo = -hi - 1;
                if (x > hi) { x = hi; cpu.q = 1; } else if (x < lo) { x = lo; cpu.q = 1; }
                r[rd] = (uint32_t)x;
                return; }
            case 0x18: case 0x1a: {                     // USAT
                if ((h1 & 0x20) && !lsb) goto undef;
                int32_t x = (h1 & 0x20) ? (int32_t)r[rn] >> lsb : (int32_t)(r[rn] << lsb);
                int64_t hi = ((int64_t)1 << w) - 1;
                if (x < 0) { x = 0; cpu.q = 1; } else if (x > hi) { x = (int32_t)hi; cpu.q = 1; }
                r[rd] = (uint32_t)x;
                return; }
            case 0x14: r[rd] = (uint32_t)((int32_t)(r[rn] << (31 - lsb - w)) >> (31 - w)); return;     // SBFX, width w + 1
            case 0x1c: r[rd] = (r[rn] << (31 - lsb - w)) >> (31 - w); return;                           // UBFX
            case 0x16: {                                // BFI, BFC (w = msb)
                uint32_t n = w - lsb + 1, mask = (n >= 32 ? 0xffffffff : (1u << n) - 1) << lsb;
                r[rd] = (r[rd] & ~mask) | ((rn == 15 ? 0 : r[rn] << lsb) & mask);
                return; }
            }
            goto undef;
        }
    }

    if (h1 & 0x0400) goto undef;                        // coprocessor
    if (!(h1 & 0x0200)) {                               // loads and stores of one register
        uint32_t size = (h1 >> 5) & 3, load = h1 & 0x10, wbreg = 16, wbval = 0;
        if (size == 3 || (!load && (h1 & 0x100))) goto undef;
        if (rn == 15) {
            if (!load) goto undef;
            addr = (h1 & 0x80) ? (cur4 & ~3u) + (h2 & 0xfff) : (cur4 & ~3u) - (h2 & 0xfff);
        } else if (h1 & 0x80) addr = r[rn] + (h2 & 0xfff);
        else if (h2 & 0x800) {
            uint32_t off = (h2 & 0x200) ? r[rn] + (h2 & 0xff) : r[rn] - (h2 & 0xff);
            addr = (h2 & 0x400) ? off : r[rn];
            if (h2 & 0x100) { wbreg = rn; wbval = off; }
        } else if (!(h2 & 0x7c0)) addr = r[rn] + (r[rm] << ((h2 >> 4) & 3));
        else goto undef;
        if (!load) {
            a = REG(rt);
            if (size == 0) wr8(addr, a); else if (size == 1) wr16(addr, a); else wr32(addr, a);
            if (wbreg < 16) r[wbreg] = wbval;
            return;
        }
        if (rt == 15 && size != 2) return;              // PLD, PLI
        if (size == 0) res = (h1 & 0x100) ? (uint32_t)(int8_t)rd8(addr) : rd8(addr);
        else if (size == 1) res = (h1 & 0x100) ? (uint32_t)(int16_t)rd16(addr) : rd16(addr);
        else res = rd32(addr);
        if (wbreg < 16) r[wbreg] = wbval;
        if (rt == 15) branch_x(res); else r[rt] = res;
        return;
    }
    if (!(h1 & 0x0100)) {                               // data processing, register
        if ((h2 & 0xf000) != 0xf000) goto undef;
        if (!(h1 & 0x80)) {
            if (!(h2 & 0xf0)) {                         // shift by register
                c = cpu.c;
                res = shift_c(r[rn], (h1 >> 5) & 3, r[rm] & 0xff, &c);
                r[rd] = res;
                if (h1 & 0x10) { NZ(res); cpu.c = c; }
                return;
            }
            if (!(h2 & 0x80)) goto undef;
            c = 8 * ((h2 >> 4) & 3);
            a = c ? (r[rm] >> c) | (r[rm] << (32 - c)) : r[rm];
            switch ((h1 >> 4) & 7) {
            case 0: res = (uint32_t)(int16_t)a; break;
            case 1: res = a & 0xffff; break;
            case 4: res = (uint32_t)(int8_t)a; break;
            case 5: res = a & 0xff; break;
            default: goto undef;
            }
            r[rd] = rn == 15 ? res : res + r[rn];
            return;
        }
        if ((h2 & 0xc0) != 0x80) goto undef;
        a = r[rm];
        switch (((h1 >> 4) & 3) << 4 | ((h2 >> 4) & 3)) {
        case 0x10: r[rd] = a >> 24 | (a >> 8 & 0xff00) | (a << 8 & 0xff0000) | a << 24; return;
        case 0x11: r[rd] = (a >> 8 & 0x00ff00ff) | (a << 8 & 0xff00ff00); return;
        case 0x12: res = 0; for (int i = 0; i < 32; i++) res |= (a >> i & 1) << (31 - i); r[rd] = res; return;
        case 0x13: r[rd] = (uint32_t)(int16_t)((a >> 8 & 0xff) | (a << 8 & 0xff00)); return;
        case 0x30: res = 0; while (res < 32 && !(a & 0x80000000u >> res)) res++; r[rd] = res; return;
        }
        goto undef;
    }
    if (!(h1 & 0x80)) {                                 // multiply
        if ((h1 & 0x70) || (h2 & 0xc0)) goto undef;
        res = r[rn] * r[rm];
        if (h2 & 0x10) r[rd] = r[rt] - res;
        else r[rd] = rt == 15 ? res : res + r[rt];
        return;
    }
    {                                                   // long multiply, divide
        uint32_t op2 = (h2 >> 4) & 15;
        uint64_t acc = (uint64_t)r[rd] << 32 | r[rt], p;
        switch ((h1 >> 4) & 7) {
        case 0: if (op2) goto undef; p = (uint64_t)((int64_t)(int32_t)r[rn] * (int32_t)r[rm]); break;
        case 2: if (op2) goto undef; p = (uint64_t)r[rn] * r[rm]; break;
        case 4: if (op2) goto undef; p = acc + (uint64_t)((int64_t)(int32_t)r[rn] * (int32_t)r[rm]); break;
        case 6: if (op2) goto undef; p = acc + (uint64_t)r[rn] * r[rm]; break;
        case 1:
            if (op2 != 15) goto undef;
            if (!r[rm]) r[rd] = 0;
            else if (r[rn] == 0x80000000 && r[rm] == 0xffffffff) r[rd] = 0x80000000;
            else r[rd] = (uint32_t)((int32_t)r[rn] / (int32_t)r[rm]);
            return;
        case 3:
            if (op2 != 15) goto undef;
            r[rd] = r[rm] ? r[rn] / r[rm] : 0;
            return;
        default: goto undef;
        }
        r[rt] = (uint32_t)p; r[rd] = (uint32_t)(p >> 32);
        return;
    }
undef:
    stop(ARM_STOP_UNDEF, cur);
}

// ---------------------------------------------------------------- the interface

#ifdef ARM_PAGED_MEM
void arm_init(void) {
    arm_tlb_flush();
    memset(&cpu, 0, sizeof cpu);
    cpu.st_zero_at = NEVER;
    nbreaks = 0;
    nidle = 0; nnat = 0; idle_unless = 0; spec_rebuild();
}

// Pages are the machine's (arm_mem.h): there is nothing to map.
uint8_t *arm_map(uint32_t base, uint32_t size, uint8_t *mem, int writable) { (void)base; (void)size; (void)mem; (void)writable; return 0; }
#else
void arm_init(void) {
    for (int i = 0; i < nregions; i++) { if (regions[i].owned) free(regions[i].p); regions[i].p = 0; }
    nregions = 0; hot = 0;
    memset(&cpu, 0, sizeof cpu);
    cpu.st_zero_at = NEVER;
    nbreaks = 0;
    nidle = 0; nnat = 0; idle_unless = 0; spec_rebuild();
}

uint8_t *arm_map(uint32_t base, uint32_t size, uint8_t *mem, int writable) {
    if (nregions == (int)(sizeof regions / sizeof regions[0])) return 0;
    int owned = !mem;
    if (!mem) mem = calloc(size, 1);
    regions[nregions++] = (Region){base, size, mem, writable, owned};
    hot = 0;
    return mem;
}
#endif

void arm_set_mmio(arm_mmio_rd_fn rd, arm_mmio_wr_fn wr) { mmio_rd = rd; mmio_wr = wr; }

void arm_reset(uint32_t vtor) {
    memset(&cpu, 0, sizeof cpu);
    cpu.st_zero_at = NEVER;
    cpu.vtor = vtor;
    cpu.ccr = 0x200;
    cpu.r[13] = rd32(vtor) & ~3u;
    cpu.r[15] = rd32(vtor + 4) & ~1u;
    cpu.r[14] = 0xffffffff;
}

void arm_stop(void) { stop(ARM_STOP_HOST, 0); }

// ---------------------------------------------------------------- native routines
// Routines of the program done in C instead of instruction by instruction, each a transcription of the program's own code
// that leaves exactly what the code leaves: every register, the flags, the memory it writes (stack words included) and
// the cycles it takes (one per instruction, IT-skipped ones too). A native runs only when its cycles fit before the next
// event (the run's end, a tick) and nothing calls for attention; otherwise, or when anything is unusual (a hardware
// address, an IT block, a return address the code could not return to), the program's own code runs. So the machine
// is the same, cycle for cycle, with natives or without. ARM_NATIVE_VERIFY builds run the program's code instead and
// compare it with what the native would have left, call by call (arm_native_stats).
enum { NAT_LOOP16, NAT_WORDCOPY, NAT_ULDIVMOD, NAT_SCALER_WAIT, NAT_MASKCOPY, NAT_FILL8, NAT_TASKSWITCH, NAT_TICK, NAT_DDIV,
       NAT_CAMLINE, NAT_CRC16, NAT_FILL16, NAT_CLR32, NAT_CPY32, NAT_CPY8U, NAT_LZ4, NAT_DELAY, NAT_SORT, NAT_TSEARCH, NAT_FLAGS4, NAT_ZSKIP, NAT_DATE, NAT_S2D, NAT_PET5, NAT_CHAIN, NAT_CHAIN2, NAT_CHAIN3, NAT_EV3, NAT_SCAN, NAT_NODE7, NAT_PCACHE, NAT_RAMP, NAT_D616, NAT_COLOUR, NAT_WAITB, NAT_SQRT, NAT_DESC, NAT_BUILD, NAT_PXW, NAT_RDBACK, NAT_PREAD, NAT_UNPACK6,
       // the same routines in the earlier Pix (v3), with that firmware's addresses (NatRom NR_V3; README "A second ROM")
       NAT_SCALER_WAIT3, NAT_DDIV3, NAT_TASKSWITCH3, NAT_TICK3, NAT_CRC16_3, NAT_DELAY3, NAT_TSEARCH3, NAT_DATE3, NAT_S2D3,
       NAT_EV3_3, NAT_NODE7_3, NAT_RAMP3, NAT_UNPACK6_3, NAT_LZ4_3, NAT_WAITB3, NAT_PCACHE3, NAT_DESC3, NAT_BUILD3, NAT_PXW3,
       NAT_RDBACK3, NAT_CAMLINE3, NAT_ZSKIP3, NAT_FLAGS4_3, NAT_PET5_3,
       // natives written for v3's own code (stage B)
       NAT_COLOUR3, NAT_OSCAN3, NAT_NIB3, NAT_ISQRT3, NAT_BSRCH3,
       // the host's QR hook (arm_natives_qr; README "Download codes"): not transcriptions, a deliberate host intervention
       NAT_QRPIC, NAT_QRDEC,
       // the CPU clock switch's two waits (Set L31; README "Download codes"): the jingle's end with the watchdog, the blanking
       NAT_MWAIT, NAT_VBWAIT, NAT_MWAIT3, NAT_VBWAIT3 };
typedef struct { uint32_t pc; uint8_t kind, src, dst, cnt, lim, tmp; uint32_t exit; } Native;
#define NAT_MAX 64
static Native natives[NAT_MAX];
static uint64_t nat_calls[NAT_MAX], nat_cycles[NAT_MAX], nat_declined[NAT_MAX];
#ifdef ARM_NATIVE_HOST_TIME         // a host that wants each native's own running time defines this as its tick counter (uint32_t):
static uint32_t nat_host[NAT_MAX];  // the ticks spent in each (calls that ran and calls that declined), wrapping
uint32_t arm_native_host(int i) { return i >= 0 && i < NAT_MAX ? nat_host[i] : 0; }
#endif

// The state a native leaves, before it is applied.
typedef struct { uint32_t r[16], n, z, c, v; uint32_t k; uint32_t cp_src, cp_dst, cp_n, cp_size, reads, cp_and, cp_fill; } NatOut;
// Memory a native writes, in order (applied with the interpreter's own stores, so allocation, flash and watch behave alike):
// single words here (stack words), then a copy (cp_*: cp_n items of cp_size bytes from cp_src to cp_dst, which do not overlap),
// done at apply time by reading the source, so no buffer the size of the copy is needed.
#ifdef ARM_NATIVE_VERIFY
#define NAT_LOG 544                     // the camera line's prediction has 22, an LZ4 sequence up to 512 bytes (verify only)
#else
#define NAT_LOG 16
#endif
static struct { uint32_t a, v; uint8_t size; } nat_log[NAT_LOG];
static int nat_nlog;

// The addresses of one firmware that natives have written into them (loop heads, return addresses, RAM variables, tables),
// for the natives whose routine is the same, instruction for instruction, in both ROMs but for those addresses. Those
// natives are always-inline bodies taking a NatRom, instantiated once a ROM with a constant table (NR_PARTY, NR_V3), so the
// compiler puts the values into each instance as immediates as before. The v3 values were read from v3's code by
// comparing it with the Party's (README "A second ROM": tools prove.py / cmpfn.py in the scratch folder agent_v3).
typedef struct {
    uint32_t sw_lr, sw_ret;                         // the scaler stop's wait: lr after its call of 0x1006DC58, its return
    uint32_t ddiv_tab;                              // __aeabi_ddiv's reciprocal table
    uint32_t rtos_vars, rtos_ready;                 // FreeRTOS's variables, its ready lists
    uint32_t tk_ret1, tk_ret2, tk_ret3;             // the tick's lr after uxListRemove (twice) and vListInsertEnd
    uint32_t ts_key, ts_root, ts_end, ts_ret;       // 0x202E: the end node's key, the root pointer, the end node, lr
    uint32_t dt_table, dt_r1, dt_r2, dt_r3, dt_r4, dt_r5, dt_r6, dt_r7;     // the date routines' table and return addresses
    uint32_t ev_tab, ev_r1, ev_r2;                  // 0x100046B8's table, its two return addresses
    uint32_t node_ret;                              // 0x1004C26C: lr after its last 0x1004D616 call
    uint32_t ramp_tab;                              // 0x1006AF84's pointer pairs
    uint32_t unpack6_head, crc_head, crc_pop, delay_head;  // loop heads and the CRC-16's pop
    uint32_t waitb_head;                            // the camera strip byte's wait loop
    uint32_t lz_head, lz_one, lz_inc, lz_dec;       // LZ4: the loop head, the word read as `one`, inc32 / dec64 tables
    uint32_t lz_r_le16, lz_r_cpy, lz_r_le16a, lz_r_cpy2, lz_r_le16b, lz_r_wild, lz_r_head2;     // its return addresses
    uint32_t pc_tab, pc_r4, pc_req, pc_ret;         // the block cache look-up: its table, r4, the request, lr after memcmp
    uint32_t pc_fill;                               // its fill of a free entry (a miss stops there; 0: a miss declines)
    // The watchdog call (0x10045EE8 in the Party, 0x1003D408 in v3, r0 = 0; README "A second ROM"): its instructions from
    // its first to its pop, the place of its store among them, r1 and lr as it leaves them, the words it pushes ({r4-r6,
    // lr} or {r4, lr}). Flags (N 0 Z 1, C V kept), r0 (0) and r2, r3 are the same in both.
    uint32_t wd_n, wd_st, wd_r1, wd_lr, wd_push;
    uint32_t ds_sq_ret;                             // the octree's search: lr after its square root call
    uint32_t bd_head, bd_sq_ret, bd_wd_ret;         // the octree's build: the loop head, lr after the square root, the watchdog
    uint32_t pw_head, pw_wd_ret;                    // the pixels into 8 bits: the loop head, lr after the watchdog call
    uint32_t rb_head, rb_c1, rb_c2, rb_c3;          // the read-back: the pixel loop's head, lr after its three calls
    uint32_t rb_r270c, rb_rpoll, rb_poll, rb_r26c0; // in the call: lr after 0x1007270C, the poll's lr, the poll head, lr after 0x100726C0
    uint32_t rb_wd_ret;                             // lr after the row end's watchdog call (0: the row end has none)
    uint32_t cl_byte, cl_drv, cl_flag, cl_r_bcf0, cl_r_bd22, cl_pop, cl_kinds;     // the camera's line interrupt (cl_kinds 0: byte clear only)
    // The clock switch's waits (Party 0x10047CF8, v3 0xD1A): the instructions of the stub each call goes through (0: a direct
    // bl; v3: movw / movt / bx ip), the note player's melody pointer, ip as the melody test's and the poll's stubs leave it
    uint32_t cs_stub, mw_ptr, mw_ip, vb_ip;
} NatRom;
static const NatRom NR_PARTY = {
    0x1006dc5fu, 0x1006c175u, 0xa6bcu, 0x300012e4u, 0x3000e978u, 0x5c33u, 0x5c3fu, 0x5c57u,
    0x3000e5f0u, 0x3000e600u, 0x3000e5e8u, 0x2059u,
    0x1007a6b0u, 0x1004435fu, 0x10044281u, 0x100441f9u, 0x10044209u, 0x1004429du, 0x100443a1u, 0x1004424du,
    0x100779dcu, 0x100046cbu, 0x1000470bu, 0x1004c2b3u, 0x10081980u,
    0x1c74u, 0x10045b16u, 0x10045b38u, 0x37f2u, 0x1004637au,
    0x1005ea32u, 0x10081888u, 0x1008188cu, 0x100818acu,
    0x1005340fu, 0x1005e7afu, 0x1005e7bfu, 0x1005e8cdu, 0x1005e8d7u, 0x1005e8fdu, 0x1005ea31u,
    0x30003158u, 0x30005158u, 0x300054d8u, 0x185fu,
    0x0u,
    23, 19, 0x0u, 0x1006b1efu, 4,
    0x1004f521u,
    0x1004f2f0u, 0x1004f35bu, 0x1004f2edu,
    0x1004f79cu, 0x1004f791u,
    0x10047bd6u, 0x10047bddu, 0x10047be5u, 0x10047bedu,
    0x1006f589u, 0x1007272fu, 0x1006f5a8u, 0x1006f5bbu,
    0x10047c11u,
    0x30000720u, 0x30001350u, 0x300013a4u, 0x100469ffu, 0x1006bd27u, 0x10046a10u, 1,
    0, 0x3000310cu, 0x0u, 0x0u,
};
static const NatRom NR_V3 = {
    0x10064e4bu, 0x10063361u, 0xa7c0u, 0x300011e0u, 0x3000e770u, 0x5d13u, 0x5d1fu, 0x5d37u,
    0x3000e3e4u, 0x3000e3f4u, 0x3000e3dcu, 0x2157u,
    0x10070968u, 0x1003b9bbu, 0x1003b8ddu, 0x1003b855u, 0x1003b865u, 0x1003b8f9u, 0x1003b9fdu, 0x1003b8a9u,
    0x1006e6c0u, 0x1000415bu, 0x1000419bu, 0x1004362fu, 0x10077b20u,
    0x1d7au, 0x1003d036u, 0x1003d058u, 0x3882u, 0x1003d8d4u,
    0x10055e32u, 0x10077a28u, 0x10077a2cu, 0x10077a4cu,
    0x1004a80fu, 0x10055bafu, 0x10055bbfu, 0x10055ccdu, 0x10055cd7u, 0x10055cfdu, 0x10055e31u,
    0x30002f4cu, 0x30004f4cu, 0x300052ccu, 0x18cbu,
    0x18e4u,
    15, 13, 0x5afa55aau, 0x10068595u, 2,
    0x1004689du,
    0x1004666cu, 0x100466d7u, 0x10046669u,
    0x10046b18u, 0x10046b0du,
    0x1003f09eu, 0x1003f0a5u, 0x1003f0adu, 0x1003f0b5u,
    0x10066775u, 0x10069a67u, 0x10066794u, 0x100667a7u,
    0x0u,
    0x3000061cu, 0x3000124cu, 0x300012a0u, 0x1003dee5u, 0x10062f13u, 0x1003def6u, 0,
    3, 0x30002f00u, 0x1003f1dbu, 0x100684a5u,
};

// 1 = an access of `size` at a is to memory the interpreter reads (write = 0) or writes (write = 1) without side effects
static int nat_plain(uint32_t a, uint32_t size, int write) {
#ifdef ARM_PAGED_MEM
    int k, ar;
    if ((a & 0xfff) > 4096 - size) return 0;
    if (write ? wptr_fast(a, size) != 0 : ptr(a, size) != 0) return 1;     // plain memory the page cache holds already
    armmem_lookup(a & ~0xfffu, &k, &ar);
    if (a + size > watch_lo && a < watch_hi) return 0;
    return write ? (k == ARMMEM_RAM || k == ARMMEM_RAM_NOTE || k == ARMMEM_ZERO || k == ARMMEM_FLASH) : k != ARMMEM_NONE;
#else
    uint8_t *p = ptr(a, size);
    if (a + size > watch_lo && a < watch_hi) return 0;
    return p && (!write || hot->writable == 1);
#endif
}
// whole ranges, a page check per page
static int nat_range(uint32_t a, uint32_t n, uint32_t size, int write) {
    if (!n) return 1;
    if (a & (size - 1)) return 0;
    for (uint32_t x = a; ; x = (x & ~0xfffu) + 0x1000) {
        if (!nat_plain(x, size, write)) return 0;
        if ((x & ~0xfffu) == ((a + n - 1) & ~0xfffu)) return 1;
    }
}

static inline void nat_log_w(uint32_t a, uint32_t v, uint8_t size) {
    if (nat_nlog < NAT_LOG) { nat_log[nat_nlog].a = a; nat_log[nat_nlog].v = v; nat_log[nat_nlog].size = size; }
    nat_nlog++;
}

static void nat_flags_sub(NatOut *o, uint32_t a, uint32_t b, uint32_t cin) {      // flags of a - b - !cin (cmp, sbcs)
    uint32_t nb = ~b, r = a + nb + cin;
    o->c = cin ? r <= a : r < a;
    o->v = (~(a ^ nb) & (a ^ r)) >> 31;
    o->n = r >> 31; o->z = r == 0;
}

// A halfword copy loop at its head: ldrh t, [s], #2; strh t, [d], #2; adds c, c, #2; cmp c, l; blo head.
// Runs as many rounds as fit in `budget` (all of them, or stops at the head): 5 cycles a round.
static int nat_loop16(const Native *f, NatOut *o, uint32_t budget) {
    uint32_t s = o->r[f->src], d = o->r[f->dst], c = o->r[f->cnt], l = o->r[f->lim];
    if (c >= l || ((l - c) & 1)) return 0;
    uint32_t rounds = (l - c) / 2, fit = budget / 5;
    if (rounds > fit) rounds = fit;
    if (!rounds) return 0;
    if (!nat_range(s, 2 * rounds, 2, 0) || !nat_range(d, 2 * rounds, 2, 1)) return 0;
    if (s < d + 2 * rounds && d < s + 2 * rounds) return 0;      // overlapping: the program's code
    uint32_t t = o->r[f->tmp];
    o->cp_src = s; o->cp_dst = d; o->cp_n = rounds; o->cp_size = 2;
    t = rd16(s + 2 * (rounds - 1)); s += 2 * rounds; d += 2 * rounds;
    c += 2 * rounds;
    o->r[f->src] = s; o->r[f->dst] = d; o->r[f->cnt] = c; o->r[f->tmp] = t;
    nat_flags_sub(o, c, l, 1);
    o->r[15] = c < l ? f->pc : f->exit;
    o->k = 5 * rounds;
    return 1;
}

// The word copy routine (0x10045F98): push {r4, lr}; r3 = 0; while (r3 < r2 >> 2) { r4 = src[r3]; dst[r3] = r4; r3++ };
// pop {r4, pc}. Copies r2 / 4 words from r1 to r0.
static int nat_wordcopy(const Native *f, NatOut *o, uint32_t budget) {
    (void)f;
    uint32_t n = o->r[2] >> 2, lr = o->r[14], sp = o->r[13];
    if (!(lr & 1) || (lr & 0xF0000000u) == 0xF0000000u) return 0;
    if ((uint64_t)6 + 5 * (uint64_t)n > budget) return 0;
    if (!nat_range(sp - 8, 8, 4, 1) || !nat_range(o->r[1], 4 * n, 4, 0) || !nat_range(o->r[0], 4 * n, 4, 1)) return 0;
    uint32_t s = o->r[1], d = o->r[0];
    if (n && ((s < d + 4 * n && d < s + 4 * n) || (sp - 8 < d + 4 * n && d < sp) || (sp - 8 < s + 4 * n && s < sp))) return 0;
    nat_log_w(sp - 8, o->r[4], 4); nat_log_w(sp - 4, lr, 4);
    o->cp_src = o->r[1]; o->cp_dst = o->r[0]; o->cp_n = n; o->cp_size = 4;
    o->r[3] = n;
    nat_flags_sub(o, n, n, 1);
    o->r[15] = lr & ~1u;
    o->k = 6 + 5 * n;
    return 1;
}

static uint32_t clz32(uint32_t x) { uint32_t n = 0; if (!x) return 32; while (!(x & 0x80000000u)) { x <<= 1; n++; } return n; }
static uint32_t lsl_r(uint32_t x, uint32_t s) { s &= 0xff; return s >= 32 ? 0 : x << s; }
static uint32_t lsr_r(uint32_t x, uint32_t s) { s &= 0xff; return s >= 32 ? 0 : x >> s; }

// The unsigned 64-bit division (0x729E, __aeabi_uldivmod): r1:r0 / r3:r2 -> quotient r1:r0, remainder r3:r2. A line by line
// transcription of the program's code (its estimate-and-correct loop), counting its instructions.
static int nat_uldivmod(const Native *f, NatOut *o, uint32_t budget) {
    (void)f;
    uint32_t r0 = o->r[0], r1 = o->r[1], r2 = o->r[2], r3 = o->r[3], r4 = o->r[4], r5 = o->r[5], r6 = o->r[6], r7 = o->r[7];
    uint32_t r8 = o->r[8], sb = o->r[9], fp = o->r[11], ip, lr = o->r[14], sp = o->r[13], k = 0;
    if (!(r2 | r3)) return 0;                                   // division by zero: the program's own way
    if (!(lr & 1) || (lr & 0xF0000000u) == 0xF0000000u) return 0;
    if (!nat_range(sp - 32, 32, 4, 1)) return 0;
    uint32_t save[8] = {o->r[4], o->r[5], o->r[6], o->r[7], o->r[8], o->r[9], o->r[11], lr};
    k += 3;                                                     // orrs.w; beq (not taken); push.w
    r6 = 0; k += 3;                                             // mov.w r6; cmp r3, #0; itttt ne
    int ne = r3 != 0;
    if (ne) { r5 = clz32(r3); r4 = lsl_r(r3, r5); r6 = lsr_r(r4, r5); r6 ^= r3; }
    k += 4 + 1;                                                 // the four, itee ne
    if (ne) r6 |= r2; else { r5 = clz32(r2); r4 = lsl_r(r2, r5); }
    k += 3;
    r5 = 0x20 - r5; k += 2;                                     // rsb.w; ittt ne
    if (ne) { ip = lsr_r(r2, r5); r4 |= ip; r5 += 0x20; }
    k += 3;
    ip = r6 | (r4 << 16); k += 1;                               // orrs.w ip, r6, r4, lsl #16
    r4 >>= 16; k += 2;                                          // lsr.w; it ne
    if (ip) r4 += 1;
    k += 1;
    r8 = 0; sb = 0; k += 2;
    NatOut fl;
    for (;;) {
        nat_flags_sub(&fl, r0, r2, 1);                          // cmp r0, r2
        uint32_t c1 = fl.c;
        ip = r1 - r3 - !c1;
        nat_flags_sub(&fl, r1, r3, c1);                         // sbcs.w ip, r1, r3
        k += 3;                                                 // cmp, sbcs, blo
        if (!fl.c) break;
        if (k > budget) return 0;
        k += 2;                                                 // cmp r1, #0; ittee ne
        int ne1 = r1 != 0;
        if (ne1) { r7 = clz32(r1); r6 = lsl_r(r1, r7); } else { r7 = clz32(r0); r6 = lsl_r(r0, r7); }
        k += 4;
        r7 = 0x20 - r7; k += 2;                                 // rsb.w; ittt ne
        if (ne1) { ip = lsr_r(r0, r7); r6 |= ip; r7 += 0x20; }
        k += 3;
        if (!r4) return 0;                                      // (cannot happen: r4 >= 0x8000)
        ip = r6 / r4; k += 1;                                   // udiv
        r7 -= r5; k += 1;
        uint32_t r7s = r7 - 0x10; int mi = (int32_t)r7s < 0;    // subs r7, #0x10
        uint32_t vsub = ((r7 ^ 0x10) & (r7 ^ r7s)) >> 31;
        r7 = r7s; k += 1;
        fp = r7 & 0x1f; r6 = 0x20 - fp; fp = lsl_r(ip, fp); r6 = lsr_r(ip, r6); k += 4;
        k += 1;                                                 // itt mi
        if (mi) { fp = r6; r6 = 0; }
        k += 2;
        (void)vsub;
        k += 2;                                                 // cmp r7, #0x20; itt ge
        if ((int32_t)r7 >= 0x20) { r6 = fp; fp = 0; }
        k += 2;
        ip = fp | r6; k += 2;                                   // orrs.w; it eq
        if (!ip) fp = 1;
        k += 1;
        uint32_t sb0 = sb; sb = sb + fp; uint32_t cA = sb < sb0; k += 1;      // adds.w sb, sb, fp
        uint64_t m = (uint64_t)fp * r2; r7 = (uint32_t)m; ip = (uint32_t)(m >> 32); k += 1;   // umull r7, ip, fp, r2
        r8 = r8 + r6 + cA; k += 1;                              // adc.w r8, r8, r6
        uint32_t r0o = r0; r0 = r0 - r7; uint32_t cB = r0o >= r7; k += 1;     // subs r0, r0, r7
        ip = r6 * r2 + ip; k += 1;                              // mla
        ip = fp * r3 + ip; k += 1;                              // mla
        r1 = r1 - ip - !cB; k += 2;                             // sbcs.w r1, r1, ip; b
    }
    // exit: mov r3, r1; mov r2, r0; mov r1, r8; mov r0, sb; pop.w {r4..fp, pc}
    k += 5;
    if (k > budget) return 0;
    for (int i = 0; i < 8; i++) nat_log_w(sp - 32 + 4 * i, save[i], 4);
    o->r[3] = r1; o->r[2] = r0; o->r[1] = r8; o->r[0] = sb; o->r[12] = ip;
    o->n = fl.n; o->z = fl.z; o->c = fl.c; o->v = fl.v;
    // r4..r11 come back from the stack: unchanged
    (void)r4; (void)r5; (void)r6; (void)r7; (void)fp;
    o->r[15] = lr & ~1u;
    o->k = k;
    return 1;
}

// The scaler's stop routine (0x1006C158) waiting for channel 7, at its loop head 0x1006C16E: r4 counts up to r6 (2^24); a
// round calls 0x1006DC58(7) (push {r4, lr}; 0x1007175C gives the channel's address; ldr of +8; and #1; pop) and goes round
// while bit 0 of 0x40026118 is set: 21 instructions. Nothing between two events changes that register (only the program
// writes it, and this loop does not), so the rounds that fit before the next event are done at once. The program's code
// runs the round in which the bit is clear or the count runs out.
// Since the filter of special pcs is asked only where control arrives otherwise than in order, 0x1006C16E (reached in
// order from the bhs at 0x1006C16C) is asked only at the start of a run slice; the same rounds are therefore also done
// from 0x1006C168 (src = 1), where the bne at 0x1006C176 arrives: adds r4; cmp r4, r6; bhs; then the round's body. Same
// count of rounds (each needs r4 + 1 below r6), 21 instructions each; it ends at 0x1006C168 with the flags of cmp r0, #0.
static inline __attribute__((always_inline)) int nat_scaler_wait_r(const NatRom *NR, const Native *f, NatOut *o, uint32_t budget) {
    uint32_t r4 = o->r[4], r6 = o->r[6], sp = o->r[13];
    if (r4 >= r6) return 0;
    uint32_t k = r6 - r4 - 1, fit = budget / 21;
    if (k > fit) k = fit;
    if (budget == 0xffffffffu && k) k = 1;                     // ARM_NATIVE_VERIFY: one round, compared at the loop head
    if (!k || !nat_range(sp - 8, 8, 4, 1)) return 0;
    if (!(rd32(0x40026118u) & 1)) return 0;
    o->r[0] = 1; o->r[1] = 7; o->r[4] = r4 + k; o->r[14] = NR->sw_lr;
    if (f->src) {                                               // from 0x1006C168: the push saw the incremented count
        nat_log_w(sp - 8, r4 + k, 4); nat_log_w(sp - 4, NR->sw_ret, 4);
        nat_flags_sub(o, 1, 0, 1);                              // cmp r0, #0 (r0 = 1)
    } else {
        nat_log_w(sp - 8, r4 + k - 1, 4); nat_log_w(sp - 4, NR->sw_ret, 4);
        nat_flags_sub(o, r4 + k, r6, 1);                        // cmp r4, r6
    }
    o->r[15] = f->pc;
    o->k = 21 * k;
    o->reads = k;                                               // hardware reads the rounds make (one done above)
    return 1;
}
static int nat_scaler_wait(const Native *f, NatOut *o, uint32_t budget) { return nat_scaler_wait_r(&NR_PARTY, f, o, budget); }
static int nat_scaler_wait3(const Native *f, NatOut *o, uint32_t budget) { return nat_scaler_wait_r(&NR_V3, f, o, budget); }

// The camera view's masked word copy in 0x1004E84A, at its head 0x1004E9DC: ldr r2, [r4, #0xc]; ldr.w r2, [r2, r0, lsl #2];
// ands r2, r3; str.w r2, [r1, r0, lsl #2]; adds r0, #1; cmp r0, r6; blt head. 7 cycles a round; the rounds that fit, or all.
static int nat_maskcopy(const Native *f, NatOut *o, uint32_t budget) {
    uint32_t i = o->r[0], lim = o->r[6], dst = o->r[1], mask = o->r[3], sbase, rounds, fit = budget / 7;
    if ((int32_t)i < 0 || (int32_t)i >= (int32_t)lim) return 0;
    rounds = lim - i;
    if (rounds > fit) rounds = fit;
    if (!rounds || !nat_range(o->r[4] + 0xc, 4, 4, 0)) return 0;
    sbase = rd32(o->r[4] + 0xc);
    uint32_t s = sbase + 4 * i, d = dst + 4 * i, nb = 4 * rounds;
    if (!nat_range(s, nb, 4, 0) || !nat_range(d, nb, 4, 1)) return 0;
    if ((s < d + nb && d < s + nb) || (o->r[4] + 0xc < d + nb && d < o->r[4] + 0x10)) return 0;      // overlaps: the code
    uint32_t last = rd32(s + nb - 4) & mask;
    o->cp_src = s; o->cp_dst = d; o->cp_n = rounds; o->cp_size = 4; o->cp_and = mask;
    o->r[0] = i + rounds; o->r[2] = last;
    nat_flags_sub(o, i + rounds, lim, 1);                   // cmp r0, r6
    o->r[15] = (int32_t)(i + rounds) < (int32_t)lim ? f->pc : f->exit;
    o->k = 7 * rounds;
    return 1;
}

// The C library's start-up fill (scatter-load), at 0x1B8: subs r5, #1; it pl; strbpl ip, [r1], #1; bpl 0x1B8. r5 + 1 rounds of
// 4 cycles (the last one's store skipped by the IT), or the rounds that fit, each storing a byte of ip.
static int nat_fill8(const Native *f, NatOut *o, uint32_t budget) {
    uint32_t c = o->r[5], dst = o->r[1], fit = budget / 4, rounds, stores;
    if ((int32_t)c < 0 || c > 0x01000000u) return 0;
    rounds = c + 1;
    if (rounds > fit) rounds = fit;
    if (!rounds) return 0;
    stores = rounds <= c ? rounds : c;
    if (stores && !nat_range(dst, stores, 1, 1)) return 0;
    o->cp_src = o->r[12] & 0xff; o->cp_dst = dst; o->cp_n = stores; o->cp_size = 1; o->cp_fill = 1;
    o->r[5] = c - rounds; o->r[1] = dst + stores;
    nat_flags_sub(o, c - rounds + 1, 1, 1);                 // the last subs
    o->r[15] = rounds <= c ? f->pc : f->exit;
    o->k = 4 * rounds;
    return 1;
}

// The double division (0xA514, __aeabi_ddiv: r1:r0 / r3:r2): a reciprocal from a table and two refinements, transcribed
// line by line for normal operands (no zero, denormal, infinity or NaN) and a result that needs no over- or underflow
// handling; everything else is the code's own way. Leaves every register, the flags, the stack words and the instruction
// count as the code does.
static inline __attribute__((always_inline)) int nat_ddiv_r(const NatRom *NR, const Native *f, NatOut *o, uint32_t budget) {
    (void)f;
    uint32_t r0 = o->r[0], r1 = o->r[1], r2 = o->r[2], r3 = o->r[3], r4, r5, r6, r7, r8, ip, lr = o->r[14], k = 0, c, z, n, v;
    uint32_t sp = o->r[13], ret = o->r[14];
    uint64_t m;
    if (!(ret & 1) || (ret & 0xF0000000u) == 0xF0000000u) return 0;
    if (!nat_range(sp - 24, 24, 4, 1)) return 0;
    k += 2;                                                 // push.w {r6, r7, r8, lr}; push {r4, r5}
    ip = 0x07ff0000u; k++;
    r4 = ip & ~(r1 >> 4); k += 2;                           // bics.w; it ne
    if (r4) r4 = ip & ~(r3 >> 4);
    k += 2;                                                 // bicsne.w; beq.w
    if (!r4) return 0;                                      // an infinity or NaN
    r5 = r1 ^ r3; k++;
    r4 = ip & (r1 >> 4); z = r4 == 0; k++;                  // ands.w
    r4 |= r5 >> 31; k += 2;                                 // orr.w; it ne
    if (!z) { r5 = ip & (r3 >> 4); z = r5 == 0; }
    k += 2;                                                 // andsne.w; beq.w
    if (z) return 0;                                        // a zero or denormal
    r4 -= r5; r5 = 0x80000000u;
    r1 = r5 | r1 << 11; r3 = r5 | r3 << 11; r1 |= r0 >> 21; r3 |= r2 >> 21;
    r4 += 0x3fc0000u; k += 7;                               // sub.w; mov.w; orr.w x 4; add.w
    z = r1 == r3; k++;                                      // cmp r1, r3
    r4 += 0x20000u; r0 <<= 11; r2 <<= 11; k += 4;           // add.w; lsl.w; lsl.w; it eq
    if (z) z = r0 == r2;
    k += 2;                                                 // cmpeq; beq.w
    if (z) {                                                // equal mantissas
        r5 = 0x100000u; r7 = 0; r6 = 0; r8 = 0; k += 5;
    } else {
        r5 = r3 >> 24; k += 2;                              // lsr.w; addw r6, pc
        if (!nat_range(NR->ddiv_tab + r5, 1, 1, 0)) return 0;
        r6 = rd8(NR->ddiv_tab + r5); k++;
        r5 = r3 >> 16; r7 = r6 * r5; r7 = 0x1000000u - r7; r7 = r6 * r7; r7 >>= 15; k += 5;
        m = (uint64_t)r7 * r3; r6 = (uint32_t)m; r8 = (uint32_t)(m >> 32); k++;
        c = r6 == 0; r6 = 0 - r6; r8 = 0x10000u - r8; k += 2;
        m = (uint64_t)r7 * r6; ip = (uint32_t)m; lr = (uint32_t)(m >> 32); k += 2;     // umull; it lo
        if (!c) r8 -= 1;
        k++;
        r6 = r7 * r8 + lr; lr = 0; k += 2;
        m = (uint64_t)r6 * r2; r8 = (uint32_t)m; ip = (uint32_t)(m >> 32); k++;
        m = ((uint64_t)lr << 32 | ip) + (uint64_t)r6 * r3; ip = (uint32_t)m; lr = (uint32_t)(m >> 32); k++;
        c = ip == 0; ip = 0 - ip; lr = 0x80000000u - lr; k += 3;                       // rsbs.w; rsb.w; it lo
        if (!c) lr -= 1;
        k++;
        m = (uint64_t)r6 * ip; r5 = (uint32_t)m; r8 = (uint32_t)(m >> 32); r7 = 0; r5 = 0; k += 3;
        m = ((uint64_t)r7 << 32 | r8) + (uint64_t)r6 * lr; r8 = (uint32_t)m; r7 = (uint32_t)(m >> 32); k++;
        m = (uint64_t)r1 * r8; ip = (uint32_t)m; r6 = (uint32_t)(m >> 32); k++;
        m = (uint64_t)r0 * r7; ip = (uint32_t)m; lr = (uint32_t)(m >> 32); k++;
        m = (uint64_t)r6 + lr; r6 = (uint32_t)m; c = (uint32_t)(m >> 32); k++;        // adds.w
        r5 = r5 + c; k++;                                                               // adc
        m = ((uint64_t)r5 << 32 | r6) + (uint64_t)r1 * r7; r6 = (uint32_t)m; r5 = (uint32_t)(m >> 32); k++;
        lr = r5 + 0x70000000u; v = (~(r5 ^ 0x70000000u) & (r5 ^ lr)) >> 31; k += 2;   // adds.w; ittt vc
        if (!v) { r4 -= 0x10000u; c = r6 >> 31; r6 <<= 1; r5 = r5 + r5 + c; }
        k += 3;
        m = (uint64_t)r6 + 0x80; r7 = (uint32_t)m; c = (uint32_t)(m >> 32); k++;
        r5 += c; r7 >>= 8; r6 <<= 24; r7 |= r5 << 24; r6 -= 0x6f000000u; k += 5;
        c = r6 >= 0x10000000u; z = r6 == 0x10000000u; k++;                             // cmp
        r5 >>= 8; k += 2;                                                               // lsr.w; bls
        if (!c || z) {                                                                  // the rounding needs a check
            r2 = r2 >> 11 | r3 << 21; r3 >>= 11; k += 3;
            m = (uint64_t)r7 * r2; r8 = (uint32_t)m; r6 = (uint32_t)(m >> 32); k++;
            r0 = r0 >> 11 | r1 << 21; k += 2;
            r6 = r7 * r3 + r6; k++;
            n = lr >> 31; k++;                                                          // tst.w lr, lr
            r1 >>= 11; r6 = r5 * r2 + r6; k += 3;                                       // lsr.w; mla; it pl
            if (!n) r6 -= r0 << 20;
            k++;
            r6 -= r0 << 20; k++;                                                        // subs.w
            lr = r2 >> 1 | r3 << 31; k += 2;
            m = (uint64_t)r8 + lr; lr = (uint32_t)m; c = (uint32_t)(m >> 32); k++;
            m = (uint64_t)r6 + (r3 >> 1) + c; lr = (uint32_t)m; k += 2;                 // adcs.w; bpl
            if (lr >> 31) {
                m = (uint64_t)r8 + r2; r8 = (uint32_t)m; c = (uint32_t)(m >> 32);
                m = (uint64_t)r6 + r3 + c; r6 = (uint32_t)m;
                m = (uint64_t)r7 + 1; r7 = (uint32_t)m; c = (uint32_t)(m >> 32);
                r5 += c; k += 5;
            }
        }
    }
    r0 = r7; ip = r4 & ~1u; r1 = r5 + (r4 << 31); k += 3;
    nat_flags_sub(o, ip, 0x7f00000u, 1); k++;               // cmp.w ip, #0x7f00000
    r1 += ip << 4; k += 2;                                  // add.w; bhi
    if (ip > 0x7f00000u) return 0;                          // over- or underflow: the code's own way
    k += 2;                                                 // pop; pop.w
    if (k > budget) return 0;
    nat_log_w(sp - 24, o->r[4], 4); nat_log_w(sp - 20, o->r[5], 4); nat_log_w(sp - 16, o->r[6], 4);
    nat_log_w(sp - 12, o->r[7], 4); nat_log_w(sp - 8, o->r[8], 4); nat_log_w(sp - 4, ret, 4);
    o->r[0] = r0; o->r[1] = r1; o->r[2] = r2; o->r[3] = r3; o->r[12] = ip; o->r[14] = lr;
    o->r[15] = ret & ~1u;
    o->k = k;
    return 1;
}
static int nat_ddiv(const Native *f, NatOut *o, uint32_t budget) { return nat_ddiv_r(&NR_PARTY, f, o, budget); }
static int nat_ddiv3(const Native *f, NatOut *o, uint32_t budget) { return nat_ddiv_r(&NR_V3, f, o, budget); }

// The camera's line interrupt (IRQ 11, vector 0x100469EF), its handler body from 0x100469EE to just before its last
// instruction (pop {r4, pc} at 0x10046A10, which the core runs: the exception return stays the core's), on the way it takes
// for 7 lines of each 8:
//   push {r4, lr}; 0x1006E82C (byte 0x300013A4 = 1); 0x1006BCF0(0x1004699B, 0), the capture driver (variables at
//   0x30001350: +0 byte = 1, +4 line count + 1, +1 buffer index; its configuration [+0x10] with +0x34 != 0 and +0x35 == 1):
//   reads 0x40025000 through 0x10071388 (bit 5, 6 or 7 for index 0, 1, 2: it must be 0) and returns 0 when the new count
//   is not a multiple of 8; then, if the byte at 0x30000720 is set, 0x100469DE -> 0x1004FC04: the scaler object at
//   [0x3000126C] (+0xC bit 0 clear: returns 0 at once) -> 0x1006C5BC (mode byte +0x26 of [object] == 2) -> 0x10072E00, which
//   finds the scaler busy (flag byte 0x30001364 set, +4 <= +0x10, nothing to feed: +8 == 0 or byte +2 set) and returns 3.
// 52, 68, 110 or 112 instructions (2 more per buffer index); one hardware access (the read). Every other way (an 8th line
// with its callback and the 0x40025004 write, the capture bit set, a frame's end, the scaler to be fed, other modes)
// declines, and so does anything unusual: the stack (76 bytes below sp) or the driver's page not plain RAM in the page
// cache, a pointer that reaches what the handler writes or the stack, an unaligned pointer, an IT block, too small a budget.
// The read goes the core's way for an address that is no memory (slow_read: the epoch step, the cycle count brought to
// where the code makes it); the capture block's registers read as stored (pix_hw.c: no effect, no time), so a decline
// after the read (the bit set) takes the epoch step and the cycle count back and the code reads it itself.
// Lean: guest structures checked once, host pointers kept, only what the code changes is written. The verify build uses
// the same code with the stores, registers and flags noted instead of made (CL_* below).
#define CL_PG 0x30001000u                         // the page with the driver's (0x350), the scaler's (0x364) variables
#ifdef ARM_NATIVE_VERIFY
#define CL_W(i, v) nat_log_w(S - 76 + 4 * (i), (v), 4)
#define CL_B(a, v) nat_log_w((a), (v), 1)
#define CL_WD(a, v) nat_log_w((a), (v), 4)
#define CL_R(i, v) (o->r[i] = (v))
#define CL_FLAGS(n_, z_, c_, v_) (o->n = (n_), o->z = (z_), o->c = (c_), o->v = (v_))
#else
#define CL_W(i, v) ST32(st + 4 * (i), (v))
#define CL_B(a, v) (pg[(a) & 0xfff] = (uint8_t)(v))
#define CL_WD(a, v) ST32(pg + ((a) & 0xfff), (v))
#define CL_R(i, v) (cpu.r[i] = (v))
#define CL_FLAGS(n_, z_, c_, v_) (cpu.n = (uint32_t)(n_) << 31, cpu.z = !(z_), cpu.c = (c_), cpu.v = (v_))
#endif
#ifdef ARM_PAGED_MEM
// Plain RAM the core would write directly, or memory it would read directly (n bytes in one page), or 0. A hit in the
// page cache is a compare; a miss looks the page up once (that only fills the cache).
__attribute__((noinline)) static uint8_t *nat_page_miss(uint32_t a, uint32_t n, int write) {
    int k, ar;
    page_of(a, &k, &ar);
    return write ? wptr_fast(a, n) : ptr(a, n);
}
static inline __attribute__((always_inline)) uint8_t *nat_wp(uint32_t a, uint32_t n) {
    uint8_t *p = wptr_fast(a, n);
    return __builtin_expect(p != 0, 1) ? p : nat_page_miss(a, n, 1);
}
static inline __attribute__((always_inline)) const uint8_t *nat_rp(uint32_t a, uint32_t n) {
    const uint8_t *p = ptr(a, n);
    return __builtin_expect(p != 0, 1) ? p : nat_page_miss(a, n, 0);
}
// 1 = [a, a + n) reaches the stack the handler writes (76 bytes below s) or a byte the handler stores before it reads a
static inline __attribute__((always_inline)) int cl_clash(const NatRom *NR, uint32_t a, uint32_t n, uint32_t s) {
    uint64_t lo = a, hi = (uint64_t)a + n;
    return (lo < s && hi > (uint64_t)s - 76) || (lo < NR->cl_drv + 8 && hi > NR->cl_drv) || (lo <= NR->cl_flag && hi > NR->cl_flag);
}
#endif
// Per ROM (NatRom): the byte, the driver's variables (cl_drv: +0, +1, +4, +0x10) and the flag byte (both in CL_PG's page),
// the return addresses of the way with the byte clear (kind 0); kinds 1 and 2 (the byte set) are the Party's (cl_kinds).
static inline __attribute__((always_inline)) uint32_t nat_camline_r(const NatRom *NR, NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    const uint32_t D = NR->cl_drv & 0xfffu;
    uint32_t S = cpu.r[13];
    if (cpu.itstate || (S & 3) || ((S - 76) >> 12 != (S - 1) >> 12)) return 0;
    if (((S - 1) >> 12) == (CL_PG >> 12) || ((S - 1) >> 12) == (NR->cl_byte >> 12)) return 0;
    uint8_t *st = nat_wp(S - 76, 76), *pg = nat_wp(CL_PG, 4096);
    const uint8_t *bp = nat_rp(NR->cl_byte, 1);
    if (!st || !pg || !bp) return 0;
    uint32_t cnt = LD32(pg + D + 4) + 1, cfg = LD32(pg + D + 0x10), idx = pg[D + 1];
    if (idx > 2 || !(cnt & 7)) return 0;
    const uint8_t *cp = nat_rp(cfg + 0x34, 2);
    if (!cp || cl_clash(NR, cfg + 0x34, 2, S) || !cp[0] || cp[1] != 1) return 0;
    uint32_t r4 = cpu.r[4], k, kind;                    // kind: 0 = byte 0x30000720 clear, 1 = object +0xC bit 0 clear, 2 = busy
    uint32_t P = 0, P0 = 0, f4 = 0, f10 = 0, pc_ = 0;
    if (!*bp) { kind = 0; k = 52; }
    else {
        if (!NR->cl_kinds) return 0;
        P = LD32(pg + 0x26c);
        if (!P || (P & 3)) return 0;
        const uint8_t *pp = nat_rp(P, 16);
        if (!pp || cl_clash(NR, P, 16, S)) return 0;
        pc_ = pp[0xc];
        if (!(pc_ & 1)) { kind = 1; k = 68; }
        else {
            P0 = LD32(pp);
            const uint8_t *q = nat_rp(P0 + 0x26, 1);
            if (!q || cl_clash(NR, P0 + 0x26, 1, S) || *q != 2) return 0;
            f4 = LD32(pg + 0x368); f10 = LD32(pg + 0x374);
            if (f4 > f10 || !pg[0x364]) return 0;
            if (!LD32(pg + 0x36c)) k = 110;
            else if (pg[0x366]) k = 112;
            else return 0;
            kind = 2;
        }
    }
    k += 2 * idx;
    if (k > budget || ptr(0x40025000u, 4)) return 0;
    uint64_t cyc0 = cpu.cycles;
#ifndef ARM_NATIVE_VERIFY
    uint32_t left0 = left;
    left = budget - (30 + 2 * idx);                     // where the code's ldr r0, [r1] is
#endif
    uint32_t cap = slow_read(0x40025000u, 4);
    if ((cap >> (5 + idx)) & 1) {                       // the code's other way: as if this read had not been made (it
        cpu.epoch--; cpu.cycles = cyc0;                 // only reads a stored register), the code makes it itself
#ifndef ARM_NATIVE_VERIFY
        left = left0;
#endif
        return 0;
    }
    // the stores: 0x1006E82C's flag, the driver's busy byte and line count, the stack words that stay
    CL_B(NR->cl_flag, 1); CL_B(NR->cl_drv, 1); CL_WD(NR->cl_drv + 4, cnt);
    uint32_t lr = cpu.r[14];
    if (kind == 2) {                                    // 0x10072E00's push.w {r0-r11, lr} at S-76, under the others
        CL_W(0, P0); CL_W(1, 0x1004fba9u); CL_W(2, 0x1004fbbdu); CL_W(3, 0);
        for (int j = 4; j < 12; j++) CL_W(j, cpu.r[j]);
        CL_W(12, 0x1004fc25u);
    }
    if (kind) {                                         // 0x1006BCF0's push.w {r1-r9, lr} at S-48, where kind 2 leaves it
        if (kind == 1) { CL_W(7, 0); CL_W(8, cpu.r[2]); CL_W(9, cpu.r[3]); CL_W(10, r4); CL_W(11, cpu.r[5]); CL_W(12, cpu.r[6]); }
        CL_W(13, r4); CL_W(14, 0x100469e5u); CL_W(15, r4); CL_W(16, 0x10046a11u);       // 0x1004FC04's, 0x100469DE's pushes
    } else {
        CL_W(7, 0); CL_W(8, cpu.r[2]); CL_W(9, cpu.r[3]); CL_W(10, r4); CL_W(11, cpu.r[5]); CL_W(12, cpu.r[6]);
        CL_W(13, cpu.r[7]); CL_W(14, cpu.r[8]); CL_W(15, cpu.r[9]); CL_W(16, NR->cl_r_bcf0);
    }
    CL_W(17, r4); CL_W(18, lr);                          // the handler's push {r4, lr}
    // the registers at 0x10046A10 (r4..r12 as they came)
    CL_R(0, 0);
    if (kind == 2) {
        CL_R(1, f4); CL_R(2, 0x1004fbbdu); CL_R(3, 0); CL_R(14, 0x1004fc25u);
        uint32_t d = f4 - f10;
        CL_FLAGS(0, 1, f4 >= f10, ((f4 ^ f10) & (f4 ^ d)) >> 31);      // cmp r1, r0 (0x10072F68), then two movs r0, #0
    } else {
        CL_R(1, 0); CL_R(14, kind ? 0x100469e5u : NR->cl_r_bd22);        // the last bl's (0x100469E0, 0x1006BD22)
        if (kind) CL_FLAGS(0, 1, (pc_ >> 1) & 1, 0);       // lsls r1, r1, #0x1f (0x1004FC10), movs r0, #0
        else CL_FLAGS(0, 1, 1, 0);                          // cmp r0, #0 (0x10046A08)
    }
    CL_R(13, S - 8); CL_R(15, NR->cl_pop);
#ifdef ARM_NATIVE_VERIFY
    o->reads = 1; o->k = k;
#endif
    return k;
#else
    (void)budget;
    return 0;
#endif
}
__attribute__((noinline)) static uint32_t nat_camline(NatOut *o, uint32_t budget) { return nat_camline_r(&NR_PARTY, o, budget); }
__attribute__((noinline)) static uint32_t nat_camline3(NatOut *o, uint32_t budget) { return nat_camline_r(&NR_V3, o, budget); }

// Lean natives write through these: in the machine's build straight into memory (p: the host address of guest a, checked
// before) and the CPU, in the verify build into the native's log and NatOut (then compared with what the code leaves).
#ifdef ARM_NATIVE_VERIFY
#define NL_ST32(p, a, v) nat_log_w((a), (v), 4)
#define NL_R(i, v) (o->r[i] = (v))
#define NL_NZ(res) (o->n = (uint32_t)(res) >> 31, o->z = (res) == 0)
#define NL_CV(c_, v_) (o->c = (c_), o->v = (v_))
#else
#define NL_ST32(p, a, v) ST32((p), (v))
#define NL_R(i, v) (cpu.r[i] = (v))
#define NL_NZ(res) (cpu.n = cpu.z = (res))               // as the interpreter keeps them (the result, twice)
#define NL_CV(c_, v_) (cpu.c = (c_), cpu.v = (v_))
#endif
// [a, a + n) and [b, b + m) meet (n, m > 0; neither wraps past 0xFFFFFFFF: both lie in one page)
static inline __attribute__((unused)) int nat_ovl(uint32_t a, uint32_t n, uint32_t b, uint32_t m) {
    return a - b < m || b - a < n;
}

// FreeRTOS in this firmware: its variables at 0x300012E4 (+0 the running task's TCB, +0xC the tick count, +0x10 the top
// ready priority, +0x1C yield pending, +0x28 the next unblock time, +0x30 scheduler suspended), the ready lists at
// 0x3000E978 (20 bytes a priority: count, index, end marker at +8), a TCB's top of stack at +0, priority +0x2C, stack +0x30.
#define RTOS_VARS 0x300012e4u
#define RTOS_READY 0x3000e978u

// vTaskSwitchContext (0x5FDA), the common way: the scheduler running, no stack overflow found, a ready task at or below
// the top priority. Picks the next task of the highest non-empty ready list (round robin through its index) as the code
// does, with its stores, registers, flags and instruction count (33, 6 more per empty list passed, 2 when the index wraps).
// Lean (host pointers, each structure checked once); declines besides: the two stack words unaligned, across a page or on
// the variables' or the ready lists' page, a top priority above 80 (its list past the lists' page), a TCB or list item
// that reaches what the code writes before it reads it.
__attribute__((noinline)) static uint32_t nat_taskswitch(NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t sp = cpu.r[13], lr = cpu.r[14], k = 33;
    if (cpu.itstate || !(lr & 1) || (lr & 0xF0000000u) == 0xF0000000u || (sp & 3)) return 0;
    if ((sp - 8) >> 12 != (sp - 1) >> 12 || (sp - 1) >> 12 == RTOS_VARS >> 12 || (sp - 1) >> 12 == RTOS_READY >> 12) return 0;
    uint8_t *st = nat_wp(sp - 8, 8), *vb = nat_wp(RTOS_VARS, 0x34);
    if (!st || !vb || LD32(vb + 0x30)) return 0;
    uint32_t tcb = LD32(vb), pri = LD32(vb + 0x10);
    const uint8_t *tp = nat_rp(tcb, 0x34);              // read after the push and the yield store
    if (!tp || nat_ovl(tcb, 0x34, sp - 8, 8) || nat_ovl(tcb, 0x34, RTOS_VARS + 0x1c, 4) || LD32(tp) <= LD32(tp + 0x30)) return 0;
    if (pri > 80) return 0;
    uint8_t *rp = nat_wp(RTOS_READY, 20 * (pri + 1));
    if (!rp) return 0;
    while (!LD32(rp + 20 * pri)) { if (!pri) return 0; pri--; k += 6; }
    uint8_t *lp = rp + 20 * pri;
    uint32_t list = RTOS_READY + 20 * pri, end = list + 8, idx = LD32(lp + 4);
    const uint8_t *ip = nat_rp(idx + 4, 4);
    if (!ip || nat_ovl(idx + 4, 4, sp - 8, 8) || nat_ovl(idx + 4, 4, RTOS_VARS + 0x1c, 4)) return 0;
    uint32_t first = LD32(ip), it = first;
    if (first == end) { it = LD32(lp + 12); k += 2; }   // the index went round: one more step (list + 4 stored twice)
    const uint8_t *qp = nat_rp(it + 0xc, 4);
    if (!qp || nat_ovl(it + 0xc, 4, sp - 8, 8) || nat_ovl(it + 0xc, 4, RTOS_VARS + 0x1c, 4) || nat_ovl(it + 0xc, 4, list + 4, 4))
        return 0;
    if (k > budget) return 0;
    uint32_t owner = LD32(qp), d = first - end;
    NL_ST32(st, sp - 8, cpu.r[4]); NL_ST32(st + 4, sp - 4, lr);
    NL_ST32(vb + 0x1c, RTOS_VARS + 0x1c, 0);
    NL_ST32(lp + 4, list + 4, it);
    NL_ST32(vb, RTOS_VARS, owner); NL_ST32(vb + 0x10, RTOS_VARS + 0x10, pri);
    NL_NZ(d); NL_CV(first >= end, ((first ^ end) & (first ^ d)) >> 31);      // cmp r2, r4
    NL_R(0, pri); NL_R(1, owner); NL_R(2, it); NL_R(3, RTOS_VARS); NL_R(15, lr & ~1u);
#ifdef ARM_NATIVE_VERIFY
    o->k = k;
#endif
    return k;
#else
    (void)budget;
    return 0;
#endif
}
// nat_taskswitch for the earlier Pix (v3): the same code with that firmware's addresses (NR_V3); the Party's is the one
// above, left as it was so that its machine code stays the same.
static inline __attribute__((always_inline)) uint32_t nat_taskswitch_r(const NatRom *NR, NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t sp = cpu.r[13], lr = cpu.r[14], k = 33;
    if (cpu.itstate || !(lr & 1) || (lr & 0xF0000000u) == 0xF0000000u || (sp & 3)) return 0;
    if ((sp - 8) >> 12 != (sp - 1) >> 12 || (sp - 1) >> 12 == (NR->rtos_vars) >> 12 || (sp - 1) >> 12 == (NR->rtos_ready) >> 12) return 0;
    uint8_t *st = nat_wp(sp - 8, 8), *vb = nat_wp((NR->rtos_vars), 0x34);
    if (!st || !vb || LD32(vb + 0x30)) return 0;
    uint32_t tcb = LD32(vb), pri = LD32(vb + 0x10);
    const uint8_t *tp = nat_rp(tcb, 0x34);              // read after the push and the yield store
    if (!tp || nat_ovl(tcb, 0x34, sp - 8, 8) || nat_ovl(tcb, 0x34, (NR->rtos_vars) + 0x1c, 4) || LD32(tp) <= LD32(tp + 0x30)) return 0;
    if (pri > 80) return 0;
    uint8_t *rp = nat_wp((NR->rtos_ready), 20 * (pri + 1));
    if (!rp) return 0;
    while (!LD32(rp + 20 * pri)) { if (!pri) return 0; pri--; k += 6; }
    uint8_t *lp = rp + 20 * pri;
    uint32_t list = (NR->rtos_ready) + 20 * pri, end = list + 8, idx = LD32(lp + 4);
    const uint8_t *ip = nat_rp(idx + 4, 4);
    if (!ip || nat_ovl(idx + 4, 4, sp - 8, 8) || nat_ovl(idx + 4, 4, (NR->rtos_vars) + 0x1c, 4)) return 0;
    uint32_t first = LD32(ip), it = first;
    if (first == end) { it = LD32(lp + 12); k += 2; }   // the index went round: one more step (list + 4 stored twice)
    const uint8_t *qp = nat_rp(it + 0xc, 4);
    if (!qp || nat_ovl(it + 0xc, 4, sp - 8, 8) || nat_ovl(it + 0xc, 4, (NR->rtos_vars) + 0x1c, 4) || nat_ovl(it + 0xc, 4, list + 4, 4))
        return 0;
    if (k > budget) return 0;
    uint32_t owner = LD32(qp), d = first - end;
    NL_ST32(st, sp - 8, cpu.r[4]); NL_ST32(st + 4, sp - 4, lr);
    NL_ST32(vb + 0x1c, (NR->rtos_vars) + 0x1c, 0);
    NL_ST32(lp + 4, list + 4, it);
    NL_ST32(vb, (NR->rtos_vars), owner); NL_ST32(vb + 0x10, (NR->rtos_vars) + 0x10, pri);
    NL_NZ(d); NL_CV(first >= end, ((first ^ end) & (first ^ d)) >> 31);      // cmp r2, r4
    NL_R(0, pri); NL_R(1, owner); NL_R(2, it); NL_R(3, (NR->rtos_vars)); NL_R(15, lr & ~1u);
#ifdef ARM_NATIVE_VERIFY
    o->k = k;
#endif
    return k;
#else
    (void)budget;
    return 0;
#endif
}
__attribute__((noinline)) static uint32_t nat_taskswitch3(NatOut *o, uint32_t budget) { return nat_taskswitch_r(&NR_V3, o, budget); }

// xTaskIncrementTick (0x5BA2), done as the code does it, load by load and store by store, also its unblock loop
// (0x5BFC..0x5C62 with uxListRemove 0x4D1A and vListInsertEnd 0x4CD2: the delayed list's due tasks moved to their ready
// lists) and the scheduler-suspended way (the pended-tick count). Each store is made at once, the word it replaces noted
// (host address, old word), so a decline puts them back in reverse order and leaves nothing written; loads see the stores
// before them, so lists that meet the stack, the variables or each other give what the code gives. Returns (r0) whether to
// switch. Declines: an IT block, a load or store unaligned or not plain memory (through the page cache), the tick count
// wrapping (the delayed lists' swap), more than TK_MAXW stores (3 or 4 unblocks), the budget, a popped pc that is an
// exception return or not Thumb. Instructions: 24 to 27 when nothing is due, about 55 more a task unblocked.
// The verify build makes the stores, notes the final words in its log, then puts them back.
#define TK_MAXW 48
typedef struct {
    uint8_t *p[TK_MAXW]; uint32_t old[TK_MAXW];
#ifdef ARM_NATIVE_VERIFY
    uint32_t a[TK_MAXW];
#endif
    int n, bad;
} Tk;
#ifdef ARM_PAGED_MEM
static inline __attribute__((always_inline)) uint32_t tk_ld(Tk *t, uint32_t a) {
    const uint8_t *p = (a & 3) ? 0 : nat_rp(a, 4);
    if (__builtin_expect(!p, 0)) { t->bad = 1; return 0; }
    return LD32(p);
}
static inline __attribute__((always_inline)) void tk_st(Tk *t, uint32_t a, uint32_t v) {
    uint8_t *p = (a & 3) || t->bad || t->n == TK_MAXW ? 0 : nat_wp(a, 4);
    if (__builtin_expect(!p, 0)) { t->bad = 1; return; }
    t->p[t->n] = p; t->old[t->n] = LD32(p);
#ifdef ARM_NATIVE_VERIFY
    t->a[t->n] = a;
#endif
    t->n++; ST32(p, v);
}
// uxListRemove (0x4D1A) of the item at x: 14 instructions, 16 when the list's index pointed at it
__attribute__((noinline)) static uint32_t tk_remove(Tk *t, uint32_t x, uint32_t *r1, uint32_t *r2, uint32_t *r3) {
    uint32_t l = tk_ld(t, x + 0x10), nx = tk_ld(t, x + 4), pv = tk_ld(t, x + 8), k = 14;
    tk_st(t, nx + 8, pv);
    nx = tk_ld(t, x + 4); pv = tk_ld(t, x + 8);
    tk_st(t, pv + 4, nx);
    if (tk_ld(t, l + 4) == x) { tk_st(t, l + 4, tk_ld(t, x + 8)); k += 2; }
    tk_st(t, x + 0x10, 0);
    tk_st(t, l, tk_ld(t, l) - 1);
    *r1 = l; *r2 = 0; *r3 = pv;
    return k;
}
#endif
__attribute__((noinline)) static uint32_t nat_tick(NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t sp = cpu.r[13], lr = cpu.r[14], k = 6, r0, r1 = cpu.r[1], r2 = cpu.r[2], r3 = cpu.r[3], r4, r5, r6 = 0;
    uint32_t res, c, v, pops[6];
    if (cpu.itstate) return 0;
    Tk t; t.n = 0; t.bad = 0;
    for (int i = 0; i < 5; i++) tk_st(&t, sp - 24 + 4 * i, cpu.r[4 + i]);     // push.w {r4-r8, lr}
    tk_st(&t, sp - 4, lr);
    if (tk_ld(&t, RTOS_VARS + 0x30)) {                  // scheduler suspended: ++uxPendedTicks (adds r0, r0, #1)
        r0 = tk_ld(&t, RTOS_VARS + 0x18) + 1;
        tk_st(&t, RTOS_VARS + 0x18, r0);
        k += 3; res = r0; c = r0 == 0; v = r0 == 0x80000000u;
    } else {
        k += 4;
        r5 = tk_ld(&t, RTOS_VARS + 0xc) + 1;
        tk_st(&t, RTOS_VARS + 0xc, r5);
        if (!r5 || t.bad) goto no;                      // the tick count wrapped: the delayed lists' swap is the code's
        k += 4;
        if (r5 >= tk_ld(&t, RTOS_VARS + 0x28)) for (;;) {          // 0x5BFC: the delayed list's head due?
            k += 3;
            if (!tk_ld(&t, tk_ld(&t, RTOS_VARS + 0x34))) { k += 2; tk_st(&t, RTOS_VARS + 0x28, 0xffffffffu); break; }
            k += 6;
            r4 = tk_ld(&t, tk_ld(&t, tk_ld(&t, RTOS_VARS + 0x34) + 0xc) + 0xc);
            r0 = tk_ld(&t, r4 + 4);
            if (t.bad) goto no;
            if (r5 < r0) { k += 2; tk_st(&t, RTOS_VARS + 0x28, r0); break; }
            k += 4 + tk_remove(&t, r4 + 4, &r1, &r2, &r3);           // its state item, then its event item if in a list
            lr = 0x5c33;
            if (tk_ld(&t, r4 + 0x28)) { k += 2 + tk_remove(&t, r4 + 0x18, &r1, &r2, &r3); lr = 0x5c3f; }
            k += 4;
            r0 = tk_ld(&t, r4 + 0x2c);
            if (r0 > tk_ld(&t, RTOS_VARS + 0x10)) { k += 1; tk_st(&t, RTOS_VARS + 0x10, r0); }
            uint32_t list = RTOS_READY + ((r0 + (r0 << 2)) << 2), it = r4 + 4;
            k += 4 + 12;                                // vListInsertEnd(list, it)
            r2 = tk_ld(&t, list + 4);
            tk_st(&t, it + 4, r2);
            tk_st(&t, it + 8, tk_ld(&t, r2 + 8));
            r3 = tk_ld(&t, r2 + 8);
            tk_st(&t, r3 + 4, it);
            tk_st(&t, r2 + 8, it);
            tk_st(&t, it + 0x10, list);
            tk_st(&t, list, tk_ld(&t, list) + 1);
            lr = 0x5c57;
            k += 5;
            r0 = tk_ld(&t, r4 + 0x2c);
            r1 = tk_ld(&t, tk_ld(&t, RTOS_VARS) + 0x2c);
            if (r0 >= r1) { k += 2; r6 = 1; }
            if (t.bad || k > budget) goto no;
        }
        k += 6;                                         // 0x5C18: more than one ready at the running task's priority?
        r0 = tk_ld(&t, tk_ld(&t, RTOS_VARS) + 0x2c);
        r0 = tk_ld(&t, RTOS_READY + ((r0 + (r0 << 2)) << 2));
        res = r0 - 1; c = r0 >= 1; v = ((r0 ^ 1) & (r0 ^ res)) >> 31;          // cmp r0, #1
        if (r0 > 1) { k += 2; r6 = 1; res = 1; }
    }
    k += 2;                                             // 0x5BB6: a yield pending?
    if (tk_ld(&t, RTOS_VARS + 0x1c)) { k += 1; r6 = 1; res = 1; }
    k += 2;                                             // mov r0, r6; pop.w {r4-r8, pc}
    for (int i = 0; i < 6; i++) pops[i] = tk_ld(&t, sp - 24 + 4 * i);
    if (t.bad || k > budget || !(pops[5] & 1) || (pops[5] & 0xF0000000u) == 0xF0000000u) goto no;
#ifdef ARM_NATIVE_VERIFY
    for (int i = 0; i < t.n; i++) nat_log_w(t.a[i], LD32(t.p[i]), 4);
    for (int i = t.n - 1; i >= 0; i--) ST32(t.p[i], t.old[i]);
    o->k = k;
#endif
    NL_R(0, r6); NL_R(1, r1); NL_R(2, r2); NL_R(3, r3);
    for (int i = 0; i < 5; i++) NL_R(4 + i, pops[i]);
    NL_R(14, lr); NL_R(15, pops[5] & ~1u);
    NL_NZ(res); NL_CV(c, v);
    return k;
no:
    for (int i = t.n - 1; i >= 0; i--) ST32(t.p[i], t.old[i]);
    return 0;
#else
    (void)budget;
    return 0;
#endif
}
// nat_tick for the earlier Pix (v3): the same code with that firmware's addresses (NR_V3); the Party's is the one
// above, left as it was so that its machine code stays the same.
static inline __attribute__((always_inline)) uint32_t nat_tick_r(const NatRom *NR, NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t sp = cpu.r[13], lr = cpu.r[14], k = 6, r0, r1 = cpu.r[1], r2 = cpu.r[2], r3 = cpu.r[3], r4, r5, r6 = 0;
    uint32_t res, c, v, pops[6];
    if (cpu.itstate) return 0;
    Tk t; t.n = 0; t.bad = 0;
    for (int i = 0; i < 5; i++) tk_st(&t, sp - 24 + 4 * i, cpu.r[4 + i]);     // push.w {r4-r8, lr}
    tk_st(&t, sp - 4, lr);
    if (tk_ld(&t, (NR->rtos_vars) + 0x30)) {                  // scheduler suspended: ++uxPendedTicks (adds r0, r0, #1)
        r0 = tk_ld(&t, (NR->rtos_vars) + 0x18) + 1;
        tk_st(&t, (NR->rtos_vars) + 0x18, r0);
        k += 3; res = r0; c = r0 == 0; v = r0 == 0x80000000u;
    } else {
        k += 4;
        r5 = tk_ld(&t, (NR->rtos_vars) + 0xc) + 1;
        tk_st(&t, (NR->rtos_vars) + 0xc, r5);
        if (!r5 || t.bad) goto no;                      // the tick count wrapped: the delayed lists' swap is the code's
        k += 4;
        if (r5 >= tk_ld(&t, (NR->rtos_vars) + 0x28)) for (;;) {          // 0x5BFC: the delayed list's head due?
            k += 3;
            if (!tk_ld(&t, tk_ld(&t, (NR->rtos_vars) + 0x34))) { k += 2; tk_st(&t, (NR->rtos_vars) + 0x28, 0xffffffffu); break; }
            k += 6;
            r4 = tk_ld(&t, tk_ld(&t, tk_ld(&t, (NR->rtos_vars) + 0x34) + 0xc) + 0xc);
            r0 = tk_ld(&t, r4 + 4);
            if (t.bad) goto no;
            if (r5 < r0) { k += 2; tk_st(&t, (NR->rtos_vars) + 0x28, r0); break; }
            k += 4 + tk_remove(&t, r4 + 4, &r1, &r2, &r3);           // its state item, then its event item if in a list
            lr = NR->tk_ret1;
            if (tk_ld(&t, r4 + 0x28)) { k += 2 + tk_remove(&t, r4 + 0x18, &r1, &r2, &r3); lr = NR->tk_ret2; }
            k += 4;
            r0 = tk_ld(&t, r4 + 0x2c);
            if (r0 > tk_ld(&t, (NR->rtos_vars) + 0x10)) { k += 1; tk_st(&t, (NR->rtos_vars) + 0x10, r0); }
            uint32_t list = (NR->rtos_ready) + ((r0 + (r0 << 2)) << 2), it = r4 + 4;
            k += 4 + 12;                                // vListInsertEnd(list, it)
            r2 = tk_ld(&t, list + 4);
            tk_st(&t, it + 4, r2);
            tk_st(&t, it + 8, tk_ld(&t, r2 + 8));
            r3 = tk_ld(&t, r2 + 8);
            tk_st(&t, r3 + 4, it);
            tk_st(&t, r2 + 8, it);
            tk_st(&t, it + 0x10, list);
            tk_st(&t, list, tk_ld(&t, list) + 1);
            lr = NR->tk_ret3;
            k += 5;
            r0 = tk_ld(&t, r4 + 0x2c);
            r1 = tk_ld(&t, tk_ld(&t, (NR->rtos_vars)) + 0x2c);
            if (r0 >= r1) { k += 2; r6 = 1; }
            if (t.bad || k > budget) goto no;
        }
        k += 6;                                         // 0x5C18: more than one ready at the running task's priority?
        r0 = tk_ld(&t, tk_ld(&t, (NR->rtos_vars)) + 0x2c);
        r0 = tk_ld(&t, (NR->rtos_ready) + ((r0 + (r0 << 2)) << 2));
        res = r0 - 1; c = r0 >= 1; v = ((r0 ^ 1) & (r0 ^ res)) >> 31;          // cmp r0, #1
        if (r0 > 1) { k += 2; r6 = 1; res = 1; }
    }
    k += 2;                                             // 0x5BB6: a yield pending?
    if (tk_ld(&t, (NR->rtos_vars) + 0x1c)) { k += 1; r6 = 1; res = 1; }
    k += 2;                                             // mov r0, r6; pop.w {r4-r8, pc}
    for (int i = 0; i < 6; i++) pops[i] = tk_ld(&t, sp - 24 + 4 * i);
    if (t.bad || k > budget || !(pops[5] & 1) || (pops[5] & 0xF0000000u) == 0xF0000000u) goto no;
#ifdef ARM_NATIVE_VERIFY
    for (int i = 0; i < t.n; i++) nat_log_w(t.a[i], LD32(t.p[i]), 4);
    for (int i = t.n - 1; i >= 0; i--) ST32(t.p[i], t.old[i]);
    o->k = k;
#endif
    NL_R(0, r6); NL_R(1, r1); NL_R(2, r2); NL_R(3, r3);
    for (int i = 0; i < 5; i++) NL_R(4 + i, pops[i]);
    NL_R(14, lr); NL_R(15, pops[5] & ~1u);
    NL_NZ(res); NL_CV(c, v);
    return k;
no:
    for (int i = t.n - 1; i >= 0; i--) ST32(t.p[i], t.old[i]);
    return 0;
#else
    (void)budget;
    return 0;
#endif
}
__attribute__((noinline)) static uint32_t nat_tick3(NatOut *o, uint32_t budget) { return nat_tick_r(&NR_V3, o, budget); }

// 0x1004DAD4: a gnome sort of r1 pointers at r0 by the word each points to, unsigned (push {r4-r7, lr}; i = 0; while
// (i < n - 1) { a = p[i], b = p[i + 1]; if (*a > *b) { p[i + 1] = a; p[i] = b; if (i > 0) i--; } else i++; }; pop): the room's
// sprite order, 1.3 calls a frame of about 490 instructions. Done whole from its entry on a copy of the array on the C stack
// (keys that lie in the array are read from the copy, so they see the swaps), then written back when anything moved.
// Registers and flags as at the pop: r1 = n - 1, r2 = i, r3 the last p[i + 1] loaded, the flags of the last cmp r2, r1.
// Declines: an IT block, more than SORT_MAX pointers, the array unaligned, across a page or not memory (or not writable
// when a swap is made), a key unaligned, not memory or among the pushed words, the pushed words unaligned, across a page
// or not writable, a return the core must make, the budget. 4 + 2 a round + 9, 12 or 14 a round's body + 3 instructions.
#define SORT_MAX 64
#ifdef ARM_PAGED_MEM
// the key of pointer q: from the array's copy when q lies in it; 1 = not readable or among the pushed words
__attribute__((noinline)) static int srt_key(uint32_t q, const uint32_t *a, uint32_t p0, uint32_t n, uint32_t sp, uint32_t *v) {
    if (q & 3) return 1;
    if (q - p0 < 4 * n) { *v = a[(q - p0) >> 2]; return 0; }
    const uint8_t *kp = nat_rp(q, 4);
    if (!kp || nat_ovl(q, 4, sp - 20, 20)) return 1;
    *v = LD32(kp); return 0;
}
#endif
__attribute__((noinline)) static uint32_t nat_sort(NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t sp = cpu.r[13], lr = cpu.r[14], p0 = cpu.r[0], n1 = cpu.r[1] - 1, r3 = cpu.r[3], i = 0, k = 7, moved = 0;
    uint32_t a[SORT_MAX];
    if (cpu.itstate || !(lr & 1) || (lr & 0xF0000000u) == 0xF0000000u || (sp & 3) || (p0 & 3)) return 0;
    if ((sp - 20) >> 12 != (sp - 1) >> 12) return 0;
    uint8_t *st = nat_wp(sp - 20, 20);
    if (!st) return 0;
    uint32_t n = (int32_t)n1 > 0 ? n1 + 1 : 0;           // words the loop reads
    if (n > SORT_MAX || (n && ((p0 & 0xfff) + 4 * n > 4096 || p0 + 4 * n - 1 < p0))) return 0;
    if (n) {
        const uint8_t *ap = nat_rp(p0, 4 * n);
        if (!ap || nat_ovl(p0, 4 * n, sp - 20, 20)) return 0;
        for (uint32_t j = 0; j < n; j++) a[j] = LD32(ap + 4 * j);
    }
    while ((int32_t)i < (int32_t)n1) {
        uint32_t x = a[i], y = a[i + 1], kx, ky;
        if (srt_key(x, a, p0, n, sp, &kx) || srt_key(y, a, p0, n, sp, &ky)) return 0;
        r3 = y; k += 10;
        if (kx > ky) {
            a[i + 1] = x; a[i] = y; moved = 1;
            if ((int32_t)i > 0) { i--; k += 6; } else k += 4;
        } else { i++; k += 1; }
        if (k > budget) return 0;
    }
    if (k > budget) return 0;
    uint8_t *wp = 0;
    if (moved && !(wp = nat_wp(p0, 4 * n))) return 0;
#ifdef ARM_NATIVE_VERIFY
    if (moved) for (uint32_t j = 0; j < n; j++) nat_log_w(p0 + 4 * j, a[j], 4);
    for (int j = 0; j < 4; j++) nat_log_w(sp - 20 + 4 * j, cpu.r[4 + j], 4);
    nat_log_w(sp - 4, lr, 4);
    o->k = k;
#else
    if (moved) for (uint32_t j = 0; j < n; j++) ST32(wp + 4 * j, a[j]);
    for (int j = 0; j < 4; j++) ST32(st + 4 * j, cpu.r[4 + j]);
    ST32(st + 16, lr);
#endif
    uint32_t d = i - n1;                                // cmp r2, r1
    NL_NZ(d); NL_CV(i >= n1, ((i ^ n1) & (i ^ d)) >> 31);
    NL_R(1, n1); NL_R(2, i); NL_R(3, r3); NL_R(15, lr & ~1u);
    return k;
#else
    (void)budget;
    return 0;
#endif
}

// 0x202E: a binary tree search by a 12-byte key (the game's resource table; on the egg screen 18 searches a frame of about
// 17 nodes): push {r4-r6, lr}; the key (ldm r5) is first stored into the end node's key at 0x3000E5F0 (stm), r4 = the root
// [0x3000E600]; then for each node memcmp(key, node + 8, 12) through 0x3632 (movs r2, #12; b.w 0x7838): 0 ends it, less
// goes to [node], more to [node + 4]; the result is the node, or 0 for the end node 0x3000E5E8. memcmp is the C library's:
// words compared (rev, unsigned) when key and node + 8 are both aligned, else bytes in pairs. Done whole from the entry,
// with every register, flag and stack word as the code leaves them at the pop (r1..r3 and lr from the last memcmp, its
// push {r4, lr} below), the instruction count per node from the way each memcmp went. Reads that meet the stored key
// see it (the end node's own key is the usual case); a key or pointer may run into the next page of the same area. r5 below is the key pointer (r0 at entry, mov r5, r0). Declines (nothing written): an IT block, the key unaligned, a key,
// node key or child pointer not memory in one page or meeting the pushed words, the stored key
// or the stack not plain writable RAM, more than 1024 nodes, a return the core must make, the budget.
#define TS_KEY (NR->ts_key)
#ifdef ARM_PAGED_MEM
// n bytes at a (one page) into out, the stored key's bytes from k (0: before the store); 1 = not memory, or among the
// pushed words [lo, lo + 24)
__attribute__((noinline)) static int ts_rd(uint32_t a, uint32_t n, uint8_t *out, const uint8_t *k, uint32_t lo, uint32_t tk) {
    uint32_t n1 = 4096 - (a & 0xfff);
    if (n1 > n) n1 = n;
    const uint8_t *p = nat_rp(a, n1), *p2 = n1 < n ? nat_rp(a + n1, n - n1) : 0;
    if (!p || (n1 < n && !p2) || nat_ovl(a, n, lo, 24)) return 1;
    if (n1 < n) {                                      // across two pages: one area, as an access the core makes
        int k1, a1, k2, a2;
        armmem_lookup(a & ~0xfffu, &k1, &a1); armmem_lookup((a + n1) & ~0xfffu, &k2, &a2);
        if (a1 != a2) return 1;
    }
    for (uint32_t i = 0; i < n; i++) out[i] = k && a + i - tk < 12 ? k[a + i - tk] : i < n1 ? p[i] : p2[i - n1];
    return 0;
}
#endif
static inline __attribute__((always_inline)) uint32_t nat_tsearch_r(const NatRom *NR, NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t sp = cpu.r[13], lr = cpu.r[14], r5 = cpu.r[0], k = 10, r0 = 0, r1 = 0, r2 = 0, r3 = 0, node, nodes = 0;
    uint8_t sk[12], key[12], nk[12], w[4];
    if (cpu.itstate || !(lr & 1) || (lr & 0xF0000000u) == 0xF0000000u || (sp & 3) || (r5 & 3)) return 0;
    if ((sp - 24) >> 12 != (sp - 1) >> 12) return 0;
    uint8_t *st = nat_wp(sp - 24, 24), *kw = nat_wp(TS_KEY, 12);
    if (!st || !kw || nat_ovl(TS_KEY, 12, sp - 24, 24)) return 0;
    if (ts_rd(r5, 12, sk, 0, sp - 24, TS_KEY)) return 0;       // ldm.w r5, before the stm: what the stm stores at 0x3000E5F0
    const uint8_t *K = sk;
    if (ts_rd(r5, 12, key, K, sp - 24, TS_KEY)) return 0;      // the key as memcmp reads it, after the stm (differs only when they meet)
    if (ts_rd(NR->ts_root, 4, w, K, sp - 24, TS_KEY)) return 0;
    node = LD32(w);
    for (;;) {
        uint32_t q = node + 8, mk;
        if (++nodes > 1024 || ts_rd(q, 12, nk, K, sp - 24, TS_KEY)) return 0;
        k += 5 + 4;                                    // mov, add.w, bl; movs, b.w; orr, push, lsls, bne
        if (!((r5 | q) & 3)) {                         // words
            int j = 0;
            while (j < 3 && LD32(key + 4 * j) == LD32(nk + 4 * j)) j++;
            if (j == 3) { mk = 21 + 5; r0 = 0; r1 = q + 12; r2 = 0; r3 = LD32(nk + 8); }
            else {
                uint32_t a = __builtin_bswap32(LD32(key + 4 * j)), b = __builtin_bswap32(LD32(nk + 4 * j));
                mk = 7 * (j + 1) + 6; r0 = a > b ? 1 : 0xffffffffu; r1 = b; r2 = 12 - 4 * (j + 1); r3 = LD32(nk + 4 * j);
            }
        } else {                                       // bytes, two a round
            int i = 0;
            while (i < 12 && key[i] == nk[i]) i++;
            if (i == 12) { mk = 3 + 60 + 2; r0 = r3 = 0; r1 = q + 12; r2 = 0; }
            else { mk = 3 + 10 * (i >> 1) + ((i & 1) ? 8 : 4) + 2; r0 = r3 = (uint32_t)key[i] - nk[i]; r1 = q + i + 1; r2 = 12 - 2 * (i >> 1); }
        }
        k += mk + 2;                                   // cmp r0, #0; bne
        if (!r0) break;
        uint32_t c = (int32_t)r0 >= 0 ? node + 4 : node;
        k += (int32_t)r0 >= 0 ? 2 : 3;                 // bge; ldr r4, [r4, #4] | ldr r4, [r4]; b
        if (ts_rd(c, 4, w, K, sp - 24, TS_KEY)) return 0;          // (an unaligned ldr is allowed: the core reads it byte by byte)
        node = LD32(w);
        if (k > budget) return 0;
    }
    k += 5;                                            // ldr, cmp r4, r0, beq, mov r0, r4 | movs r0, #0, pop
    if (k > budget) return 0;
    uint32_t res = node == NR->ts_end ? 0 : node, d = node - NR->ts_end;
#ifdef ARM_NATIVE_VERIFY
    for (int j = 0; j < 3; j++) nat_log_w(TS_KEY + 4 * j, LD32(sk + 4 * j), 4);
    nat_log_w(sp - 24, node, 4); nat_log_w(sp - 20, NR->ts_ret, 4);
    for (int j = 0; j < 3; j++) nat_log_w(sp - 16 + 4 * j, cpu.r[4 + j], 4);
    nat_log_w(sp - 4, lr, 4);
    o->k = k;
#else
    memcpy(kw, sk, 12);
    ST32(st, node); ST32(st + 4, NR->ts_ret);
    for (int j = 0; j < 3; j++) ST32(st + 8 + 4 * j, cpu.r[4 + j]);
    ST32(st + 20, lr);
#endif
    NL_NZ(d); NL_CV(node >= NR->ts_end, ((node ^ NR->ts_end) & (node ^ d)) >> 31);     // cmp r4, r0
    NL_R(0, res); NL_R(1, r1); NL_R(2, r2); NL_R(3, r3); NL_R(14, NR->ts_ret); NL_R(15, lr & ~1u);
    return k;
#else
    (void)budget;
    return 0;
#endif
}
__attribute__((noinline)) static uint32_t nat_tsearch(NatOut *o, uint32_t budget) { return nat_tsearch_r(&NR_PARTY, o, budget); }
__attribute__((noinline)) static uint32_t nat_tsearch3(NatOut *o, uint32_t budget) { return nat_tsearch_r(&NR_V3, o, budget); }

// 0x10001A86, in the game's catch-up step (7.7 calls a second off): whether any of the flag bits 0x14, 0x15, 0x1A, 0x1B
// is set, each through 0x10003836 (push {r4, lr}; cmp r0, #0xA2; blo; r1 = byte [0x30001FFA + (r0 >> 3)] >> (r0 & 7);
// r0 = r1 & 1; pop), stopping at the first one set: push {r4, lr}; four times movs r0, #bit; bl; cbnz (cbz for the last);
// then movs r0, #1 or #0 and b 0x10001438 -> b 0x100011E2 -> pop {r4, pc}. 1 + 13 a bit tested + 4 instructions. Leaves
// r0 the answer, r1 the last tested byte shifted, lr the last bl's return, the flags of the last lsrs (C) and movs (N, Z;
// V 0 from the cmp), both pushes on the stack. Declines: an IT block, the four stack words unaligned, across a page or
// not plain writable RAM or meeting the flag bytes, the flag bytes not memory, a return the core must make, the budget.
// (v3, 0x100017FC: the same but for the flag bytes, 0x30001ECE + 2, the first call's return 0x10001805 and the tail: b
// 0x1000146A -> pop, 3 instructions for the Party's 4)
static inline __attribute__((always_inline)) uint32_t nat_flags4_r(NatOut *o, uint32_t budget, uint32_t FLG_BYTES, uint32_t lr0, uint32_t tail) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t sp = cpu.r[13], lr = cpu.r[14];
    if (cpu.itstate || !(lr & 1) || (lr & 0xF0000000u) == 0xF0000000u || (sp & 3)) return 0;
    if ((sp - 16) >> 12 != (sp - 1) >> 12 || nat_ovl(sp - 16, 16, FLG_BYTES, 2)) return 0;
    uint8_t *st = nat_wp(sp - 16, 16);
    const uint8_t *fb = nat_rp(FLG_BYTES, 2);
    if (!st || !fb) return 0;
    static const uint8_t bit[4] = {4, 5, 2, 3}, byte[4] = {0, 0, 1, 1};
    uint32_t m = 0, b, sh, res = 0;
    do { b = fb[byte[m]]; sh = bit[m]; m++; if ((b >> sh) & 1) { res = 1; break; } } while (m < 4);
    uint32_t k = 1 + 13 * m + tail, lr2 = lr0 + 8 * (m - 1);
    if (k > budget) return 0;
#ifdef ARM_NATIVE_VERIFY
    nat_log_w(sp - 16, cpu.r[4], 4); nat_log_w(sp - 12, lr2, 4); nat_log_w(sp - 8, cpu.r[4], 4); nat_log_w(sp - 4, lr, 4);
    o->k = k;
#else
    ST32(st, cpu.r[4]); ST32(st + 4, lr2); ST32(st + 8, cpu.r[4]); ST32(st + 12, lr);
#endif
    NL_NZ(res); NL_CV((b >> (sh - 1)) & 1, 0);
    NL_R(0, res); NL_R(1, b >> sh); NL_R(14, lr2); NL_R(15, lr & ~1u);
    return k;
#else
    (void)budget; (void)FLG_BYTES; (void)lr0; (void)tail;
    return 0;
#endif
}
__attribute__((noinline)) static uint32_t nat_flags4(NatOut *o, uint32_t budget) { return nat_flags4_r(o, budget, 0x30001ffcu, 0x10001a8fu, 4); }
__attribute__((noinline)) static uint32_t nat_flags43(NatOut *o, uint32_t budget) { return nat_flags4_r(o, budget, 0x30001ed0u, 0x10001805u, 3); }

// Two timer loops of the game's catch-up step (once a second off): 0x10004D72 goes through 22 words at 0x30001F68
// (0x30001468 + 0xB00, 4 apart), 0x10004E02 through 18 at 0x30002010 (+ 0xBA8, 8 apart); a round at the head (add.w p,
// base, i, lsl #s; ldr.w r0, [p, #off]; cbz r0; ...; adds i, #1; uxth i; cmp i, #lim; blo head) does nothing more when
// the word is 0, the usual case (2 of 22 and 1.6 of 18 are not). Done at the head (reached by the blo) for the rounds whose
// word is 0, as many as fit, 7 instructions each: stops at the head before a word that is not 0 (or is not plain memory
// or unaligned), or at the exit (f->exit) when the count reaches lim. Leaves p as of the last round, r0 = 0, i, and the
// flags of the last cmp. src = base register, dst = p, cnt = i, lim, tmp = s; the offset by the head's address.
// (v3: the same two loops at 0x10004798 / 0x1000481E with the offsets 0xAF0 / 0xB84, exits 0x100047DC / 0x10004878)
static inline __attribute__((always_inline)) uint32_t nat_zskip_r(const Native *f, NatOut *o, uint32_t budget, uint32_t off) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t base = cpu.r[f->src], i = cpu.r[f->cnt], lim = f->lim, sh = f->tmp;
    uint32_t n = 0, p = 0, max = budget / 7;
#ifdef ARM_NATIVE_VERIFY
    max = 1;                                           // compared where the code next reaches the head or the exit
#endif
    if (cpu.itstate) return 0;
    for (;;) {
        if (n >= max) break;
        uint32_t q = base + (i << sh), a = q + off;
        const uint8_t *wp = (a & 3) ? 0 : nat_rp(a, 4);
        if (!wp || LD32(wp)) break;
        p = q; i = (i + 1) & 0xffff; n++;
        if (i >= lim) break;
    }
    if (!n) return 0;
    uint32_t d = i - lim;
#ifdef ARM_NATIVE_VERIFY
    o->k = 7 * n;
#endif
    NL_NZ(d); NL_CV(i >= lim, ((i ^ lim) & (i ^ d)) >> 31);
    NL_R(0, 0); NL_R(f->dst, p); NL_R(f->cnt, i); NL_R(15, i < lim ? f->pc : f->exit);
    return 7 * n;
#else
    (void)f; (void)budget; (void)off;
    return 0;
#endif
}
__attribute__((noinline)) static uint32_t nat_zskip(const Native *f, NatOut *o, uint32_t budget) {
    return nat_zskip_r(f, o, budget, f->pc == 0x10004d7cu ? 0xb00u : 0xba8u);
}
__attribute__((noinline)) static uint32_t nat_zskip3(const Native *f, NatOut *o, uint32_t budget) {
    return nat_zskip_r(f, o, budget, f->pc == 0x10004798u ? 0xaf0u : 0xb84u);
}

// 0x1004434C: a date and time (six halfwords at r0: year, month, day, hour, minute, second) into seconds since 2021-01-01
// (3 calls a second in the game's catch-up). push {r4, lr}; 0x10044262(2021, year, month, day): the days of the years 2021
// .. year - 1 (365, 366 when 0x100441C0 says leap) and of the months 1 .. month - 1 (0x100441E6: the 24-byte table of month
// lengths at 0x1007A6B0 copied onto its stack by memcpy 0x7A2C through 0x1006B224, then table[m - 1], +1 for February of a
// leap year), + day - 1; then hour * 3600 + minute * 60 + second + days * 86400. Done whole: the instruction count from the
// years' leap tests and the months, every register and flag as at the pop (r1 = days * 675, r2 = 675, r3 and r12 and lr from
// the last call made, N Z of the last muls, C V of 0x10044262's subs), the stack words the calls leave below sp (both
// pushes, and with a month loop the last 0x100441E6 call's push, table copy and memcpy's push). Declines (nothing written): an
// IT block, a month above 13 (its table index would reach past the table into the stack), the date unaligned, not memory
// in one page or meeting the 88 bytes of stack, the stack unaligned, across a page or not plain writable RAM, the table not
// memory, a return the core must make, the budget (a year far past 2021 makes the year loop long).
#define DT_TABLE (NR->dt_table)
#ifdef ARM_PAGED_MEM
// 0x100441C0 for year y (r0): returns leap, its instructions; *r1, *r2 as it leaves them
static uint32_t dt_leap(uint32_t y, uint32_t *k, uint32_t *r1, uint32_t *r2) {
    if (y & 3) { *k += 8; *r1 = 0x190; *r2 = y / 400; return 0; }
    if (y % 100) { *k += 8; *r1 = y % 100; *r2 = y / 100; return 1; }
    *k += 12; *r1 = 0x190; *r2 = y / 400; return y % 400 == 0;
}
#endif
// The two date natives are done by dt_date / dt_s2d (also used by 0x100046B8's native): sp, the arguments, lr and the
// registers r4..r10 at the call given, the results in a DtRes; commit 0 only checks and computes, 1 also makes the stores
// (the verify build notes them, a later note of the same word replacing an earlier one).
typedef struct { uint32_t r0, r1, r2, r3, r12, lr, n, z, c, v, y, mo, d, k; } DtRes;
#ifdef ARM_PAGED_MEM
#ifdef ARM_NATIVE_VERIFY
static void nat_log_set(uint32_t a, uint32_t v, uint8_t size) {
    for (int i = 0; i < nat_nlog && i < NAT_LOG; i++) if (nat_log[i].a == a && nat_log[i].size == size) { nat_log[i].v = v; return; }
    nat_log_w(a, v, size);
}
#define DT_W32(w, a, v) nat_log_set((a), (v), 4)
#define DT_W16(h, a, v) nat_log_set((a), (v) & 0xffff, 2)
#else
#define DT_W32(w, a, v) ST32((w), (v))
#define DT_W16(h, a, v) ST16((h), (v))
#endif
// 0x1004434C at sp S, the date at p (fields: its six halfwords when given, else read there), r[4..10] the registers
__attribute__((noinline)) static uint32_t dt_date(const NatRom *NR, uint32_t S, uint32_t p, uint32_t lr, const uint32_t *r, uint32_t ip, uint32_t budget, int commit,
                        const uint32_t *fields, DtRes *o) {
    uint32_t k = 7 + 9, r1 = 0, r2 = 0, r3, lr2 = NR->dt_r1, year, month, day, hh, mi, ss;
    if ((S & 3) || (p & 1) || (S - 88) >> 12 != (S - 1) >> 12 || nat_ovl(p, 12, S - 88, 88)) return 0;
    uint8_t *st = nat_wp(S - 88, 88);
    const uint8_t *dp = nat_rp(p, 12), *tp = nat_rp(DT_TABLE, 24);
    if (!st || !dp || !tp) return 0;
    if (fields) { year = fields[0]; month = fields[1]; day = fields[2]; hh = fields[3]; mi = fields[4]; ss = fields[5]; }
    else { year = LD16(dp); month = LD16(dp + 2); day = LD16(dp + 4); hh = LD16(dp + 6); mi = LD16(dp + 8); ss = LD16(dp + 10); }
    if (month > 13) return 0;
    r3 = day;
    uint32_t days = 0, y = 2021;
    k += 2;                                            // the first cmp r5, r6; blt
    for (; (int32_t)y < (int32_t)year; y++) {          // uxth, bl, the test, cbz, mov (, b), add, adds, cmp, blt
        uint32_t l = dt_leap(y & 0xffff, &k, &r1, &r2);
        k += 2 + 1 + (l ? 2 : 1) + 2 + 2;
        days += l ? 366 : 365; lr2 = NR->dt_r2;
        if (k > budget) return 0;
    }
    k += 2 + 2;                                        // movs r5, #1; b; the first cmp r5, r7; blt
    uint32_t lastm = 0, d4 = 0;                        // the last month counted, 0x10044262's r4 when it was called
    for (uint32_t m = 1; m < month; m++) {
        uint32_t md = LD16(tp + 2 * (m - 1));
        k += 3 + 8 + 20 + 4 + 3 + 2 + 2;               // uxth, mov, bl; 0x100441E6 with memcpy; add, adds; cmp, blt
        r1 = DT_TABLE + 24; r2 = 0xfffffff8u; lr2 = NR->dt_r3;
        if (m == 2) {
            k += 2 + 1;                                // mov r0, r6; bl; cbz
            uint32_t l = dt_leap(year, &k, &r1, &r2);
            if (l) { md = (md + 1) & 0xffff; k += 2; }
            lr2 = NR->dt_r4;
        }
        d4 = days; lastm = m; days += md;
    }
    if (lastm) { r3 = LD32(tp + 16); ip = 0; }
    uint32_t x = days + day, dd = x - 1;
    k += 3 + 13;                                       // add.w, subs, pop.w; then 0x1004434C's 13 to its pop
    if (k > budget) return 0;
    uint32_t r1f = dd * 0x2a3u, r0f = hh * 0xe10u + ((mi * 15u) << 2) + ss + (r1f << 7);
    if (commit) {
        uint8_t *w = st + 88;                          // w - n is S - n
        (void)w;
        DT_W32(w - 8, S - 8, r[4]); DT_W32(w - 4, S - 4, lr);
        DT_W32(w - 40, S - 40, p);
        for (int j = 5; j <= 10; j++) DT_W32(w - 40 + 4 * (j - 4), S - 40 + 4 * (j - 4), r[j]);
        DT_W32(w - 12, S - 12, NR->dt_r1);
        if (lastm) {
            DT_W32(w - 56, S - 56, d4); DT_W32(w - 52, S - 52, lastm); DT_W32(w - 48, S - 48, year); DT_W32(w - 44, S - 44, NR->dt_r5);
            for (int j = 0; j < 6; j++) DT_W32(w - 80 + 4 * j, S - 80 + 4 * j, LD32(tp + 4 * j));
            DT_W32(w - 88, S - 88, d4); DT_W32(w - 84, S - 84, NR->dt_r3);
        }
    }
    o->r0 = r0f; o->r1 = r1f; o->r2 = 0x2a3; o->r3 = r3; o->r12 = ip; o->lr = lr2;
    o->n = r1f >> 31; o->z = r1f == 0; o->c = x >= 1; o->v = x == 0x80000000u; o->k = k;
    (void)r1; (void)r2;
    return k;
}
// 0x10044382 at sp S: secs into the struct at p
__attribute__((noinline)) static uint32_t dt_s2d(const NatRom *NR, uint32_t S, uint32_t secs, uint32_t p, uint32_t lr, const uint32_t *r, uint32_t budget, int commit, DtRes *o) {
    uint32_t k = 10 + 6, r1 = 0, r2 = 0;
    if ((S & 3) || (p & 1) || (S - 88) >> 12 != (S - 1) >> 12 || nat_ovl(p, 12, S - 88, 88)) return 0;
    uint8_t *st = nat_wp(S - 88, 88), *dp = nat_wp(p, 12);
    const uint8_t *tp = nat_rp(DT_TABLE, 24);
    if (!st || !dp || !tp) return 0;
    uint32_t days = secs / 86400u, rem = secs % 86400u, y = 2021;
    for (;;) {                                         // uxth, bl, the test, cbz, mov (, b), cmp, bhs, and 3 more
        uint32_t l = dt_leap(y & 0xffff, &k, &r1, &r2), len = l ? 366 : 365;
        k += 2 + 1 + (l ? 2 : 1) + 2 + 3;
        if (days < len) break;
        days -= len; y++;
        if (k > budget) return 0;
    }
    uint32_t mo = 1, d4 = 0, lastm = 0;
    for (;;) {                                         // uxth, uxth, bl; 0x100441E6 with memcpy; cmp, blo
        uint32_t md = LD16(tp + 2 * (mo - 1));
        k += 3 + 8 + 20 + 4 + 3 + 2;
        if (mo == 2) {
            k += 2 + 1;
            if (dt_leap(y & 0xffff, &k, &r1, &r2)) { md = (md + 1) & 0xffff; k += 2; }
        }
        d4 = days; lastm = mo;
        if (days < md) break;
        days -= md; mo++; k += 4;                      // subs, adds, cmp r6, #12, ble
        if (mo > 12) break;
    }
    k += 4 + 4 + 12;                                   // strh, adds, strh, pop.w; mov, mov, pop.w, b; 0x100442FA
    if (k > budget) return 0;
    uint32_t day = days + 1, hh = rem / 3600u, r60 = rem % 3600u, mi = r60 / 60u, ss = r60 % 60u;
    (void)r1; (void)r2;
    if (commit) {
        uint8_t *w = st + 88;                          // w - n is S - n
        (void)w;
        DT_W16(dp, p, y); DT_W16(dp + 2, p + 2, mo); DT_W16(dp + 4, p + 4, day);
        DT_W16(dp + 6, p + 6, hh); DT_W16(dp + 8, p + 8, mi); DT_W16(dp + 10, p + 10, ss);
        DT_W32(w - 16, S - 16, r[4]); DT_W32(w - 12, S - 12, r[5]); DT_W32(w - 8, S - 8, r[6]); DT_W32(w - 4, S - 4, lr);
        DT_W32(w - 40, S - 40, rem); DT_W32(w - 36, S - 36, p); DT_W32(w - 32, S - 32, r[6]); DT_W32(w - 28, S - 28, r[7]);
        DT_W32(w - 24, S - 24, r[8]); DT_W32(w - 20, S - 20, NR->dt_r6);
        DT_W32(w - 56, S - 56, d4); DT_W32(w - 52, S - 52, y); DT_W32(w - 48, S - 48, lastm); DT_W32(w - 44, S - 44, NR->dt_r7);
        for (int j = 0; j < 6; j++) DT_W32(w - 80 + 4 * j, S - 80 + 4 * j, LD32(tp + 4 * j));
        DT_W32(w - 88, S - 88, d4); DT_W32(w - 84, S - 84, NR->dt_r3);
    }
    o->r0 = ss; o->r1 = p; o->r2 = 60; o->r3 = mi; o->r12 = 0; o->lr = lr;
    o->n = 0; o->z = 0; o->c = days == 0xffffffffu; o->v = days == 0x7fffffffu;
    o->y = y & 0xffff; o->mo = mo & 0xffff; o->d = day & 0xffff; o->k = k;
    return k;
}
#endif
// the wrappers: the registers from the CPU, the results applied
static void dt_apply(NatOut *o, const DtRes *R, uint32_t ret) {
    (void)o;
#ifdef ARM_NATIVE_VERIFY
    o->n = R->n; o->z = R->z; o->c = R->c; o->v = R->v; o->k = R->k;
#else
    cpu.n = R->n << 31; cpu.z = !R->z; cpu.c = R->c; cpu.v = R->v;
#endif
    NL_R(0, R->r0); NL_R(1, R->r1); NL_R(2, R->r2); NL_R(3, R->r3); NL_R(12, R->r12); NL_R(14, R->lr); NL_R(15, ret);
}
static inline __attribute__((always_inline)) uint32_t nat_date_r(const NatRom *NR, NatOut *o, uint32_t budget) {
#ifdef ARM_PAGED_MEM
    uint32_t lr = cpu.r[14];
    DtRes R;
    if (cpu.itstate || !(lr & 1) || (lr & 0xF0000000u) == 0xF0000000u) return 0;
    if (!dt_date(NR, cpu.r[13], cpu.r[0], lr, cpu.r, cpu.r[12], budget, 1, 0, &R)) return 0;
    dt_apply(o, &R, lr & ~1u);
    return R.k;
#else
    (void)o; (void)budget;
    return 0;
#endif
}
__attribute__((noinline)) static uint32_t nat_date(NatOut *o, uint32_t budget) { return nat_date_r(&NR_PARTY, o, budget); }
__attribute__((noinline)) static uint32_t nat_date3(NatOut *o, uint32_t budget) { return nat_date_r(&NR_V3, o, budget); }

// 0x10044382: seconds since 2021-01-01 (r0) into the six halfwords at r1 (year, month, day, hour, minute, second; once a
// second in the catch-up). push {r4-r6, lr}; days = r0 / 86400, the rest kept; 0x10044214(2021, days, r1): years from 2021
// while the days left reach the year's length (0x100441C0's leap test), strh the year; months from 1 while the days left
// reach 0x100441E6's length (its table copy by memcpy, February's leap test) and the month is at most 12, strh the month
// and the day; then pop and b 0x100442FA: hour, minute and second of the rest stored, bx lr. Done whole: the instruction
// count from the leap tests and months, the struct's stores, every register and flag as at the bx (r0 the second, r1 the
// struct, r2 60, r3 the minute, r12 0 from memcpy, N Z of movs r2, #60, C V of the adds that made the day), the stack words
// the calls leave (both pushes, the last 0x100441E6 push, table copy and memcpy push: 88 bytes). Declines (nothing written):
// an IT block, the struct odd, not plain writable RAM in one page or meeting the 88 bytes of stack, the stack unaligned,
// across a page or not plain writable RAM, the table not memory, a return the core must make (bx lr), the budget.
static inline __attribute__((always_inline)) uint32_t nat_s2d_r(const NatRom *NR, NatOut *o, uint32_t budget) {
#ifdef ARM_PAGED_MEM
    uint32_t lr = cpu.r[14];
    DtRes R;
    if (cpu.itstate || !(lr & 1) || (lr & 0xF0000000u) == 0xF0000000u) return 0;
    if (!dt_s2d(NR, cpu.r[13], cpu.r[0], cpu.r[1], lr, cpu.r, budget, 1, &R)) return 0;
    dt_apply(o, &R, lr & ~1u);
    return R.k;
#else
    (void)o; (void)budget;
    return 0;
#endif
}
__attribute__((noinline)) static uint32_t nat_s2d(NatOut *o, uint32_t budget) { return nat_s2d_r(&NR_PARTY, o, budget); }
__attribute__((noinline)) static uint32_t nat_s2d3(NatOut *o, uint32_t budget) { return nat_s2d_r(&NR_V3, o, budget); }

// 0x100046B8 (r0 a time t, r1 a span dt; once a second in the catch-up and the switch-off search): t + dt into a date
// (0x10044382 into its frame +0x0C), then for the three entries of the table at 0x100779DC (hour, minute, second, a
// handler at +8) that date with the entry's time into seconds (0x1004434C on its frame), the handler called when t < it
// <= t + dt. In the catch-up no handler is due: done whole for that way with the two date natives' own code (dt_s2d,
// dt_date: a check pass, then the stores), one call for four: every register and flag as at its pop (r0..r3, r12 and lr
// as the last 0x1004434C left them, the flags of cmp r4, #3), its push, its frame (the date and the struct) and the
// stack words the calls leave below it. A handler due, either date native declining, the stack not one plain writable
// page from 88 bytes below the frame to the push, the table not memory, an IT block, a return the core must make, the
// budget: declined.
static inline __attribute__((always_inline)) uint32_t nat_ev3_r(const NatRom *NR, NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t S = cpu.r[13], lr = cpu.r[14], t = cpu.r[0], t6 = t + cpu.r[1], F = S - 48, k = 0, ip;
    if (cpu.itstate || !(lr & 1) || (lr & 0xF0000000u) == 0xF0000000u || (S & 3)) return 0;
    if ((F - 88) >> 12 != (S - 1) >> 12) return 0;
    uint8_t *st = nat_wp(F - 88, 88 + 48);
    const uint8_t *tb = nat_rp(NR->ev_tab, 36);
    if (!st || !tb) return 0;
    uint32_t rs[16], rd[16], fields[6];
    DtRes A, B;
    for (int i = 0; i < 16; i++) rs[i] = rd[i] = cpu.r[i];
    rs[6] = rd[6] = t6; rs[7] = rd[7] = t; rd[8] = NR->ev_tab;
    for (int pass = 0; pass < 2; pass++) {
        k = 7;                                         // push.w, sub, mov, adds, add, mov, bl
        if (!dt_s2d(NR, F, t6, F + 12, NR->ev_r1, rs, budget, pass, &A)) return 0;
        k += A.k + 6 + 2;                              // three ldrh / strh; movs r4, #0; ldr.w r8
        fields[0] = A.y; fields[1] = A.mo; fields[2] = A.d; ip = A.r12;
        if (pass) {
            DT_W16(st + 88, F, A.y); DT_W16(st + 90, F + 2, A.mo); DT_W16(st + 92, F + 4, A.d);
        }
        for (uint32_t i = 0; i < 3; i++) {
            const uint8_t *e = tb + 12 * i;
            fields[3] = LD16(e); fields[4] = LD16(e + 2); fields[5] = LD16(e + 4);
            if (pass) { DT_W16(st + 94, F + 6, fields[3]); DT_W16(st + 96, F + 8, fields[4]); DT_W16(st + 98, F + 10, fields[5]); }
            rd[4] = i; rd[5] = NR->ev_tab + 12 * i;
            k += 10;                                   // add.w, ldrh.w, strh.w, add.w, ldrh, strh.w, ldrh, strh.w, mov, bl
            if (!dt_date(NR, F, F, NR->ev_r2, rd, ip, budget, pass, fields, &B)) return 0;
            k += B.k + 2; ip = B.r12;                  // cmp r7, r0; bhs
            if (t < B.r0) { k += 2; if (!(t6 < B.r0)) return 0; }      // cmp r6, r0; blo (else the handler)
            k += 3;                                    // adds r4, #1; cmp r4, #3; blo
        }
        k += 2;                                        // add sp, #0x18; pop.w
        if (k > budget) return 0;
    }
    uint8_t *w = st + 88 + 48;                         // w - n is S - n
    (void)w;
    for (int j = 0; j < 5; j++) DT_W32(w - 24 + 4 * j, S - 24 + 4 * j, cpu.r[4 + j]);
    DT_W32(w - 4, S - 4, lr);
#ifdef ARM_NATIVE_VERIFY
    o->n = 0; o->z = 1; o->c = 1; o->v = 0; o->k = k;
#else
    cpu.n = 0; cpu.z = 0; cpu.c = 1; cpu.v = 0;
#endif
    NL_R(0, B.r0); NL_R(1, B.r1); NL_R(2, B.r2); NL_R(3, B.r3); NL_R(12, B.r12); NL_R(14, B.lr); NL_R(15, lr & ~1u);
    return k;
#else
    (void)budget;
    return 0;
#endif
}
__attribute__((noinline)) static uint32_t nat_ev3(NatOut *o, uint32_t budget) { return nat_ev3_r(&NR_PARTY, o, budget); }
__attribute__((noinline)) static uint32_t nat_ev33(NatOut *o, uint32_t budget) { return nat_ev3_r(&NR_V3, o, budget); }

// 0x100048E4 (once a second in the catch-up and the switch-off search): whether flag 5 should be set for this second, by
// the pet's stage, each stage read through 0x10000C34 (the pet's record: [0x3000250C] when its first halfword is the id at
// 0x30001F42, else 0x10000024 makes it): stages 2, 3, 4 (flag 6 set, or minute of day - 420 at least 780, 840, 900), stage
// 1 ([0x30001F48] - 1800 below 300); then flag 5 through 0x10003836 compared with that: equal is the usual way out (pop).
// Done whole for that way: four 0x10000C34 calls and one or two 0x10003836 calls in one, every register and flag as at
// the pop (r0 = r4 = the flag, r1 its byte shifted, r2 the day count, lr 0x10004985, the flags of cmp r0, r4), the stack
// words (its push and the last call's push below it). Declines: the record not cached (0x10000024 would run), the flag
// to change (b.w 0x10003858), any word read not memory or meeting the 24 bytes of stack, the stack unaligned, across a
// page or not plain writable RAM, an IT block, a return the core must make, the budget.
#ifdef ARM_PAGED_MEM
// a halfword / word / byte at a (memory, not meeting [lo, lo + 24)); 0 = not readable
static inline int p5_rd(uint32_t a, uint32_t n, uint32_t lo, uint32_t *v) {
    const uint8_t *p = (a & (n - 1)) ? 0 : nat_rp(a, n);
    if (!p || nat_ovl(a, n, lo, 24)) return 0;
    *v = n == 4 ? LD32(p) : n == 2 ? LD16(p) : *p;
    return 1;
}
#endif
// (v3, 0x1000435E: the same with 0x10000A1C and 0x10003324 (cmp r0, #0xA3 for #0xA2: the same flags for flags 5 and 6),
// the record's pointer 0x30002368, the id 0x30001E2A, the stage-1 word 0x30001E30, the flags 0x30001ECE, lr 0x100043FF)
static inline __attribute__((always_inline)) uint32_t nat_pet5_r(NatOut *o, uint32_t budget, uint32_t A_REC, uint32_t A_ID, uint32_t A_V, uint32_t A_FB, uint32_t LR) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t S = cpu.r[13], lr = cpu.r[14], secs = cpu.r[0], k = 7, r4 = 0, P, id, rid, stage, fb, f6, v;
    if (cpu.itstate || !(lr & 1) || (lr & 0xF0000000u) == 0xF0000000u || (S & 3)) return 0;
    if ((S - 24) >> 12 != (S - 1) >> 12) return 0;
    uint8_t *st = nat_wp(S - 24, 24);
    if (!st) return 0;
    uint32_t lo = S - 24, mod = (secs % 86400u) / 60u;
    // 0x10000C34: P = [0x3000250C], cached when P and [P] (halfword) == [0x30001F42]
    if (!p5_rd(A_REC, 4, lo, &P) || !P || !p5_rd(A_ID, 2, lo, &id) || !p5_rd(P, 2, lo, &rid) || rid != id) return 0;
    if (!p5_rd(P + 0x20, 2, lo, &stage) || !p5_rd(A_FB, 1, lo, &fb)) return 0;
    uint32_t calls = stage == 2 ? 1 : stage == 3 ? 2 : stage == 4 ? 3 : 4;
    k += 16 * calls;
    uint32_t lastlr;                                   // the last call's push: its r4 and lr
    if (stage >= 2 && stage <= 4) {
        k += 2 + 10 + 1;                               // movs r0, #6; bl; 0x10003836; cbz
        f6 = (fb >> 6) & 1;
        if (f6) { r4 = 1; k += 2; }
        else {
            k += 13 + (stage == 2 ? 3 : stage == 3 ? 5 : 8) + 3;
            uint32_t lim = stage == 2 ? 0x30c : stage == 3 ? 0x348 : 0x384;
            if (mod - 0x1a4 >= lim) { r4 = 1; k += 2; }
        }
    } else if (stage == 1) {
        k += 5;
        if (!p5_rd(A_V, 4, lo, &v)) return 0;
        if (v - 0x708 < 0x12c) { r4 = 1; k += 1; }
    } else k += 1;
    k += 2 + 10 + 2 + 1;                               // movs r0, #5; bl; 0x10003836; cmp r0, r4; beq; pop
    uint32_t f5 = (fb >> 5) & 1;
    if (f5 != r4 || k > budget) return 0;
    lastlr = LR;
#ifdef ARM_NATIVE_VERIFY
    nat_log_w(S - 24, r4, 4); nat_log_w(S - 20, lastlr, 4);
    for (int j = 0; j < 3; j++) nat_log_w(S - 16 + 4 * j, cpu.r[4 + j], 4);
    nat_log_w(S - 4, lr, 4);
    o->k = k;
#else
    ST32(st, r4); ST32(st + 4, lastlr);
    for (int j = 0; j < 3; j++) ST32(st + 8 + 4 * j, cpu.r[4 + j]);
    ST32(st + 20, lr);
#endif
    NL_NZ(0); NL_CV(1, 0);
    NL_R(0, f5); NL_R(1, fb >> 5); NL_R(2, secs / 86400u); NL_R(14, lastlr); NL_R(15, lr & ~1u);
    return k;
#else
    (void)budget; (void)A_REC; (void)A_ID; (void)A_V; (void)A_FB; (void)LR;
    return 0;
#endif
}
__attribute__((noinline)) static uint32_t nat_pet5(NatOut *o, uint32_t budget) {
    return nat_pet5_r(o, budget, 0x3000250cu, 0x30001f42u, 0x30001f48u, 0x30001ffau, 0x10004985u);
}
__attribute__((noinline)) static uint32_t nat_pet53(NatOut *o, uint32_t budget) {
    return nat_pet5_r(o, budget, 0x30002368u, 0x30001e2au, 0x30001e30u, 0x30001eceu, 0x100043ffu);
}

// 0x10004996 and 0x10004A5C (each once a second in the catch-up and the switch-off search): a chain of tests that leaves
// at the first that holds: 0x10003C54 (bit 1 of the byte at [0x30000008]), the pet record's word +0x14 (+0x18) being 0
// (through 0x10000C34), 0x10000D76 (flag 2 clear and flag 5 set, through 0x10000D16 and 0x10003836), 0x10000E00 (the
// word at 0x30001F60), 0x10001A86 (flags 0x14, 0x15, 0x1A, 0x1B), 0x1000217C (the word at 0x30001FBC above 0; its tail
// goes 0x10001AC8 -> 0x100016F8 -> 0x10000FAA -> 0x10000DEE), then 0x10003D02(0) (0x10003D02(1)): the word at 0x30002010
// (+8) above 0 with bit 0 of the byte after it clear. In the catch-up all the tests fail and 0x10003D02 says 1: then pop.
// Done whole for that way (one call for seven calls and 0x10001A86's four 0x10003836 calls): every register and flag as at
// the pop (r0 1, r1 the word 0x10003D02 read, lr its return, the flags of cmp r0, #0), the stack words (its push, then
// 0x10001A86's push and its last 0x10003836 push). Any other way declines (nothing written), as do the record not cached,
// a word read not memory or meeting the 32 bytes of stack, the stack unaligned, across a page or not plain writable RAM, an
// IT block, a return the core must make, the budget. 153 instructions (142 when flag 2 is set; one more for 0x10004A5C).
__attribute__((noinline)) static uint32_t nat_chain(const Native *f, NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t S = cpu.r[13], lr = cpu.r[14], b = f->pc == 0x10004a5cu, lo, v, P, id, rid, fb, q;
    if (cpu.itstate || !(lr & 1) || (lr & 0xF0000000u) == 0xF0000000u || (S & 3)) return 0;
    if ((S - 32) >> 12 != (S - 1) >> 12) return 0;
    uint8_t *st = nat_wp(S - 32, 32);
    if (!st) return 0;
    lo = S - 32;
#define CH_RD(a, n, out) do { const uint8_t *pp_ = ((a) & ((n) - 1)) ? 0 : nat_rp((a), (n)); \
        if (!pp_ || nat_ovl((a), (n), lo, 32)) return 0; out = (n) == 4 ? LD32(pp_) : (n) == 2 ? LD16(pp_) : *pp_; } while (0)
    CH_RD(0x30000008u, 4, q); CH_RD(q, 1, v);
    if (v & 2) return 0;                                                       // 0x10003C54
    CH_RD(0x3000250cu, 4, P); if (!P) return 0;                                // 0x10000C34, cached
    CH_RD(0x30001f42u, 2, id); CH_RD(P, 2, rid); if (rid != id) return 0;
    CH_RD(P + (b ? 0x18 : 0x14), 4, v); if (!v) return 0;
    CH_RD(0x30001ffau, 1, fb);                                                 // flags 0..7
    uint32_t k = 10 + 16 + 3 + 8 + 60 + 13 + 14 + 1 + b;      // the pieces (0x10000D76's own below)
    if (fb & 4) k += 17; else { if (fb & 0x20) return 0; k += 28; }            // 0x10000D76
    CH_RD(0x30001f60u, 4, v); if (v) return 0;                                 // 0x10000E00
    CH_RD(0x30001ffcu, 1, v); if (v & 0x30) return 0;                          // 0x10001A86: 0x14, 0x15
    CH_RD(0x30001ffdu, 1, v); if (v & 0x0c) return 0;                          //             0x1A, 0x1B
    CH_RD(0x30001fbcu, 4, v); if ((int32_t)v > 0) return 0;                    // 0x1000217C
    uint32_t ta = 0x30002010u + 8 * b, tw, tb;                                 // 0x10003D02(b)
    CH_RD(ta, 4, tw); CH_RD(ta + 4, 1, tb);
#undef CH_RD
    if ((int32_t)tw <= 0 || (tb & 1) || k > budget) return 0;
    uint32_t r1a = b ? 0x10004a87u : 0x100049c1u, l3d = b ? 0x10004a99u : 0x100049d1u;
#ifdef ARM_NATIVE_VERIFY
    nat_log_w(S - 32, cpu.r[4], 4); nat_log_w(S - 28, 0x10001aa7u, 4); nat_log_w(S - 24, cpu.r[4], 4); nat_log_w(S - 20, r1a, 4);
    for (int j = 0; j < 3; j++) nat_log_w(S - 16 + 4 * j, cpu.r[4 + j], 4);
    nat_log_w(S - 4, lr, 4);
    o->k = k;
#else
    ST32(st, cpu.r[4]); ST32(st + 4, 0x10001aa7u); ST32(st + 8, cpu.r[4]); ST32(st + 12, r1a);
    for (int j = 0; j < 3; j++) ST32(st + 16 + 4 * j, cpu.r[4 + j]);
    ST32(st + 28, lr);
#endif
    NL_NZ(1); NL_CV(1, 0);
    NL_R(0, 1); NL_R(1, tw); NL_R(14, l3d); NL_R(15, lr & ~1u);
    return k;
#else
    (void)f; (void)budget;
    return 0;
#endif
}

// 0x10004DC2 (r0 a timer index; 1.6 times a second in the catch-up and the switch-off search, from 0x10004E02's loop):
// for index 0 or 1, 1 when any of 0x10003C54, 0x10000D76, 0x10000E00, 0x10001A86, 0x1000217C holds, else 0; through
// 0x10004BB4's pop. In the catch-up none holds: done whole for that way (one call for five calls and 0x10001A86's four
// 0x10003836 calls): 121 instructions (110 with flag 2 set, 2 more for index 1), r0 0, r1 flag byte 0x30001FFD shifted by
// 3 (0x10001A86's last test), lr 0x10004DF9, N Z of movs r0, #0, C 1 V 0 (0x1000217C's cmp r0, #0), its push and below it
// 0x10001A86's push and last 0x10003836 push. Any other way, an index other than 0 or 1, a word read not memory or meeting
// the 24 bytes of stack, the stack unaligned, across a page or not plain writable RAM, an IT block, a return the core
// must make, the budget: declined.
__attribute__((noinline)) static uint32_t nat_chain2(NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t S = cpu.r[13], lr = cpu.r[14], idx = cpu.r[0], lo, v, q, fb, fd;
    if (cpu.itstate || idx > 1 || !(lr & 1) || (lr & 0xF0000000u) == 0xF0000000u || (S & 3)) return 0;
    if ((S - 24) >> 12 != (S - 1) >> 12) return 0;
    uint8_t *st = nat_wp(S - 24, 24);
    if (!st) return 0;
    lo = S - 24;
#define C2_RD(a, n, out) do { const uint8_t *pp_ = ((a) & ((n) - 1)) ? 0 : nat_rp((a), (n)); \
        if (!pp_ || nat_ovl((a), (n), lo, 24)) return 0; out = (n) == 4 ? LD32(pp_) : *pp_; } while (0)
    C2_RD(0x30000008u, 4, q); C2_RD(q, 1, v);
    if (v & 2) return 0;                                                       // 0x10003C54
    C2_RD(0x30001ffau, 1, fb);
    uint32_t k = 1 + 2 + 2 * idx + 6 + 1 + 1 + 1 + 6 + 1 + 58 + 1 + 11 + 1 + 3;
    if (fb & 4) k += 17; else { if (fb & 0x20) return 0; k += 28; }            // 0x10000D76
    C2_RD(0x30001f60u, 4, v); if (v) return 0;                                 // 0x10000E00
    C2_RD(0x30001ffcu, 1, v); if (v & 0x30) return 0;                          // 0x10001A86
    C2_RD(0x30001ffdu, 1, fd); if (fd & 0x0c) return 0;
    C2_RD(0x30001fbcu, 4, v); if ((int32_t)v > 0) return 0;                    // 0x1000217C
#undef C2_RD
    if (k > budget) return 0;
#ifdef ARM_NATIVE_VERIFY
    nat_log_w(S - 24, cpu.r[4], 4); nat_log_w(S - 20, 0x10001aa7u, 4); nat_log_w(S - 16, cpu.r[4], 4); nat_log_w(S - 12, 0x10004defu, 4);
    nat_log_w(S - 8, cpu.r[4], 4); nat_log_w(S - 4, lr, 4);
    o->k = k;
#else
    ST32(st, cpu.r[4]); ST32(st + 4, 0x10001aa7u); ST32(st + 8, cpu.r[4]); ST32(st + 12, 0x10004defu);
    ST32(st + 16, cpu.r[4]); ST32(st + 20, lr);
#endif
    NL_NZ(0); NL_CV(1, 0);
    NL_R(0, 0); NL_R(1, fd >> 3); NL_R(14, 0x10004df9u); NL_R(15, lr & ~1u);
    return k;
#else
    (void)budget;
    return 0;
#endif
}

// 0x100037C8 (r0 a state; once a second in the catch-up and the switch-off search): when none of 0x10000D76, 0x10001A86,
// 0x1000217C holds (the catch-up's way), the halfword at [0x30000008] + 8 takes r0 when r0 is 0, when it is 0, or when it
// is not below r0. Done whole for that way (one call for three calls and 0x10001A86's four 0x10003836 calls): 108 to 113
// instructions (11 fewer with flag 2 set), the store, r0 the record pointer (or the halfword when not stored), r1 the flag
// byte 0x30001FFD shifted by 3, lr 0x100037DF, the flags of cmp r0, r4 (or of 0x1000217C's cmp, N Z of its movs), its push
// and below it 0x10001A86's push and last 0x10003836 push. Any test that holds, a word read not memory or meeting the 32
// bytes of stack, the halfword not plain writable RAM or meeting them, the stack unaligned, across a page or not plain
// writable RAM, an IT block, a return the core must make, the budget: declined.
__attribute__((noinline)) static uint32_t nat_chain3(NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t S = cpu.r[13], lr = cpu.r[14], a = cpu.r[0], lo, v, q, fb, fd, h = 0;
    if (cpu.itstate || !(lr & 1) || (lr & 0xF0000000u) == 0xF0000000u || (S & 3)) return 0;
    if ((S - 32) >> 12 != (S - 1) >> 12) return 0;
    uint8_t *st = nat_wp(S - 32, 32);
    if (!st) return 0;
    lo = S - 32;
#define C3_RD(ad, n, out) do { const uint8_t *pp_ = ((ad) & ((n) - 1)) ? 0 : nat_rp((ad), (n)); \
        if (!pp_ || nat_ovl((ad), (n), lo, 32)) return 0; out = (n) == 4 ? LD32(pp_) : (n) == 2 ? LD16(pp_) : *pp_; } while (0)
    C3_RD(0x30001ffau, 1, fb);
    uint32_t k = 104;
    if (fb & 4) k -= 11; else if (fb & 0x20) return 0;                         // 0x10000D76
    C3_RD(0x30001ffcu, 1, v); if (v & 0x30) return 0;                          // 0x10001A86
    C3_RD(0x30001ffdu, 1, fd); if (fd & 0x0c) return 0;
    C3_RD(0x30001fbcu, 4, v); if ((int32_t)v > 0) return 0;                    // 0x1000217C
    C3_RD(0x30000008u, 4, q);
    uint32_t r0 = q, n = 0, z = 1, c = 1, vv = 0, store = 1;
    if (a) {
        C3_RD(q + 8, 2, h);
        k += 4;                                                                // cbz r4; ldr; ldrh; cbz
        if (h) {
            uint32_t d = h - a; k += 2; n = d >> 31; z = d == 0; c = h >= a; vv = ((h ^ a) & (h ^ d)) >> 31;
            if (h < a) { store = 0; r0 = h; }
        }
    } else k += 1;                                                             // cbz r4
    k += store ? 3 : 1;                                                        // ldr r0, [r5]; strh; pop | pop
    if (k > budget) return 0;
    uint8_t *hp = 0;
    if (store && ((q + 8) & 1 || nat_ovl(q + 8, 2, lo, 32) || !(hp = nat_wp(q + 8, 2)))) return 0;
#undef C3_RD
#ifdef ARM_NATIVE_VERIFY
    (void)hp;
    nat_log_w(S - 32, a, 4); nat_log_w(S - 28, 0x10001aa7u, 4); nat_log_w(S - 24, a, 4); nat_log_w(S - 20, 0x100037d9u, 4);
    for (int j = 0; j < 3; j++) nat_log_w(S - 16 + 4 * j, cpu.r[4 + j], 4);
    nat_log_w(S - 4, lr, 4);
    if (store) nat_log_w(q + 8, a & 0xffff, 2);
    o->k = k; o->n = n; o->z = z; o->c = c; o->v = vv;
#else
    ST32(st, a); ST32(st + 4, 0x10001aa7u); ST32(st + 8, a); ST32(st + 12, 0x100037d9u);
    for (int j = 0; j < 3; j++) ST32(st + 16 + 4 * j, cpu.r[4 + j]);
    ST32(st + 28, lr);
    if (store) ST16(hp, a);
    cpu.n = n << 31; cpu.z = !z; cpu.c = c; cpu.v = vv;
#endif
    NL_R(0, r0); NL_R(1, fd >> 3); NL_R(14, 0x100037dfu); NL_R(15, lr & ~1u);
    return k;
#else
    (void)budget;
    return 0;
#endif
}

// Two table scans of the screen's object list (menus: opening, leaving, the food list, the fridge), 32-byte entries:
//  0x1004E0E2, the loop head of 0x1004E0CE (reached by its bgt): find the entry whose halfwords +0x14 and +0x12 are r1 and
//    r4: add.w r0, r3, r2, lsl #5; adds r0, #0x10; ldrh r6, [r0, #4]; cmp r6, r1; bne (ldrh r6, [r0, #2]; cmp r6, r4; beq);
//    adds r2, #1; cmp r5, r2; bgt: 8 instructions a round, 11 when +0x14 matches but +0x12 does not;
//  0x1004E3C6, the inner loop head of 0x1004E3AA (reached by its bgt): for each entry whose word +0x2C is not 0, a call:
//    add.w r7, r5, r4, lsl #5; adds r7, #0x10; ldr r0, [r7, #0x1c]; cbz; adds r4, #1; ldrh r0, [r5, #0xc]; cmp r0, r4;
//    bgt: 8 instructions a round whose word is 0.
// Done for the rounds that go round again, as many as fit: stopping at the head before a round that finds the entry
// (0x1004E0E2) or whose word is not 0 (0x1004E3C6), before an entry not memory in one page, and before the round that
// leaves the loop (the code's). Leaves the last round's r0 / r6 (r7, r0), the index, the flags of the last cmp.
// The verify build does one round.
__attribute__((noinline)) static uint32_t nat_scan(const Native *f, NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t n = 0, k = 0, max = budget / 11, i, cnt, base, ra = 0, rb = 0;
    if (cpu.itstate) return 0;
#ifdef ARM_NATIVE_VERIFY
    max = 1;
#endif
    if (!f->src) {
        uint32_t key1 = cpu.r[1], key2 = cpu.r[4];
        base = cpu.r[3]; i = cpu.r[2]; cnt = cpu.r[5];
        while (n < max && (int32_t)cnt > (int32_t)(i + 1)) {
            uint32_t e = base + (i << 5) + 0x10;
            const uint8_t *p = (e & 1) ? 0 : nat_rp(e + 2, 4);
            if (!p) break;
            uint32_t h4 = LD16(p + 2), h2 = LD16(p);
            if (h4 == key1 && h2 == key2) break;            // the round that finds it: the code's
            ra = e; rb = h4 == key1 ? h2 : h4; k += h4 == key1 ? 11 : 8;
            i++; n++;
        }
        if (!n) return 0;
        uint32_t d = cnt - i;
        NL_NZ(d); NL_CV(cnt >= i, ((cnt ^ i) & (cnt ^ d)) >> 31);
        NL_R(0, ra); NL_R(6, rb); NL_R(2, i); NL_R(15, f->pc);
    } else {
        base = cpu.r[5]; i = cpu.r[4];
        const uint8_t *cp = (base & 1) ? 0 : nat_rp(base + 0xc, 2);
        if (!cp) return 0;
        cnt = LD16(cp);
        while (n < max && (int32_t)cnt > (int32_t)(i + 1)) {
            uint32_t e = base + (i << 5) + 0x10;
            const uint8_t *p = ((e + 0x1c) & 3) ? 0 : nat_rp(e + 0x1c, 4);
            if (!p || LD32(p)) break;
            ra = e; i++; n++; k += 8;
        }
        if (!n) return 0;
        uint32_t d = cnt - i;
        NL_NZ(d); NL_CV(cnt >= i, ((cnt ^ i) & (cnt ^ d)) >> 31);
        NL_R(0, cnt); NL_R(7, ra); NL_R(4, i); NL_R(15, f->pc);
    }
    if (k > budget) return 0;
#ifdef ARM_NATIVE_VERIFY
    o->k = k;
#endif
    return k;
#else
    (void)f; (void)budget;
    return 0;
#endif
}

// The earlier Pix (v3; README "A second ROM"): four loops of its game step that walk an array of objects and skip those
// whose flag bit 0 is clear (40 and 60 entries a step in the room, 3 and 18 of them in use): in 0x100419B0 three loops
// over [r4 + 0xFC] (0x1AC bytes an entry, the count [r4 + 0xF4], the index r5): f->src 0 at 0x100419C0 (ldrb +4; lsls r1,
// r1, #0x1f; beq), 1 at 0x100419EA and 0x10041A14 (ldrh r1, +4; lsls r2, r1, #0x1f; beq); in 0x100442BC one loop over
// [r4 + 0x34] (0x1B0 bytes an entry, the count [r4 + 0x28], the index r6, the entry in r5): f->src 2 at 0x100442E0 (ldrb
// r0, +4; lsls r0, r0, #0x1f; beq). Each skipped round is 11 instructions (the entry's address, the flag, beq, adds, ldr
// the count, cmp, bgt). Done here from the loop's head: the rounds that skip and go round again, as many as fit, stopping
// at the head; a round with the bit set, or the round that leaves the loop, is the code's. No stores; registers as such a
// round leaves them (src 0: r0 the count, r1 0; src 1: r0 the count, r1 the halfword, r2 0; src 2: r0 the count, r1 the
// array, r5 the entry), the index, the flags of cmp count, index. Declines: the object's two words or an entry's flag not
// memory, an IT block, the budget. The verify build does one round.
static uint32_t nat_oscan3(const Native *f, NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    if (cpu.itstate || budget < 11) return 0;
    uint32_t v = f->src, r4 = cpu.r[4], ri = v == 2 ? 6 : 5, i = cpu.r[ri], k = 0, n = 0, ent = 0, fl = 0, lfl = 0;
    uint32_t pa = r4 + (v == 2 ? 0x34u : 0xfcu), pc = r4 + (v == 2 ? 0x28u : 0xf4u);
    if ((pa & 3) || (pc & 3)) return 0;
    const uint8_t *ap = nat_rp(pa, 4), *cp = nat_rp(pc, 4);
    if (!ap || !cp) return 0;
    uint32_t arr = LD32(ap), cnt = LD32(cp), max = budget / 11;
#ifdef ARM_NATIVE_VERIFY
    max = 1;
#endif
    while (n < max) {
        uint32_t e = v == 2 ? arr + ((i * 27u) << 4) : arr + ((i * 0x6bu) << 2);
        if (v == 1) {
            if ((e + 4) & 1) break;
            const uint8_t *p = nat_rp(e + 4, 2);
            if (!p) break;
            fl = LD16(p);
        } else {
            const uint8_t *p = nat_rp(e + 4, 1);
            if (!p) break;
            fl = *p;
        }
        if (fl & 1) break;                              // the entry is in use: the code's round
        if (!((int32_t)cnt > (int32_t)(i + 1))) break;  // the round that leaves the loop: the code's
        ent = e; lfl = fl; i++; n++; k += 11;
    }
    if (!n) return 0;
    uint32_t d = cnt - i;
    NL_NZ(d); NL_CV(cnt >= i, ((cnt ^ i) & (cnt ^ d)) >> 31);
    NL_R(0, cnt); NL_R(ri, i);
    if (v == 0) NL_R(1, 0);
    else if (v == 1) { NL_R(1, lfl); NL_R(2, 0); }
    else { NL_R(1, arr); NL_R(5, ent); }
    NL_R(15, f->pc);
#ifdef ARM_NATIVE_VERIFY
    o->k = k;
#endif
    return k;
#else
    (void)f; (void)budget;
    return 0;
#endif
}

// 0x1004C26C, in 0x1004C224 (the scene tree's walk: menus opening and closing, the fridge, the stats page; 49 to 65 nodes
// a rebuild), reached by the recursive call's return or by the branch around it: seven calls of 0x1004D616 for the node's
// items at r4 + 0x18, + 0x40, ... + 0x108 (0x28 apart), each `mov r1, r8; add.w r0, r4, #off; bl`. 0x1004D616's common way,
// when the item's bytes +1 and +0 are 0 (28 instructions): push.w {r0, r1, r4-r11, lr}; sub sp, #4; str 0 at [sp];
// item +0x20 = item +0x14 (adds r0, r7, r6 with r6 0), item +0x24 = r1; pop.w {r1-r11, pc} (r1 = 0, r2 = the item, r3 =
// r8). Done for the seven at once when all seven take that way: 217 instructions, the items' stores in order, the last
// call's stack words, r0 = the last item's +0x14, r1 0, r2 the last item, r3 r8, lr 0x1004C2B3, N Z of the last adds (C
// V 0), pc 0x1004C2B2. Declines: any item another way, the items (r4 + 0x18 .. + 0x130) not plain writable RAM in one
// page or meeting the 48 stack bytes, the stack unaligned, across a page or not plain writable RAM, an IT block, the budget.
static inline __attribute__((always_inline)) uint32_t nat_node7_r(const NatRom *NR, NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t S = cpu.r[13], r4 = cpu.r[4], r8 = cpu.r[8], k = 217, v = 0;
    if (cpu.itstate || (S & 3) || (r4 & 3) || k > budget) return 0;
    if ((S - 48) >> 12 != (S - 1) >> 12 || nat_ovl(r4 + 0x18, 0x118, S - 48, 48)) return 0;
    uint8_t *st = nat_wp(S - 48, 48), *ip = nat_wp(r4 + 0x18, 0x118);
    if (!st || !ip) return 0;
    for (int i = 0; i < 7; i++) if (ip[0x28 * i] | ip[0x28 * i + 1]) return 0;
    uint32_t last = r4 + 0x108;
#ifdef ARM_NATIVE_VERIFY
    for (int i = 0; i < 7; i++) {
        uint8_t *it = ip + 0x28 * i; uint32_t a = r4 + 0x18 + 0x28 * i;
        nat_log_w(a + 0x20, LD32(it + 0x14), 4); nat_log_w(a + 0x24, r8, 4);
    }
    nat_log_w(S - 48, 0, 4); nat_log_w(S - 44, last, 4); nat_log_w(S - 40, r8, 4);
    for (int j = 0; j < 8; j++) nat_log_w(S - 36 + 4 * j, cpu.r[4 + j], 4);
    nat_log_w(S - 4, NR->node_ret, 4);
    v = LD32(ip + 0x28 * 6 + 0x14);
    o->k = k;
#else
    for (int i = 0; i < 7; i++) { uint8_t *it = ip + 0x28 * i; ST32(it + 0x20, LD32(it + 0x14)); ST32(it + 0x24, r8); }
    v = LD32(ip + 0x28 * 6 + 0x14);
    ST32(st, 0); ST32(st + 4, last); ST32(st + 8, r8);
    for (int j = 0; j < 8; j++) ST32(st + 12 + 4 * j, cpu.r[4 + j]);
    ST32(st + 44, NR->node_ret);
#endif
    NL_NZ(v); NL_CV(0, 0);
    NL_R(0, v); NL_R(1, 0); NL_R(2, last); NL_R(3, r8); NL_R(14, NR->node_ret); NL_R(15, NR->node_ret - 1);
    return k;
#else
    (void)budget;
    return 0;
#endif
}
__attribute__((noinline)) static uint32_t nat_node7(NatOut *o, uint32_t budget) { return nat_node7_r(&NR_PARTY, o, budget); }
__attribute__((noinline)) static uint32_t nat_node73(NatOut *o, uint32_t budget) { return nat_node7_r(&NR_V3, o, budget); }

// 0x17EA (boot ROM): the look-up in a 16-entry cache of small blocks (palettes: 8 or 32 bytes), most of 0x1784's share
// of the park's meeting, the menus and the friend cards (8 calls a frame there, 8 rounds a call). push.w {r4-fp, ip, lr};
// r4 = 0x30005158; the request at r4 + 0x380: a halfword h (its top 5 bits t), a byte b at + 0x382, a pointer p at + 0x384;
// for t 0 or 1 the entries at 0x30003158 (44 bytes each, 16): an entry in use (halfword +0 not 0) whose word +4 equals the
// request's word +0x380 is compared by memcmp (0x7838) with the request's data, p + (b << 2(t + 1)) * 2, n = 2 << 2(t + 1)
// bytes, against the entry's + 0xC; equal: return (i << 8) & 0xFFFF through pop.w {r4-fp, ip, pc}; else the next entry.
// The first free entry is noted in r6 on the way (the count). Done whole from the entry when an entry matches (the usual
// case): r0 the result, r1 to r3 from the last memcmp (as 0x202E's native models it), lr 0x185F, N Z of memcmp's last
// flag-setting (0 and 1; C 0 for words, 1 for bytes; V 0), the 40 pushed bytes and memcmp's push {r4, lr} below them, pc
// the caller's lr. Declines (nothing written): t above 1, no entry matches (the code then fills a free one), an IT block,
// the stack unaligned or across a page or not plain RAM, the table, the request or the data not memory in one page or
// meeting the 48 stack bytes, a return the core must make, the budget.
// The addresses are a NatRom's (pc_tab, pc_r4 = r4's value, pc_req = r4 + 0x380, pc_ret = lr after the memcmp call). A
// table that runs across a page end (v3's at 0x30002F4C) is read from its two pages, the entry that lies across the end
// (v3's fifth) from a copy of its 44 bytes; the Party's lies in one page, so its instance has neither.
static inline __attribute__((always_inline)) uint32_t nat_pcache_r(const NatRom *NR, NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    const uint32_t PCC_TAB = NR->pc_tab, PCC_REQ = NR->pc_req, PCC_TN = 0x2c * 16;
    uint32_t S = cpu.r[13], lr = cpu.r[14], k;
    if (cpu.itstate || !(lr & 1) || (lr & 0xF0000000u) == 0xF0000000u || (S & 3)) return 0;
    if ((S - 48) >> 12 != (S - 1) >> 12) return 0;
    uint8_t *st = nat_wp(S - 48, 48);
    const uint8_t *req = nat_rp(PCC_REQ, 8), *p2 = 0;
    const uint32_t n1 = (PCC_TAB & 0xfff) + PCC_TN <= 4096 ? PCC_TN : 4096 - (PCC_TAB & 0xfff);    // the bytes in its first page
    const uint8_t *p1 = nat_rp(PCC_TAB, n1);            // (each page's part: pages do not move)
    if (n1 < PCC_TN && p1) p2 = nat_rp(PCC_TAB + n1, PCC_TN - n1);
    if (!st || !p1 || (n1 < PCC_TN && !p2) || !req || nat_ovl(PCC_TAB, PCC_TN, S - 48, 48) || nat_ovl(PCC_REQ, 8, S - 48, 48)) return 0;
    uint32_t h = LD16(req), t = h >> 11, kw = LD32(req);
    if (t > 1) return 0;
    uint32_t sh = 2 * (1 + t), n = 2u << sh, src = LD32(req + 4) + (((uint32_t)req[2] << sh) << 1);
    if ((src & 0xfff) > 4096 - n || nat_ovl(src, n, S - 48, 48)) return 0;
    const uint8_t *key = nat_rp(src, n);
    if (!key) return 0;
    k = (t ? 13 : 11) + 1;                              // the entry's 11 (13 for t 1: cmp.w, bne); movs r5, #0
    uint32_t r0 = 1, r1 = 0, r2 = 0, r3 = 0, c = 0, i;
    uint32_t x0 = cpu.r[0], x1 = cpu.r[1], x2 = cpu.r[2], x3 = cpu.r[3], called = 0;   // (a miss: r0..r3 as the last entry leaves them)
    int r6 = -1;
    for (i = 0; i < 16; i++) {
        uint32_t off = 0x2c * i;
        uint8_t ebuf[0x2c];                             // (an entry across the page end: its bytes from both pages)
        const uint8_t *e;
        if (off + 0x2c <= n1) e = p1 + off;
        else if (off >= n1) e = p2 + (off - n1);
        else { memcpy(ebuf, p1 + off, n1 - off); memcpy(ebuf + (n1 - off), p2, off + 0x2c - n1); e = ebuf; }
        k += 5;                                         // add.w, add.w, add.w, ldrh, cbz
        if (!LD16(e)) { k += 2 + (r6 < 0) + 3; if (r6 < 0) r6 = (int)i; x0 = 0; x1 = PCC_TAB + 0x2c * i; continue; }    // cmp r6; bge; (mov); adds; cmp; blt
        k += 5;                                         // adds r2; ldr; ldr; cmp; bne
        if (LD32(e + 4) != kw) { k += 3; x0 = kw; x1 = PCC_TAB + 0x2c * i; x2 = x1 + 4; x3 = LD32(e + 4); continue; }
        k += 13;                                        // the arguments, bl 0x7838
        called = 1;
        uint32_t q = PCC_TAB + 0x2c * i + 0xc;
        const uint8_t *nk = e + 0xc;
        k += 4;                                         // orr.w, push, lsls, bne
        if (!((src | q) & 3)) {                         // words
            uint32_t j = 0;
            while (j < n / 4 && LD32(key + 4 * j) == LD32(nk + 4 * j)) j++;
            if (j == n / 4) { k += 7 * j + 5; r0 = 0; r1 = q + n; r2 = 0; r3 = LD32(nk + n - 4); c = 0; }
            else {
                uint32_t a = __builtin_bswap32(LD32(key + 4 * j)), b = __builtin_bswap32(LD32(nk + 4 * j));
                k += 7 * (j + 1) + 6; r0 = a > b ? 1 : 0xffffffffu; r1 = b; r2 = n - 4 * (j + 1); r3 = LD32(nk + 4 * j);
            }
        } else {                                        // bytes, two a round
            uint32_t b = 0;
            while (b < n && key[b] == nk[b]) b++;
            if (b == n) { k += 3 + 10 * (n / 2) + 2; r0 = r3 = 0; r1 = q + n; r2 = 0; c = 1; }
            else { k += 3 + 10 * (b >> 1) + ((b & 1) ? 8 : 4) + 2; r0 = r3 = (uint32_t)key[b] - nk[b]; r1 = q + b + 1; r2 = n - 2 * (b >> 1); }
        }
        k += 1;                                         // cbnz r0
        if (!r0) break;
        k += 3;                                         // adds r5; cmp; blt
        x0 = r0; x1 = r1; x2 = r2; x3 = r3;
        if (k > budget) return 0;
    }
    if (i == 16) {
        // No entry matches: the code fills the first free one (none: another way). Where the ROM's table says so
        // (pc_fill), done up to the fill's first instruction after cmp r6, #0; blt: the 40 pushed bytes (memcmp's push
        // below them if it was called), r0..r3 as the last entry left them, r4 .. fp as the code has them there (r5 16,
        // r6 the free entry, r7 2, r8 1, sb 0xFFFF, sl the table, fp the request), lr memcmp's return or the caller's,
        // sp 40 below, the flags of cmp r6, #0.
        if (!NR->pc_fill || r6 < 0) return 0;
        k += 2;
        if (k > budget) return 0;
#ifdef ARM_NATIVE_VERIFY
        for (int j = 0; j < 9; j++) nat_log_w(S - 40 + 4 * j, cpu.r[4 + j], 4);
        nat_log_w(S - 4, lr, 4);
        if (called) { nat_log_w(S - 48, NR->pc_r4, 4); nat_log_w(S - 44, NR->pc_ret, 4); }
        o->k = k;
#else
        for (int j = 0; j < 9; j++) ST32(st + 8 + 4 * j, cpu.r[4 + j]);
        ST32(st + 44, lr);
        if (called) { ST32(st, NR->pc_r4); ST32(st + 4, NR->pc_ret); }
#endif
        NL_NZ((uint32_t)r6); NL_CV(1, 0);
        NL_R(0, x0); NL_R(1, x1); NL_R(2, x2); NL_R(3, x3); NL_R(4, NR->pc_r4); NL_R(5, 16); NL_R(6, (uint32_t)r6); NL_R(7, 2);
        NL_R(8, 1); NL_R(9, 0xffffu); NL_R(10, PCC_TAB); NL_R(11, PCC_REQ); NL_R(13, S - 40);
        NL_R(14, called ? NR->pc_ret : lr); NL_R(15, NR->pc_fill);
        return k;
    }
    k += 2;                                             // and.w r0, sb, r5, lsl #8; pop.w
    if (k > budget) return 0;
#ifdef ARM_NATIVE_VERIFY
    for (int j = 0; j < 9; j++) nat_log_w(S - 40 + 4 * j, cpu.r[4 + j], 4);
    nat_log_w(S - 4, lr, 4); nat_log_w(S - 48, NR->pc_r4, 4); nat_log_w(S - 44, NR->pc_ret, 4);
    o->k = k;
#else
    for (int j = 0; j < 9; j++) ST32(st + 8 + 4 * j, cpu.r[4 + j]);
    ST32(st + 44, lr); ST32(st, NR->pc_r4); ST32(st + 4, NR->pc_ret);
#endif
    NL_NZ(0); NL_CV(c, 0);
    NL_R(0, (i << 8) & 0xffffu); NL_R(1, r1); NL_R(2, r2); NL_R(3, r3); NL_R(14, NR->pc_ret); NL_R(15, lr & ~1u);
    return k;
#else
    (void)budget;
    return 0;
#endif
}
__attribute__((noinline)) static uint32_t nat_pcache(NatOut *o, uint32_t budget) { return nat_pcache_r(&NR_PARTY, o, budget); }
__attribute__((noinline)) static uint32_t nat_pcache3(NatOut *o, uint32_t budget) { return nat_pcache_r(&NR_V3, o, budget); }

// 0x1006AF84: fills two of the picture unit's line tables with a ramp (the egg screen's background, every frame: 128 rounds,
// 12% of that screen). r0 picks a pair of pointers from the table at 0x10081980 (A = [+8 r0], B = [+8 r0 + 4]), r1 the
// value, r2 the step's kind (0: + r3 / 4, 1: + r3 / 2, 3: + r3, 4: + r3 * 2, else none), r3 the step, the stacked word
// the count n. Each round (r4 from n down to 1): strh r1 to A; r4 odd: strh ((r1 >> 8) & 0xFF00) | r5 to B and r5 = 0,
// r4 even: r5 |= (r1 >> 16) & 0xFF; then the step. Done whole: the stores in order through the core's halfword store (the
// unit's memory is plain RAM, noted pages included), the pushed {r4-r7, lr}, r0 B's end, r1 the value, flags of the last
// cmp r4, #0 (Z C), pc the caller's lr. Declines: a count above 4096, a pointer pair not readable, A's or B's stores not
// all inside the unit's memory (0x40051000..0x40057FFF), the stack unaligned, across a page, not plain RAM or meeting the
// stores, an IT block, a return the core must make, the budget.
static inline __attribute__((always_inline)) uint32_t nat_ramp_r(const NatRom *NR, NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t S = cpu.r[13], lr = cpu.r[14], k;
    if (cpu.itstate || !(lr & 1) || (lr & 0xF0000000u) == 0xF0000000u || (S & 3)) return 0;
    if ((S - 20) >> 12 != (S - 1) >> 12 || (S & 0xfff) > 4092) return 0;
    uint8_t *st = nat_wp(S - 20, 20);
    const uint8_t *arg = nat_rp(S, 4), *tp = nat_rp(NR->ramp_tab + cpu.r[0] * 8, 8);
    if (!st || !arg || !tp) return 0;
    uint32_t n = LD32(arg), A = LD32(tp), B = LD32(tp + 4), nodd = (n + 1) / 2, r1 = cpu.r[1], r2 = cpu.r[2], r3 = cpu.r[3], dk;
    if (n > 4096) return 0;
    if (A < 0x40051000u || A + 2 * n > 0x40058000u || B < 0x40051000u || B + 2 * nodd > 0x40058000u) return 0;
    dk = r2 == 0 ? 3 : r2 == 1 ? 5 : r2 == 3 ? 7 : r2 == 4 ? 9 : 7;
    k = 8 + 2 + n * (3 + 3 + dk) + nodd * 6 + (n - nodd) * 2 + 1;
    if (k > budget) return 0;
#ifdef ARM_NATIVE_VERIFY
    nat_log_w(S - 20, cpu.r[4], 4); nat_log_w(S - 16, cpu.r[5], 4); nat_log_w(S - 12, cpu.r[6], 4); nat_log_w(S - 8, cpu.r[7], 4);
    nat_log_w(S - 4, lr, 4);
#else
    ST32(st, cpu.r[4]); ST32(st + 4, cpu.r[5]); ST32(st + 8, cpu.r[6]); ST32(st + 12, cpu.r[7]); ST32(st + 16, lr);
#endif
    uint32_t r5 = 0, a = A, b = B;
    for (uint32_t r4 = n; r4; r4--) {
#ifdef ARM_NATIVE_VERIFY
        nat_log_w(a, r1 & 0xffff, 2);
#else
        wr16(a, r1);
#endif
        a += 2;
        if (r4 & 1) {
            uint32_t v = (0xff00u & (r1 >> 8)) | r5;
#ifdef ARM_NATIVE_VERIFY
            nat_log_w(b, v & 0xffff, 2);
#else
            wr16(b, v);
#endif
            b += 2; r5 = 0;
        } else r5 |= (r1 >> 16) & 0xff;
        if (r2 == 0) r1 += r3 >> 2; else if (r2 == 1) r1 += r3 >> 1; else if (r2 == 3) r1 += r3; else if (r2 == 4) r1 += r3 << 1;
    }
#ifdef ARM_NATIVE_VERIFY
    o->k = k;
#endif
    NL_NZ(0); NL_CV(1, 0);
    NL_R(0, b); NL_R(1, r1); NL_R(15, lr & ~1u);
    return k;
#else
    (void)budget;
    return 0;
#endif
}
__attribute__((noinline)) static uint32_t nat_ramp(NatOut *o, uint32_t budget) { return nat_ramp_r(&NR_PARTY, o, budget); }
__attribute__((noinline)) static uint32_t nat_ramp3(NatOut *o, uint32_t budget) { return nat_ramp_r(&NR_V3, o, budget); }

// 0x1004D616 called on its own (not from the node's block at 0x1004C26C): its common way, when the item r0's bytes +1 and
// +0 are 0 (28 instructions, 108 calls a frame in the rocket game's take-off): push.w {r0, r1, r4-r11, lr}; sub sp, #4;
// [sp] = 0; item +0x20 = item +0x14 (adds, C V 0); item +0x24 = r1; pop.w {r1-r11, pc}: r0 the value, r1 0, r2 the item,
// r3 r1, pc lr. Declines: either byte not 0, the item's bytes +0 .. +0x28 not plain RAM in one page or meeting the 48
// stack bytes, the stack unaligned or across a page or not plain RAM, an IT block, a return the core must make, the budget.
__attribute__((noinline)) static uint32_t nat_d616(NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t S = cpu.r[13], lr = cpu.r[14], it = cpu.r[0], r1 = cpu.r[1], k = 28;
    if (cpu.itstate || !(lr & 1) || (lr & 0xF0000000u) == 0xF0000000u || (S & 3) || k > budget) return 0;
    if ((S - 48) >> 12 != (S - 1) >> 12 || nat_ovl(it, 0x28, S - 48, 48)) return 0;
    uint8_t *st = nat_wp(S - 48, 48), *ip = nat_wp(it, 0x28);
    if (!st || !ip || ip[0] | ip[1]) return 0;
    uint32_t v = LD32(ip + 0x14);
#ifdef ARM_NATIVE_VERIFY
    nat_log_w(it + 0x20, v, 4); nat_log_w(it + 0x24, r1, 4);
    nat_log_w(S - 48, 0, 4); nat_log_w(S - 44, it, 4); nat_log_w(S - 40, r1, 4);
    for (int j = 0; j < 8; j++) nat_log_w(S - 36 + 4 * j, cpu.r[4 + j], 4);
    nat_log_w(S - 4, lr, 4);
    o->k = k;
#else
    ST32(ip + 0x20, v); ST32(ip + 0x24, r1);
    ST32(st, 0); ST32(st + 4, it); ST32(st + 8, r1);
    for (int j = 0; j < 8; j++) ST32(st + 12 + 4 * j, cpu.r[4 + j]);
    ST32(st + 44, lr);
#endif
    NL_NZ(v); NL_CV(0, 0);
    NL_R(0, v); NL_R(1, 0); NL_R(2, it); NL_R(3, r1); NL_R(15, lr & ~1u);
    return k;
#else
    (void)budget;
    return 0;
#endif
}

// 0x10047A5E, the game's reading of the camera picture's colour (EXPLORE: it decides what the walk finds; 3.75 million
// instructions in one call, a freeze of 3 frames on the board): for each pixel of a window of an RGB565 picture (r7 the
// picture, r8 its stride in pixels, r9 / r11 the window's x / y offset, [sp+0x44] / [sp+0x48] its width and height) it
// asks the mask object r10 (if not 0) through 0x1006B3AA -> 0x2B6C (with 0x257C) whether the pixel counts, turns it into
// hue, saturation and value with 0x100478C4, sorts that into the first of the 13 ranges at 0x1007AD60 that holds it (7
// halfwords an entry: min / max three times, then a class; none: class 8), counts the class in 9 halfwords at [sp], and
// feeds the watchdog (0x10045EE8 -> 0x1006B1DE: 0x5AFA55AA into 0x4000800C). Done here a pixel at a time from the inner
// loop's head 0x10047A82 (reached by the blt at 0x10047B1E): the rounds that go round again (also into the next row), as
// many as fit, stopping at the head; the round that leaves the loops is the code's. Every instruction counted as the code
// takes it (the mask's piece loop, its found path by pixel format, the colour conversion's branches, the range search);
// the stores as the last round leaves them (the stack words below sp, the hue / saturation / value halfwords, the
// counts); registers and flags as at the head (cmp r5, r0); the watchdog's stores, all to one register and with the same
// value and no effect besides the stored word in this machine, as one store through the core's own path, with the epoch
// stepped once for each. Declines: the stack unaligned or [sp-36, sp+0x4C) not plain RAM in one page, the range table
// or a class above 8, the mask object (word aligned, 0x1C bytes), its header, its pieces (more than 8, odd, across a
// page) or the 0xBCBC size table not memory or meeting what the rounds write ([sp-36, sp+0x1A)), the picture odd, the
// watchdog register a page of memory, an IT block, the budget; a round whose picture or mask pixels are not memory or meet
// those writes is left to the code. The verify build does one round.
#define COL_HEAD 0x10047a82u
#define COL_TAB 0x1007ad60u
#define COL_MAXP 8
typedef struct { uint16_t lo0[13], hi0[13], lo1[13], hi1[13], lo2[13], hi2[13]; uint8_t cls[13]; } ColT;   // (kept small: the board's stack)
typedef struct { int32_t x, y, w, h; uint32_t f, mode, row, kb; } ColPc;
typedef struct { uint32_t on, h12, h14, n; ColPc p[COL_MAXP]; } ColM;
typedef struct { uint32_t pg, lo; const uint8_t *p; } ColRd;     // a page of reads; lo: the start of the 0x3E bytes written
#ifdef ARM_PAGED_MEM
// a halfword the code reads (a even): 0 = not memory or among what the rounds write
static inline int col_rd16(ColRd *c, uint32_t a, uint32_t *v) {
    if (a - c->lo < 0x3e || c->lo - a < 2) return 0;
    if ((a & ~0xfffu) != c->pg) {
        const uint8_t *p = nat_rp(a & ~0xfffu, 4096);
        if (!p) return 0;
        c->pg = a & ~0xfffu; c->p = p;
    }
    *v = LD16(c->p + (a & 0xfff));
    return 1;
}
// 0x2B6C (from its push to its pop, 0x257C included) for the pixel (x, y): the result and the instructions; r2, r3, ip and
// lr as it leaves them when the result is 0 (only then do they reach the head). 0 = a read the code makes is not plain.
static inline int col_mask(const ColM *M, ColRd *c, uint32_t x, uint32_t y, uint32_t *k, uint32_t *res, uint32_t *r2, uint32_t *r3, uint32_t *rip, uint32_t *rlr) {
    int32_t ip = (int16_t)(x - M->h12), r8 = (int16_t)(y - M->h14);
    uint32_t kk = 31;
    for (uint32_t i = 0; i < M->n; i++) {
        const ColPc *q = &M->p[i];
        kk += q->kb + 3;
        if (q->x - (q->w >> 1) > ip) { kk += 6; continue; }
        kk += 3;
        if (q->x + (q->w >> 1) <= ip) { kk += 6; continue; }
        kk += 3;
        if (q->y - (q->h >> 1) > r8) { kk += 6; continue; }
        kk += 3;
        if (q->y + (q->h >> 1) <= r8) { kk += 5; continue; }
        // found (0x2C10). Here ip - (x - w / 2) and r8 - (y - h / 2) are 0 or more (the tests above) and w, h powers of two
        // (8 << n, perhaps times 4), so the code's remainders (sdiv, mls, its bge taken) are those & (w - 1), & (h - 1)
        int32_t xm = (ip - (q->x - (q->w >> 1))) & (q->w - 1), ym = (r8 - (q->y - (q->h >> 1))) & (q->h - 1);
        kk += 6 + 2 + 7 + 2 + 14 + (q->f >> 15) + 6;
        uint32_t idx = (uint32_t)q->w * (uint32_t)ym + (uint32_t)xm, v, s, A, B, C;
        *rip = (uint32_t)ym; *r3 = q->f << 30; *rlr = (q->f >> 6) & 3;      // ubfx lr, sb, #6, #2 (0x2BBE)
        switch (q->mode) {
        case 0:
            if (!col_rd16(c, q->row + (((idx >> 3) & 0x0fffffffu) << 1), &v)) return 0;
            s = (uint32_t)xm & 7; kk += 7 + 2;
            *res = (v >> (2 * s)) & 3; *r2 = s;
            break;
        case 1:
            if (!col_rd16(c, q->row + (((idx >> 2) & 0x0fffffffu) << 1), &v)) return 0;
            s = (uint32_t)xm & 3; kk += 2 + 5 + (s == 0 ? 2 : s == 1 ? 4 : s == 2 ? 6 : 9);
            *res = (v >> (4 * s)) & 15; *r2 = s;
            break;
        case 2: {
            uint32_t g = ((idx + (idx << 1)) << 1) / 48 * 3, t = q->row + (g << 1);
            if (!col_rd16(c, t, &A) || !col_rd16(c, t + 2, &B) || !col_rd16(c, t + 4, &C)) return 0;
            A = ((A >> 8) | (A << 8)) & 0xffff; B = ((B >> 8) | (B << 8)) & 0xffff; C = ((C >> 8) | (C << 8)) & 0xffff;
            s = (uint32_t)xm & 3; kk += 4 + 22 + (s == 2 ? 4 : 2);
            *res = s == 0 ? A >> 10 : s == 1 ? (A >> 4) & 0x3f : s == 2 ? ((A & 15) << 2) | (B >> 14) : (B >> 8) & 0x3f;
            *r2 = A; *r3 = C;
            break; }
        default:
            kk += 5; *res = 0xffffffffu; *r2 = idx;
        }
        *k = kk + 3;
        return 1;
    }
    *k = kk + 3; *res = 0xffffffffu; *r2 = *r3 = *rip = *rlr = 0;   // (not found: -1, its r2 r3 ip never reach the head)
    return 1;
}
// 0x100478C4 for the pixel v: hue, saturation, value (as stored) and its instructions (push to pop)
static inline uint32_t col_hsv(uint32_t v, int32_t *H, int32_t *Sa, int32_t *V) {
    int32_t R = (int32_t)((v & 0xf800) >> 8), G = (int32_t)((v & 0x7e0) >> 3), B = (int32_t)((v & 31) << 3), mn, mx, h = 0, r5;
    uint32_t k = 10;
    if (R < G) { k += 4; mn = B < R ? B : R; } else if (B < G) { k += 4; mn = B; } else { k += 3; mn = G; }
    k += 2;
    if (R > G) { k += 4; mx = B > R ? B : R; } else if (B > G) { k += 4; mx = B; } else { k += 3; mx = G; }
    k += 3;
    if (R == G) k += 2;
    if (R != G || G != B) {
        k += 2;
        if (R >= G && (k += 2, R >= B)) { k += 7; h = (int16_t)(60 * (G - B) / (mx - mn)); }
        else {
            k += 2;
            if (G >= B && (k += 2, G >= R)) { k += 8; h = (int16_t)(60 * (B - R) / (mx - mn) + 120); }
            else { k += 7; h = (int16_t)(60 * (R - G) / (mx - mn) + 240); }
        }
    }
    k += 2;
    if (h < 0) { k += 2; r5 = h + 360; } else { k += 3; r5 = h % 360; }
    *H = (int16_t)r5;
    k += 2;
    if (mx) { k += 3; *Sa = 255 * (mx - mn) / mx; } else { k += 2; *Sa = 0; }
    *V = mx;
    return k + 4;
}
// the range search (0x10047AAC .. the branch to 0x10047B08): the entry it stops at (13: none) and the class
static inline uint32_t col_class(const ColT *T, int32_t h, int32_t s, int32_t v, uint32_t *idx, uint32_t *cls) {
    uint32_t k = 4;
    for (uint32_t i = 0; i < 13; i++) {
        if (h < (int32_t)T->lo0[i]) { k += 8; continue; }
        if (h > (int32_t)T->hi0[i]) { k += 12; continue; }
        if (s < (int32_t)T->lo1[i]) { k += 16; continue; }
        if (s > (int32_t)T->hi1[i]) { k += 19; continue; }
        if (v < (int32_t)T->lo2[i]) { k += 23; continue; }
        if (v > (int32_t)T->hi2[i]) { k += 26; continue; }
        *idx = i; *cls = T->cls[i];
        return k + 26;
    }
    *idx = 13; *cls = 8;
    return k;
}
#endif
ARM_COLD __attribute__((noinline)) static uint32_t nat_colour(NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t S = cpu.r[13];
    if (budget < 100) return 0;                         // (no round is shorter than 107)
    if (cpu.itstate || (S & 3) || ((S - 36) >> 12) != ((S + 0x4b) >> 12)) return 0;
    uint8_t *st = nat_wp(S - 36, 36 + 0x4c);
    const uint8_t *tp = nat_rp(COL_TAB, 13 * 14);
    if (!st || !tp || nat_ovl(COL_TAB, 13 * 14, S - 36, 0x3e) || ptr(0x4000800cu, 4)) return 0;
    st += 36;
    uint32_t W = LD32(st + 0x44), Hh = LD32(st + 0x48), mk = cpu.r[10];
    uint32_t x = cpu.r[5], y = cpu.r[6], base = cpu.r[7], stride = cpu.r[8], x0 = cpu.r[9], y0 = cpu.r[11];
    if (base & 1) return 0;
    ColT T;
    for (int i = 0; i < 13; i++) {
        const uint8_t *e = tp + 14 * i;
        T.lo0[i] = LD16(e); T.hi0[i] = LD16(e + 2); T.lo1[i] = LD16(e + 4); T.hi1[i] = LD16(e + 6);
        T.lo2[i] = LD16(e + 8); T.hi2[i] = LD16(e + 10);
        if (LD16(e + 12) > 8) return 0;
        T.cls[i] = (uint8_t)LD16(e + 12);
    }
    ColRd c = {1, S - 36, 0};
    ColM M; M.on = mk != 0; M.n = 0; M.h12 = M.h14 = 0;
    if (M.on) {
        if (mk & 3) return 0;
        const uint8_t *op = nat_rp(mk, 0x1c), *bt = nat_rp(0xbcbcu, 32);
        if (!op || !bt || nat_ovl(mk, 0x1c, S - 36, 0x3e) || nat_ovl(0xbcbcu, 32, S - 36, 0x3e)) return 0;
        uint32_t hd = LD32(op), pbase = LD32(op + 4), dbase = LD32(op + 0xc), fr = LD16(op + 0x18) & 0x1ff;
        M.h12 = LD16(op + 0x12); M.h14 = LD16(op + 0x14);
        const uint8_t *hp = nat_rp(hd + 2, 2);
        if (!hp || nat_ovl(hd + 2, 2, S - 36, 0x3e)) return 0;
        uint32_t n = (uint32_t)hp[0] * hp[1], pb = pbase + ((fr * n) << 3);
        if (n > COL_MAXP) return 0;
        M.n = n;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t pa = pb + 8 * i;
            const uint8_t *pp = nat_rp(pa, 8);
            if ((pa & 1) || !pp || nat_ovl(pa, 8, S - 36, 0x3e)) return 0;
            ColPc *q = &M.p[i];
            uint32_t f = LD16(pp + 6), sz, r5;
            q->x = (int16_t)LD16(pp + 2); q->y = (int16_t)LD16(pp + 4); q->f = f; q->mode = f & 3;
            q->w = (int16_t)(8u << ((f >> 4) & 3)); q->h = (int16_t)(8u << ((f >> 6) & 3));
            if (f & 0x8000) { q->w = (int16_t)(q->w << 2); q->h = (int16_t)(q->h << 2); }
            q->kb = 12 + ((f >> 15) << 2);
            sz = LD16(bt + ((f >> 6) & 3) * 8 + ((f >> 4) & 3) * 2);
            r5 = sz * (((f & 3) + 1) << 1);
            if (f & 0x8000) r5 <<= 4;
            q->row = LD16(pp) * r5 + dbase;
        }
    }
    uint16_t cn[9];
    for (int i = 0; i < 9; i++) cn[i] = LD16(st + 2 * i);
    uint32_t k = 0, nr = 0, np = 0, kw = 0;
#ifdef ARM_NATIVE_VERIFY
    uint32_t nmax = 1;
#else
    uint32_t nmax = 0xffffffffu;
#endif
    // the last round: its pixel address, x, y, whether it passed; the registers it leaves; the last pass's h / s / v
    uint32_t la = 0, lx = 0, ly = 0, lp = 0, l1 = 0, l2 = 0, l3 = 0, l4 = 0, l12 = 0, l14 = 0;
    int32_t hh = 0, hs = 0, hv = 0;
    uint32_t lastv = 0xffffffffu, lastk = 0, lidx = 0, lcls = 0; int32_t lh = 0, ls = 0, lv = 0;
    while (nr < nmax) {
        uint32_t a = base + (((y + y0) * stride + (x + x0)) << 1), kr = 6, res = 0xffffffffu, m2 = 0, m3 = 0, mip = 0, mlr = 0, km;
        if (M.on) {
            if (!col_mask(&M, &c, x, y, &km, &res, &m2, &m3, &mip, &mlr)) break;
            kr += 8 + km;
        }
        uint32_t pass = res != 0, pv = 0, kpass = 0, idx = 0, cls = 0, kwr = 0;
        int32_t h = 0, s = 0, v = 0;
        if (pass) {
            if (!col_rd16(&c, a, &pv)) break;
            if (pv != lastv) {
                lastk = col_hsv(pv, &lh, &ls, &lv);
                lastk += col_class(&T, lh, (int16_t)ls, (int16_t)lv, &lidx, &lcls);
                lastv = pv;
            }
            h = lh; s = ls; v = lv; idx = lidx; cls = lcls; kpass = lastk;
            kr += kpass + 35;
            kwr = kr - 9;                               // the watchdog's str: 4 more to its pop, then 5 to the head
        } else kr += 5;
        uint32_t nx = (uint32_t)(int16_t)(x + 1), ny = y;
        if (!((int32_t)nx < (int32_t)W)) {
            ny = (uint32_t)(int16_t)(y + 1);
            if (!((int32_t)ny < (int32_t)Hh) || !(0 < (int32_t)W)) break;
            nx = 0; kr += 10;
        }
        if (kr > budget - k) break;
        // the round, as it leaves things
        la = a; lx = x; ly = y; lp = pass;
        if (pass) {
            uint32_t c2 = (uint32_t)cn[cls] + 1;
            cn[cls] = (uint16_t)c2;
            hh = h; hs = s; hv = v;
            l1 = 0; l2 = c2; l3 = (uint32_t)(int32_t)(int16_t)h; l4 = idx; l12 = COL_TAB; l14 = 0x1006b1efu;
            kw = k + kwr;
            np++;
        } else { l1 = 0; l2 = m2; l3 = m3; l4 = a; l12 = mip; l14 = mlr; }
        x = nx; y = ny; k += kr; nr++;
    }
    if (!nr) return 0;
    // the stores as the last rounds leave them
    for (int i = 0; i < 9; i++) if (cn[i] != LD16(st + 2 * i)) {
#ifdef ARM_NATIVE_VERIFY
        nat_log_w(S + 2 * i, cn[i], 2);
#else
        ST16(st + 2 * i, cn[i]);
#endif
    }
    uint32_t w[9]; int w0 = 0, w1 = 9;
    if (lp) {
        w[0] = la; w[1] = lx; w[2] = ly; w[3] = cpu.r[7]; w[4] = cpu.r[8];
        w[5] = l4; w[6] = lx; w[7] = ly; w[8] = 0x10047b17u;
        if (!M.on) w0 = 5;
    } else {
        w[0] = la; w[1] = lx; w[2] = ly; w[3] = cpu.r[7]; w[4] = cpu.r[8]; w[5] = cpu.r[9]; w[6] = cpu.r[10]; w[7] = cpu.r[11];
        w[8] = 0x10047aa3u;
    }
    for (int i = w0; i < w1; i++) NL_ST32(st - 36 + 4 * i, S - 36 + 4 * i, w[i]);
    if (np) {
#ifdef ARM_NATIVE_VERIFY
        nat_log_w(S + 0x14, (uint32_t)hh & 0xffff, 2); nat_log_w(S + 0x16, (uint32_t)hs & 0xffff, 2); nat_log_w(S + 0x18, (uint32_t)hv & 0xffff, 2);
        o->reads = np;
#else
        ST16(st + 0x14, hh); ST16(st + 0x16, hs); ST16(st + 0x18, hv);
        uint32_t left0 = left;                          // the watchdog: one store through the core's way (as the last
        left = budget - kw;                             // one, at its time), the epoch stepped for every one
        wr32(0x4000800cu, 0x5afa55aau);
        left = left0;
        cpu.epoch += np - 1; counts[ARM_COUNT_HW_WRITE] += np - 1;
#endif
    }
    uint32_t d = x - W;
    NL_R(0, W); NL_R(1, l1); NL_R(2, l2); NL_R(3, l3); NL_R(4, l4); NL_R(5, x); NL_R(6, y); NL_R(12, l12); NL_R(14, l14);
    NL_NZ(d); NL_CV(x >= W, ((x ^ W) & (x ^ d)) >> 31);  // cmp r5, r0
    NL_R(15, COL_HEAD);
#ifdef ARM_NATIVE_VERIFY
    o->k = k;
#endif
    return k;
#else
    (void)budget;
    return 0;
#endif
}

// The earlier Pix (v3): its reading of the camera picture's colour, 0x1003EF0E (the set-up's photo of yourself: 16384
// pixels in 3 frames of 1.28 million instructions), is another routine than the Party's 0x10047A5E, so this native is
// written for v3's code (README "A second ROM"): the same frame (push.w {r4-fp, lr}; sub sp, #0x1c; width / height at
// [sp+0x44] / [sp+0x48], 9 counts at [sp], hue / saturation / value at [sp+0x14]), other registers (r4 x, r5 y, r6 the
// picture, r8 its stride, sb / fp the window's x / y, sl the mask object, r7 the pixel's address), the same mask call
// (0x100625E6 -> 0x2C22 with 0x2688: the Party's 0x2B6C but for three things, col_mask3) and colour conversion
// (0x1003ED74, the Party's 0x100478C4 instruction for instruction: col_hsv), then no table: fixed tests (col_class3)
// give the class (7: saturation <= 45 and value >= 100; 8: saturation <= 128 and value <= 100; else by hue: 0 above 330
// or up to 30, then 31..90, 91..150, 151..210, 211..255, 256..285, 286..330 for 1 to 6; none counted otherwise), and no
// watchdog call. Done here from the inner loop's head 0x1003EF32 (reached by the blt at 0x1003EFEC) as nat_colour does:
// the rounds that go round again (into the next row too), as many as fit, stopping at the head; the stores as the last
// round leaves them (the mask's push and the colour conversion's push below sp, the hue / saturation / value halfwords,
// the counts), registers and flags as at the head (cmp r4, r0). Declines as nat_colour (but for the watchdog); the
// verify build does one round.
#define COL3_HEAD 0x1003ef32u
#define COL3_SZ 0xbd68u                                 // v3's piece size table (the Party's 0xBCBC, the same 32 bytes)
#ifdef ARM_PAGED_MEM
// 0x2C22 for the pixel (x, y), as col_mask but: the found path's size-table address one instruction shorter (13 for 14);
// the 2-bit and 4-bit pixels taken from the other end of each byte (pixel s at bits 2 (s ^ 3), 4 (s ^ 1)); the way out
// when no piece holds the pixel 2 instructions (mov r0, r1; pop), with ip (x - +0x12, as a halfword) as it leaves it
// (in v3 ip reaches the loop's head after a counted pixel).
static inline int col_mask3(const ColM *M, ColRd *c, uint32_t x, uint32_t y, uint32_t *k, uint32_t *res, uint32_t *r2, uint32_t *r3, uint32_t *rip, uint32_t *rlr) {
    int32_t ip = (int16_t)(x - M->h12), r8 = (int16_t)(y - M->h14);
    uint32_t kk = 31;
    for (uint32_t i = 0; i < M->n; i++) {
        const ColPc *q = &M->p[i];
        kk += q->kb + 3;
        if (q->x - (q->w >> 1) > ip) { kk += 6; continue; }
        kk += 3;
        if (q->x + (q->w >> 1) <= ip) { kk += 6; continue; }
        kk += 3;
        if (q->y - (q->h >> 1) > r8) { kk += 6; continue; }
        kk += 3;
        if (q->y + (q->h >> 1) <= r8) { kk += 5; continue; }
        int32_t xm = (ip - (q->x - (q->w >> 1))) & (q->w - 1), ym = (r8 - (q->y - (q->h >> 1))) & (q->h - 1);
        kk += 6 + 2 + 7 + 2 + 13 + (q->f >> 15) + 6;
        uint32_t idx = (uint32_t)q->w * (uint32_t)ym + (uint32_t)xm, v, s, A, B, C;
        *rip = (uint32_t)ym; *r3 = q->f << 30; *rlr = (q->f >> 6) & 3;
        switch (q->mode) {
        case 0:
            if (!col_rd16(c, q->row + (((idx >> 3) & 0x0fffffffu) << 1), &v)) return 0;
            s = (uint32_t)xm & 7; kk += 7 + 2;
            *res = (v >> (2 * (s ^ 3))) & 3; *r2 = s;
            break;
        case 1:
            if (!col_rd16(c, q->row + (((idx >> 2) & 0x0fffffffu) << 1), &v)) return 0;
            s = (uint32_t)xm & 3; kk += 2 + 5 + (s == 0 ? 2 : s == 1 ? 4 : s == 2 ? 6 : 9);
            *res = (v >> (4 * (s ^ 1))) & 15; *r2 = s;
            break;
        case 2: {
            uint32_t g = ((idx + (idx << 1)) << 1) / 48 * 3, t = q->row + (g << 1);
            if (!col_rd16(c, t, &A) || !col_rd16(c, t + 2, &B) || !col_rd16(c, t + 4, &C)) return 0;
            A = ((A >> 8) | (A << 8)) & 0xffff; B = ((B >> 8) | (B << 8)) & 0xffff; C = ((C >> 8) | (C << 8)) & 0xffff;
            s = (uint32_t)xm & 3; kk += 4 + 22 + (s == 2 ? 4 : 2);
            *res = s == 0 ? A >> 10 : s == 1 ? (A >> 4) & 0x3f : s == 2 ? ((A & 15) << 2) | (B >> 14) : (B >> 8) & 0x3f;
            *r2 = A; *r3 = C;
            break; }
        default:
            kk += 5; *res = 0xffffffffu; *r2 = idx;
        }
        *k = kk + 3;
        return 1;
    }
    *k = kk + 2; *res = 0xffffffffu; *r2 = *r3 = *rlr = 0; *rip = (uint32_t)ip;     // (r2 r3 lr never reach the head)
    return 1;
}
// v3's class tests (0x1003EF5C up to the count, or to 0x1003EFE4 when none): the instructions, the class (9: none), r1
static inline uint32_t col_class3(int32_t h, int32_t s, int32_t v, uint32_t r1in, uint32_t *cls, uint32_t *r1) {
    static const struct { int16_t lo; uint8_t lim, c; } R[5] = {{0x1f, 0x3b, 1}, {0x5b, 0x3b, 2}, {0x97, 0x3b, 3}, {0xd3, 0x2c, 4}, {0x100, 0x1d, 5}};
    uint32_t k = 3;                                     // ldrsh r0 (s); cmp #0x2d; bgt
    *r1 = r1in;
    if (!(s > 0x2d)) {
        k += 3; *r1 = (uint32_t)v;                      // ldrsh r1 (v); cmp #0x64; blt
        if (!(v < 0x64)) { *cls = 7; return k + 2; }    // movs; b
    }
    k += 2;                                             // cmp r0, #0x80; bgt
    if (!(s > 0x80)) {
        k += 3;                                         // ldrsh r0 (v); cmp #0x64; bgt
        if (!(v > 0x64)) { *cls = 8; return k + 2; }
    }
    k += 3;                                             // ldrsh r0 (h); cmp #0x14a; bgt
    if (h > 0x14a) { *cls = 0; return k + 2; }
    k += 2;                                             // cmp #0x1e; bgt
    if (!(h > 0x1e)) { *cls = 0; return k + 2; }
    for (int i = 0; i < 5; i++) {
        k += 3; *r1 = (uint32_t)(h - R[i].lo);          // sub.w r1; cmp; bhi
        if ((uint32_t)(h - R[i].lo) <= R[i].lim) { *cls = R[i].c; return k + 2; }
    }
    k += 3;                                             // sub.w r0, #0x11e; cmp #0x2c; bhi
    if ((uint32_t)(h - 0x11e) <= 0x2c) { *cls = 6; return k + 1; }     // movs r0, #6 (then the count)
    *cls = 9;
    return k;
}
#endif
ARM_COLD __attribute__((noinline)) static uint32_t nat_colour3(NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t S = cpu.r[13];
    if (budget < 60) return 0;
    if (cpu.itstate || (S & 3) || ((S - 36) >> 12) != ((S + 0x4b) >> 12)) return 0;
    uint8_t *st = nat_wp(S - 36, 36 + 0x4c);
    if (!st) return 0;
    st += 36;
    uint32_t W = LD32(st + 0x44), Hh = LD32(st + 0x48), mk = cpu.r[10];
    uint32_t x = cpu.r[4], y = cpu.r[5], base = cpu.r[6], stride = cpu.r[8], x0 = cpu.r[9], y0 = cpu.r[11];
    if (base & 1) return 0;
    ColRd c = {1, S - 36, 0};
    ColM M; M.on = mk != 0; M.n = 0; M.h12 = M.h14 = 0;
    if (M.on) {
        if (mk & 3) return 0;
        const uint8_t *op = nat_rp(mk, 0x1c), *bt = nat_rp(COL3_SZ, 32);
        if (!op || !bt || nat_ovl(mk, 0x1c, S - 36, 0x3e) || nat_ovl(COL3_SZ, 32, S - 36, 0x3e)) return 0;
        uint32_t hd = LD32(op), pbase = LD32(op + 4), dbase = LD32(op + 0xc), fr = LD16(op + 0x18) & 0x1ff;
        M.h12 = LD16(op + 0x12); M.h14 = LD16(op + 0x14);
        const uint8_t *hp = nat_rp(hd + 2, 2);
        if (!hp || nat_ovl(hd + 2, 2, S - 36, 0x3e)) return 0;
        uint32_t n = (uint32_t)hp[0] * hp[1], pb = pbase + ((fr * n) << 3);
        if (n > COL_MAXP) return 0;
        M.n = n;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t pa = pb + 8 * i;
            const uint8_t *pp = nat_rp(pa, 8);
            if ((pa & 1) || !pp || nat_ovl(pa, 8, S - 36, 0x3e)) return 0;
            ColPc *q = &M.p[i];
            uint32_t f = LD16(pp + 6), sz, r5;
            q->x = (int16_t)LD16(pp + 2); q->y = (int16_t)LD16(pp + 4); q->f = f; q->mode = f & 3;
            q->w = (int16_t)(8u << ((f >> 4) & 3)); q->h = (int16_t)(8u << ((f >> 6) & 3));
            if (f & 0x8000) { q->w = (int16_t)(q->w << 2); q->h = (int16_t)(q->h << 2); }
            q->kb = 12 + ((f >> 15) << 2);
            sz = LD16(bt + ((f >> 6) & 3) * 8 + ((f >> 4) & 3) * 2);
            r5 = sz * (((f & 3) + 1) << 1);
            if (f & 0x8000) r5 <<= 4;
            q->row = LD16(pp) * r5 + dbase;
        }
    }
    uint16_t cn[9];
    for (int i = 0; i < 9; i++) cn[i] = LD16(st + 2 * i);
    uint32_t k = 0, nr = 0;
#ifdef ARM_NATIVE_VERIFY
    uint32_t nmax = 1;
#else
    uint32_t nmax = 0xffffffffu;
#endif
    // the last round: its pixel address, x, y, whether it passed; the registers it leaves; the last pass's h / s / v
    uint32_t la = 0, lx = 0, ly = 0, lp = 0, l1 = 0, l2 = 0, l3 = 0, l12 = cpu.r[12], l14 = 0, np = 0;
    int32_t hh = 0, hs = 0, hv = 0;
    uint32_t lastv = 0xffffffffu, lastk = 0; int32_t lh = 0, ls = 0, lv = 0;
    while (nr < nmax) {
        uint32_t a = base + (((y + y0) * stride + (x + x0)) << 1), kr = 6, res = 0xffffffffu, m2 = 0, m3 = 0, mip = l12, mlr = 0, km;
        if (M.on) {
            if (!col_mask3(&M, &c, x, y, &km, &res, &m2, &m3, &mip, &mlr)) break;
            kr += 8 + km;
        }
        uint32_t pass = res != 0, pv = 0, cls = 9, r1 = 0;
        if (pass) {
            if (!col_rd16(&c, a, &pv)) break;
            if (pv != lastv) { lastk = col_hsv(pv, &lh, &ls, &lv); lastv = pv; }
            kr += 3 + lastk;                            // add r1, sp, #0x14; mov r0, r7; bl; the conversion
            kr += col_class3((int16_t)lh, (int16_t)ls, (int16_t)lv, S + 0x14, &cls, &r1);
            if (cls < 9) kr += 3;                       // ldrh; adds; strh
            kr += 5;                                    // adds r4; sxth; ldr; cmp; blt
        } else kr += 6;                                 // b 0x1003EFE4, then the same five
        uint32_t nx = (uint32_t)(int16_t)(x + 1), ny = y;
        if (!((int32_t)nx < (int32_t)W)) {
            ny = (uint32_t)(int16_t)(y + 1);
            if (!((int32_t)ny < (int32_t)Hh) || !(0 < (int32_t)W)) break;
            nx = 0; kr += 10;
        }
        if (kr > budget - k) break;
        // the round, as it leaves things
        la = a; lx = x; ly = y; lp = pass;
        if (pass) {
            uint32_t c2 = 0;
            if (cls < 9) { c2 = (uint32_t)cn[cls] + 1; cn[cls] = (uint16_t)c2; }
            hh = lh; hs = ls; hv = lv;
            l1 = r1; l2 = cls < 9 ? c2 : (uint32_t)(int32_t)(int16_t)lh; l3 = (pv & 0xf800) >> 8; l12 = mip; l14 = 0x1003ef5du;
            np++;
        } else { l1 = 0; l2 = m2; l3 = m3; l12 = mip; l14 = mlr; }
        x = nx; y = ny; k += kr; nr++;
    }
    if (!nr) return 0;
    for (int i = 0; i < 9; i++) if (cn[i] != LD16(st + 2 * i)) {
#ifdef ARM_NATIVE_VERIFY
        nat_log_w(S + 2 * i, cn[i], 2);
#else
        ST16(st + 2 * i, cn[i]);
#endif
    }
    // the stack words below sp as the last round leaves them: the mask's push.w {r4-fp, lr} at S-36 (lr 0x1003EF53), and
    // for a counted pixel the colour conversion's push {r4-r6, lr} over its last four (lr 0x1003EF5D)
    uint32_t w[9] = {lx, ly, base, la, cpu.r[8], cpu.r[9], cpu.r[10], cpu.r[11], 0x1003ef53u};
    int w0 = M.on ? 0 : 5;
    if (lp) { w[5] = lx; w[6] = ly; w[7] = base; w[8] = 0x1003ef5du; }
    for (int i = w0; i < 9; i++) NL_ST32(st - 36 + 4 * i, S - 36 + 4 * i, w[i]);
    if (np) {
#ifdef ARM_NATIVE_VERIFY
        nat_log_w(S + 0x14, (uint32_t)hh & 0xffff, 2); nat_log_w(S + 0x16, (uint32_t)hs & 0xffff, 2); nat_log_w(S + 0x18, (uint32_t)hv & 0xffff, 2);
#else
        ST16(st + 0x14, hh); ST16(st + 0x16, hs); ST16(st + 0x18, hv);
#endif
    }
    uint32_t d = x - W;
    NL_R(0, W); NL_R(1, l1); NL_R(2, l2); NL_R(3, l3); NL_R(4, x); NL_R(5, y); NL_R(7, la); NL_R(12, l12); NL_R(14, l14);
    NL_NZ(d); NL_CV(x >= W, ((x ^ W) & (x ^ d)) >> 31);  // cmp r4, r0
    NL_R(15, COL3_HEAD);
#ifdef ARM_NATIVE_VERIFY
    o->k = k;
#endif
    return k;
#else
    (void)budget;
    return 0;
#endif
}

// 0x1004637A in 0x10046372 (before a camera picture is taken, and on the way out of EXPLORE: the wait for the next camera
// strip, whose line interrupt's driver sets the byte at 0x30000720; 1.28 million instructions a frame for 3 to 5 frames):
// ldrb r0, [r4]; cmp r0, #0; beq 0x1004637A, 3 instructions a round. Nothing but the CPU writes memory inside a run (the
// camera, scaler and DMA models write at the machine's events and at hardware writes), and the CPU is in this loop, so
// while the byte is 0 every round goes round again until the next event: as many as fit (at least 10; the verify build
// one), at the head (reached by the beq). r0 0, the flags of cmp r0, #0. Declines: the byte not 0 (the code leaves), [r4]
// not plain memory, an IT block, the budget.
static inline __attribute__((always_inline)) uint32_t nat_waitb_r(const NatRom *NR, NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    if (cpu.itstate) return 0;
    const uint8_t *p = nat_rp(cpu.r[4], 1);
    if (!p || *p) return 0;
    uint32_t n = budget / 3;
#ifdef ARM_NATIVE_VERIFY
    if (n > 1) n = 1;
#else
    if (n < 10) return 0;
#endif
    if (!n) return 0;
    NL_R(0, 0); NL_NZ(0); NL_CV(1, 0); NL_R(15, NR->waitb_head);
#ifdef ARM_NATIVE_VERIFY
    o->k = 3 * n;
#endif
    return 3 * n;
#else
    (void)budget;
    return 0;
#endif
}
__attribute__((noinline)) static uint32_t nat_waitb(NatOut *o, uint32_t budget) { return nat_waitb_r(&NR_PARTY, o, budget); }
__attribute__((noinline)) static uint32_t nat_waitb3(NatOut *o, uint32_t budget) { return nat_waitb_r(&NR_V3, o, budget); }

// The CPU clock switch (Party 0x10047CF8, v3 0xD1A; called with the new clock in MHz when a scene needs another clock:
// CONNECT > DOWNLOAD, PLAYDATE > INVITE, GIFTS > RECEIVE and their way out among them) waits twice, back to back, while
// the confirm jingle plays (README "Download codes", Set L31):
// - for the jingle's end, feeding the watchdog (Party 0x10047D14: bl 0x10045EE8; bl 0x10047E42; cmp r0, #0; beq 0x10047D14;
//   v3 0xD36: the same through the stubs 0x9644 -> 0x1003D408 and 0x9720 -> 0x1003F1DA). The melody test loads the note
//   player's pointer (Party 0x3000310C, v3 0x30002F00) and returns 1 when it is 0. A round: the call, the stub, the
//   watchdog (NatRom wd_*: its store of 0x5AFA55AA into 0x4000800C the (1 + stub + wd_st)th instruction), the call, the
//   stub, ldr, ldr, cmp, beq, movs r0, #0, bx lr, cmp, beq: 33 instructions (v3 31). The pointer is RAM that only the
//   CPU writes, and the CPU is in this loop (the note player runs from a FreeRTOS software timer, so after a tick), so
//   while it is not 0 every round goes round again until the next event: as many as fit (the verify build one), at the
//   head (reached by the beq), as nat_waitb does. Left as the last round leaves them: r0 0, r1 as the watchdog leaves it
//   (wd_r1), lr after the melody test's call, ip the stub's (v3), the flags of cmp r0, #0 (N 0 Z 1 C 1 V 0), the
//   watchdog's push below sp ({r4, r5, r6, lr} / {r4, lr}, lr after its call); the watchdog's stores, to a register that
//   only keeps what is written, as one store through the core's own path at the last one's time with the epoch stepped
//   for each (as nat_colour). Declines: the pointer 0 (the code leaves) or not memory, an IT block, the stack unaligned or
//   its push not plain RAM in one page or meeting the pointer, the watchdog register memory, the budget under a round.
// - for the display's blanking (+0xB4 bit 1 of 0x40050000; the blanking or the end-of-frame flag, pix_hw.c): first while
//   it is set (Party 0x10047D28, v3 0xD4A, bne; f->src 1), then while it is clear (0x10047D30 / 0xD52, beq; f->src 0),
//   each round a call of 0x100712A0 (v3 through the stub 0x9766 -> 0x100684A4: ldr r1, =0x40050094; ldr r0, [r1, #0x20];
//   ubfx r0, r0, #1, #1; bx lr), cmp r0, #0 and the branch: 7 instructions (v3 10), the read the 3rd (6th). The register
//   changes only at the machine's frame points (the run's end), by the CPU's writes (none here) or in an interrupt (an
//   event), and reading it has no effect, so it reads the same in every round until the next event: the rounds that fit
//   are done at once, each counted as a hardware read (the epoch and the read count stepped for each), the last one made
//   through the core's own path at its time; when that read says the loop ends there, it is taken back (the epoch, the
//   count and the cycle count as before) and the code makes it itself. r0 the bit, r1 0x40050094, lr after the call, ip
//   the stub's (v3), the flags of cmp r0, #0. Declines besides: the register memory, an IT block, the budget.
// Both run once in a screen change: ARM_COLD.
#define CS_WD_REG 0x4000800cu
#define CS_VB_REG 0x400500b4u
#ifdef ARM_PAGED_MEM
static inline __attribute__((always_inline)) int cs_hw(uint32_t a) {      // 1 = a goes to the hardware (no memory page)
    int k, ar;
    if (ptr(a, 4)) return 0;
    armmem_lookup(a & ~0xfffu, &k, &ar);
    return k == ARMMEM_NONE;
}
#endif
static inline __attribute__((always_inline)) uint32_t nat_mwait_r(const NatRom *NR, const Native *f, NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    const uint32_t R = 10 + 2 * NR->cs_stub + NR->wd_n, ST = 1 + NR->cs_stub + NR->wd_st, NP = NR->wd_push, H = f->pc;
    uint32_t S = cpu.r[13];
    if (cpu.itstate || (S & 3) || S < 4 * NP || ((S - 4 * NP) >> 12) != ((S - 1) >> 12)) return 0;
    uint8_t *st = nat_wp(S - 4 * NP, 4 * NP);
    const uint8_t *mp = nat_rp(NR->mw_ptr, 4);
    if (!st || !mp || nat_ovl(S - 4 * NP, 4 * NP, NR->mw_ptr, 4) || !LD32(mp) || !cs_hw(CS_WD_REG)) return 0;
    uint32_t n = budget / R;
#ifdef ARM_NATIVE_VERIFY
    if (n > 1) n = 1;
#endif
    if (!n) return 0;
    uint32_t w[4] = {cpu.r[4], cpu.r[5], cpu.r[6], H + 5};     // the watchdog's push: {r4, r5, r6, lr} or {r4, lr}
    if (NP < 4) w[1] = H + 5;
    for (uint32_t i = 0; i < NP; i++) NL_ST32(st + 4 * i, S - 4 * NP + 4 * i, w[i]);
    NL_R(0, 0); NL_R(1, NR->wd_r1); NL_R(14, H + 9);
    if (NR->cs_stub) NL_R(12, NR->mw_ip);
    NL_NZ(0); NL_CV(1, 0); NL_R(15, H);
#ifdef ARM_NATIVE_VERIFY
    o->k = R * n; o->reads = n;
#else
    uint32_t left0 = left;                              // the watchdog: one store through the core's way (as the last
    left = budget - (R * (n - 1) + ST);                 // one, at its time), the epoch stepped for every one
    wr32(CS_WD_REG, 0x5afa55aau);
    left = left0;
    cpu.epoch += n - 1; counts[ARM_COUNT_HW_WRITE] += n - 1;
#endif
    return R * n;
#else
    (void)NR; (void)f; (void)budget;
    return 0;
#endif
}
static inline __attribute__((always_inline)) uint32_t nat_vbwait_r(const NatRom *NR, const Native *f, NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    const uint32_t R = 7 + NR->cs_stub, RD = 3 + NR->cs_stub, H = f->pc;
    if (cpu.itstate || !cs_hw(CS_VB_REG)) return 0;
    uint32_t n = budget / R;
#ifdef ARM_NATIVE_VERIFY
    if (n > 1) n = 1;
#endif
    if (!n) return 0;
    uint64_t cyc0 = cpu.cycles;
#ifndef ARM_NATIVE_VERIFY
    uint32_t left0 = left;
    left = budget - (R * (n - 1) + RD);                 // the last round's read, at its time
#endif
    uint32_t b = (slow_read(CS_VB_REG, 4) >> 1) & 1;
#ifdef ARM_NATIVE_VERIFY
    cpu.epoch--; counts[ARM_COUNT_HW_READ]--; cpu.cycles = cyc0;      // (the code makes its reads itself)
    if (b != f->src) return 0;
    o->k = R * n; o->reads = n;
#else
    left = left0;
    if (b != f->src) {                                  // the loop ends in this round: the code's, as if not read
        cpu.epoch--; counts[ARM_COUNT_HW_READ]--; cpu.cycles = cyc0;
        return 0;
    }
    cpu.epoch += n - 1; counts[ARM_COUNT_HW_READ] += n - 1;
#endif
    NL_R(0, b); NL_R(1, 0x40050094u); NL_R(14, H + 5);
    if (NR->cs_stub) NL_R(12, NR->vb_ip);
    NL_NZ(b); NL_CV(1, 0); NL_R(15, H);
    return R * n;
#else
    (void)NR; (void)f; (void)budget;
    return 0;
#endif
}
ARM_COLD __attribute__((noinline)) static uint32_t nat_mwait(const Native *f, NatOut *o, uint32_t budget) { return nat_mwait_r(&NR_PARTY, f, o, budget); }
ARM_COLD __attribute__((noinline)) static uint32_t nat_mwait3(const Native *f, NatOut *o, uint32_t budget) { return nat_mwait_r(&NR_V3, f, o, budget); }
ARM_COLD __attribute__((noinline)) static uint32_t nat_vbwait(const Native *f, NatOut *o, uint32_t budget) { return nat_vbwait_r(&NR_PARTY, f, o, budget); }
ARM_COLD __attribute__((noinline)) static uint32_t nat_vbwait3(const Native *f, NatOut *o, uint32_t budget) { return nat_vbwait_r(&NR_V3, f, o, budget); }

// 0x100506DC, the integer square root of the signed 64-bit r1:r0 (the octree quantizer's distances, 0x1004F16C / 0x1004F2BC
// / 0x1004F4BE: 63% of the photo's conversion to 8 bits): push {r4, r5, lr}; x below 0 (r1:r0 + 1 carries out of
// adcs r2, r1, #1 after subs r2, r0, #1): -1. Else R = 3 << 30 when r1 >= 2^30, 1 << 30 otherwise (r3 = 0), then for k = 29
// .. 0, unrolled: R += 2^k when x >= R * R (the low 64 bits: umull, mla, mla), R -= 2^k otherwise (64 bits); then R += 1
// when R * R < x; then r1:r0 = x - R * R, and r2 -= 1 (its low word only) when that borrowed. Returns r2 in r0; r3 the
// high word of that R * R; r4, r5 popped. 4 + 3 or 2, then 6 a step and 4 or 3 more (2^29 .. 2^8: mov.w / ldr r4 for
// the constant, the up way with its b), 3 or 2 (2^7 .. 1: adds / subs with an immediate), then 6 + 2, 6 + 1, 2.
static inline __attribute__((always_inline)) uint32_t sq_core(uint32_t x0, uint32_t x1, uint32_t *r1o, uint32_t *r2o, uint32_t *r3o,
                                                             uint32_t *fn, uint32_t *fz, uint32_t *fc, uint32_t *fv) {
    uint64_t x = (uint64_t)x1 << 32 | x0, R;
    uint32_t k = 4;
    uint32_t c0 = x0 >= 1, s = x1 + 1 + c0;
    if ((uint64_t)x1 + 1 + c0 > 0xffffffffu) {          // adcs carried: x is -1 or below
        *r1o = x1; *r2o = s; *r3o = 0;                  // (r3 is not changed on this way: the caller keeps its own)
        *fn = s >> 31; *fz = s == 0; *fc = 1; *fv = (~(x1 ^ 1u) & (x1 ^ s)) >> 31;
        return 0;
    }
    k += 3;                                             // subs r2, r0, #0; sbcs r2, r1, #0x40000000; blo
    if (x1 >= 0x40000000u) { R = 0xc0000000u; k += 3; } else { R = 0x40000000u; k += 2; }
    if (!x1) {                                          // x below 2^32 (the quantizer's): before step b >= 15 R is 2^(b + 1)
        uint32_t r = 0x8000u;                           // >= 2^16, so R * R >= 2^32 > x: those 15 steps go down (9 each);
        k += 15 * 9;                                    // after them R = 2^15 and stays in 1 .. 2^16 - 1: 32-bit arithmetic
        for (int b = 14; b >= 0; b--) {
            if (x0 >= r * r) { r += 1u << b; k += b >= 8 ? 10 : 9; }
            else { r -= 1u << b; k += b >= 8 ? 9 : 8; }
        }
        R = r;
    } else
    for (int b = 29; b >= 0; b--) {
        uint64_t q = R * R;
        if (x >= q) { R += (uint64_t)1 << b; k += b >= 8 ? 10 : 9; }
        else { R -= (uint64_t)1 << b; k += b >= 8 ? 9 : 8; }
    }
    k += 6;
    if (R * R < x) { R += 1; k += 2; }
    uint64_t q = R * R;
    uint32_t q0 = (uint32_t)q, q1 = (uint32_t)(q >> 32), b0 = x0 < q0, d1 = x1 - q1 - b0, r2 = (uint32_t)R;
    k += 6;
    if (x < q) {                                        // sbcs borrowed: subs r2, r2, #1 (its flags)
        uint32_t n2 = r2 - 1;
        *fn = n2 >> 31; *fz = n2 == 0; *fc = r2 >= 1; *fv = ((r2 ^ 1u) & (r2 ^ n2)) >> 31;
        r2 = n2; k += 1;
    } else {                                            // the flags of sbcs r1, r3
        *fn = d1 >> 31; *fz = d1 == 0; *fc = 1; *fv = ((x1 ^ q1) & (x1 ^ d1)) >> 31;
    }
    k += 2;
    *r1o = d1; *r2o = r2; *r3o = q1;
    return k;
}
__attribute__((noinline)) static uint32_t nat_sqrt(NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t sp = cpu.r[13], lr = cpu.r[14];
    if (cpu.itstate || !(lr & 1) || (lr & 0xF0000000u) == 0xF0000000u || (sp & 3)) return 0;
    if (((sp - 12) >> 12) != ((sp - 1) >> 12)) return 0;
    uint8_t *st = nat_wp(sp - 12, 12);
    if (!st) return 0;
    uint32_t r1, r2, r3, fn, fz, fc, fv, k = sq_core(cpu.r[0], cpu.r[1], &r1, &r2, &r3, &fn, &fz, &fc, &fv), r0;
    if (!k) { k = 6; r0 = 0xffffffffu; r3 = cpu.r[3]; } else r0 = r2;
    if (k > budget) return 0;
    NL_ST32(st, sp - 12, cpu.r[4]); NL_ST32(st + 4, sp - 8, cpu.r[5]); NL_ST32(st + 8, sp - 4, lr);
    NL_R(0, r0); NL_R(1, r1); NL_R(2, r2); NL_R(3, r3); NL_R(15, lr & ~1u);
#ifdef ARM_NATIVE_VERIFY
    o->n = fn; o->z = fz; o->c = fc; o->v = fv; o->k = k;
#else
    cpu.n = fn << 31; cpu.z = !fz; cpu.c = fc; cpu.v = fv;
#endif
    return k;
#else
    (void)budget;
    return 0;
#endif
}

// The earlier Pix (v3; README "A second ROM"): two leaf functions its game step calls 13 times a step in the room and
// 6 in the menus, done whole from the call (the Party has them too, 0x10050D46 / 0x10050DAE: not taken here).
// 0x10048146, an integer square root by Newton's steps: r2 = r0; r0 0: return 0 (5 instructions); else rounds of r1 = r2;
// r2 = (r0 / r1 + r1) >> 1 (sdiv, asrs) while r2 < r1 (6 each), then r0 = r1 << 8 (lsls; bx lr). Every register and flag
// as at the return (r1, r2 the last round's; N Z C of lsls, V of the last cmp). Declines: more than 64 rounds, an IT
// block, a return the core must make, the budget.
static uint32_t nat_isqrt3(NatOut *o, uint32_t budget) {
    (void)o;
    uint32_t lr = cpu.r[14], x = cpu.r[0], r1 = cpu.r[1], r2 = x, k = 3, n = 0;
    if (cpu.itstate || !(lr & 1) || (lr & 0xF0000000u) == 0xF0000000u) return 0;
    if (!x) {
        k += 2; if (k > budget) return 0;
        NL_R(0, 0); NL_R(2, 0); NL_NZ(0); NL_CV(1, 0); NL_R(15, lr & ~1u);
#ifdef ARM_NATIVE_VERIFY
        o->k = k;
#endif
        return k;
    }
    uint32_t c = 0, v = 0;
    do {
        r1 = r2;
        int32_t a = (int32_t)x, b = (int32_t)r1;
        uint32_t q = !b ? 0u : (b == -1 && a == INT32_MIN) ? (uint32_t)a : (uint32_t)(a / b);   // sdiv (no division trap)
        r2 = (uint32_t)((int32_t)(q + r1) >> 1);
        uint32_t d = r2 - r1;
        v = ((r2 ^ r1) & (r2 ^ d)) >> 31; c = r2 >= r1;
        k += 6; n++;
        if (n > 64) return 0;
        if (!((int32_t)d < 0) == !v) break;             // blt: N != V
    } while (1);
    k += 2;
    if (k > budget) return 0;
    uint32_t r0 = r1 << 8;
    (void)c;
    NL_R(0, r0); NL_R(1, r1); NL_R(2, r2); NL_NZ(r0); NL_CV((r1 >> 24) & 1, v); NL_R(15, lr & ~1u);
#ifdef ARM_NATIVE_VERIFY
    o->k = k;
#endif
    return k;
}
// 0x100481AE: the index (0 .. 0x400) whose word in the table at 0x10074080 (1025 words, rising) is nearest |r0|, by
// halving [0, 0x400] (r3, r2) from 0x200; the nearer of that index's neighbour; 0x800 - it for r0 below 0. push {r4-r6,
// lr}; the rounds (10 or 11 instructions); the end as the code takes it; pop. Every register and flag as at the return
// (r1 .. r3 by the way out, r4 .. r6 as pushed, the flags of cmp r4, #0), the pushed words. Declines: a table word not
// memory, more than 32 rounds, the stack unaligned, across a page or not plain RAM, an IT block, a return the core must
// make, the budget.
#define BS3_TAB 0x10074080u
static uint32_t nat_bsrch3(NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t S = cpu.r[13], lr = cpu.r[14], x = cpu.r[0], k = 9, n = 0;
    if (cpu.itstate || !(lr & 1) || (lr & 0xF0000000u) == 0xF0000000u || (S & 3)) return 0;
    if ((S - 16) >> 12 != (S - 1) >> 12) return 0;
    uint8_t *st = nat_wp(S - 16, 16);
    if (!st) return 0;
#define BS3_T(i, out) do { uint32_t a_ = BS3_TAB + 4 * (i); const uint8_t *p_ = (a_ & 3) ? 0 : nat_rp(a_, 4); \
        if (!p_ || nat_ovl(a_, 4, S - 16, 16)) return 0; out = LD32(p_); } while (0)
    uint32_t r1 = (int32_t)x < 0 ? 0u - x : x, r2 = 0x400, r3 = 0, r0 = 0x200, r6, t;
    k += (int32_t)x < 0;                                // push, mov, cmp, bge, (rsbs, b | mov), movs, mov.w, asrs, ldr: 9, 10 below 0
    int found = 0;
    for (;;) {
        BS3_T(r0, r6);
        if (++n > 32) return 0;
        if (r6 == r1) { k += 3; found = 1; break; }     // ldr, cmp, beq
        if ((int32_t)r6 <= (int32_t)r1) { r3 = r0 + 1; k += 5; }    // ldr, cmp, beq, ble, add.w
        else { r2 = r0 - 1; k += 6; }                   // ldr, cmp, beq, ble, sub.w, b
        r0 = (uint32_t)((int32_t)(r2 + r3) >> 1); t = r2 - r3;
        k += 5;                                         // add.w, asr.w, sub.w, cmp, bge
        if (!((int32_t)t >= 1)) break;
    }
    (void)found;
    uint32_t v3, d2;
    BS3_T(r0, v3);
    d2 = r1 - v3; k += 3;                               // ldr r3; subs r2; cbz
    if (!d2) { r2 = 0; r3 = v3; }
    else {
        uint32_t nb, w, ni;
        k += 2;                                         // cmp r3, r1; blt
        if ((int32_t)v3 < (int32_t)r1) { ni = r0 + 1; k += 4; }     // adds; ldr; subs; adds
        else { ni = r0 - 1; k += 5; }                   // subs; ldr; subs; subs; b
        BS3_T(ni, w);
        nb = r1 - w; r1 = ni;
        r2 = d2; r3 = nb;
        k += 2; if ((int32_t)r2 < 0) { r2 = 0u - r2; k += 1; }      // cmp r2, #0; bge; (rsbs)
        k += 2; if ((int32_t)r3 < 0) { r3 = 0u - r3; k += 1; }
        k += 2; if (!((int32_t)r2 <= (int32_t)r3)) { r0 = r1; k += 1; }    // cmp r2, r3; ble; (mov r0, r1)
    }
#undef BS3_T
    k += 2;                                             // cmp r4, #0; bge
    if ((int32_t)x < 0) { r0 = 0x800 - r0; k += 1; }    // rsb.w
    k += 1;                                             // pop
    if (k > budget) return 0;
#ifdef ARM_NATIVE_VERIFY
    nat_log_w(S - 16, cpu.r[4], 4); nat_log_w(S - 12, cpu.r[5], 4); nat_log_w(S - 8, cpu.r[6], 4); nat_log_w(S - 4, lr, 4);
    o->k = k;
#else
    ST32(st, cpu.r[4]); ST32(st + 4, cpu.r[5]); ST32(st + 8, cpu.r[6]); ST32(st + 12, lr);
#endif
    NL_R(0, r0); NL_R(1, r1); NL_R(2, r2); NL_R(3, r3); NL_NZ(x); NL_CV(1, 0); NL_R(15, lr & ~1u);
    return k;
#else
    (void)budget;
    return 0;
#endif
}

// 0x1004F4BE, the octree's nearest-colour search for one 15-bit colour (0x1004F712 calls it for each of the 4096 entries
// of the photo's 12-bit colour table; 23% of the conversion besides its square roots): r0 the tree's base T (best distance
// at T + 0x68210, its palette index byte at T + 0x6820C), r1 a node, r2 the colour. A level: push.w {r0-r2, r4-fp, lr};
// sub sp, #0x10; the watchdog (0x10045EE8 -> 0x1006B1DE -> 0x1006B070: 0x5AFA55AA into 0x4000800C, 23 instructions); the
// colour's and the node's fields (+0x26 its corner, +0x28 its centre, 5 bits each, kept at [sp] .. [sp+0xc]); the
// distance sqrt(4 dr^2 + 9 dg^2 + db^2) to the centre through 0x100506DC (sq_core); a better one (best >= it, signed) is
// stored with the node's +0x30; then the eight children (+4 + 16 i + 8 j + 4 l) in order, the first whose cube (the corner
// plus half = 32 >> (+0x25 + 1) times i, j, l, as bytes) holds the colour: none, or a 0 pointer: return; a child with
// children (+0x24 not 0): the next level, by add sp / pop.w / b back to the entry (a tail call; the stack words are the
// same frame again); a leaf of level 4 or more (+0x25): its +0x2C and +0x30 become the best; return (add sp, #0x1c;
// pop.w {r4-fp, pc}). Every instruction counted as the code takes it; the stack words as the last level leaves them (its
// frame, the watchdog's and the square root's pushes below it); registers and flags as at the return (lr and ip are the
// child loop's, r0..r3 by the way out). The watchdog's stores, one a level to one register that only keeps what is
// written, as one store through the core's own path at the last one's time, the epoch stepped for each. Declines: the
// stack unaligned or [sp-80, sp) not plain RAM in one page, the best's 8 bytes not plain RAM, a node's fields not memory, a
// node (0x34 bytes) meeting what the code writes, more than 12 levels, the watchdog register a page of memory, an IT block, a
// return address the code could not return to, the budget.
#define DS_MAXLEV 12
#ifdef ARM_PAGED_MEM
// a field of n bytes (in one page) the code reads: 0 = not memory
static inline int ds_rd(uint32_t a, uint32_t n, uint32_t *v) {
    const uint8_t *p = nat_rp(a, n);
    if (!p) return 0;
    *v = n == 1 ? *p : n == 2 ? LD16(p) : LD32(p);
    return 1;
}
#endif
// Per ROM (NatRom): the watchdog's count and store place, the words it leaves below the square root's push (the Party's
// {r4-r6, lr} at S-80 leaves its r4 there; v3's {r4, lr} at S-72 lies under the square root's push), lr after the square root.
static inline __attribute__((always_inline)) uint32_t nat_desc_r(const NatRom *NR, NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t S = cpu.r[13], ret = cpu.r[14];
    if (cpu.itstate || (S & 3) || ((S - 80) >> 12) != ((S - 1) >> 12)) return 0;
    if (!(ret & 1) || (ret & 0xF0000000u) == 0xF0000000u) return 0;
    uint8_t *st = nat_wp(S - 80, 80);
    uint32_t T = cpu.r[0], node = cpu.r[1], col = cpu.r[2], B = T + 0x6820cu;
    if (!st || (B & 3) || ((B >> 12) != ((B + 7) >> 12)) || nat_plain(0x4000800cu, 4, 0)) return 0;
    uint8_t *bp = nat_wp(B, 8);
    if (!bp || nat_ovl(B, 8, S - 80, 80)) return 0;
    uint32_t best = LD32(bp + 4), bidx = bp[0];
    uint32_t cr = (col >> 10) & 31, cg = (col >> 5) & 31, cb = col & 31;
    uint32_t k = 0, kw = 0, lev = 0;
    uint32_t r0 = 0, r1 = 0, r2 = 0, r3 = 0, ip = 0, lr = 0, fn = 0, fz = 0, fc = 0, fv = 0, nr = 0, ng = 0;
    for (;;) {
        if (++lev > DS_MAXLEV || (node & 3)) return 0;
        if (nat_ovl(node, 0x34, S - 80, 80) || nat_ovl(node, 0x34, B, 8)) return 0;
        uint32_t lo, ce, n25, n30, nb;                  // (a node may lie across two pages: its fields one by one)
        if (!ds_rd(node + 0x26, 2, &lo) || !ds_rd(node + 0x28, 2, &ce) || !ds_rd(node + 0x25, 1, &n25) || !ds_rd(node + 0x30, 1, &n30)) return 0;
        nb = lo & 31;
        nr = (lo >> 10) & 31; ng = (lo >> 5) & 31;
        int32_t dr = (int32_t)((ce >> 10) & 31) - (int32_t)cr, dg = (int32_t)((ce >> 5) & 31) - (int32_t)cg, db = (int32_t)(ce & 31) - (int32_t)cb;
        uint32_t x = (uint32_t)(dr * 2) * (uint32_t)(dr * 2) + (uint32_t)(dg * 3) * (uint32_t)(dg * 3) + (uint32_t)db * (uint32_t)db;
        uint32_t s1, s2, s3, f1, f2, f3, f4;
        k += 4 + NR->wd_st;                             // to the watchdog's store
        kw = k;
        k += (NR->wd_n - NR->wd_st) + 27;               // the rest of it, then to the bl
        uint32_t ks = sq_core(x, (uint32_t)((int32_t)x >> 31), &s1, &s2, &s3, &f1, &f2, &f3, &f4);
        if (!ks) return 0;                              // (x is never below 0 here: 5-bit fields)
        uint32_t dist = s2;
        k += ks + 5;
        if (!((int32_t)best < (int32_t)dist)) { best = dist; bidx = n30; k += 3; }
        uint32_t sh = (n25 + 1u) & 0xff, half = sh >= 32 ? 0 : 0x20u >> sh;     // movs r0, #0x20; adds; lsrs r0, r1
        k += 5;
        // the eight children
        int found = 0; uint32_t child = 0, ci = 0, cj = 0, cl = 0;
        for (uint32_t i = 0; i < 2 && !found; i++) {
            uint32_t r7 = half * i + nr;
            k += 3;
            for (uint32_t j = 0; j < 2 && !found; j++) {
                uint32_t r6 = half * j + ng;
                k += 3;
                for (uint32_t l = 0; l < 2; l++) {
                    uint32_t ipv = half * l + nb, r5 = r7 & 0xff, r8 = r6 & 0xff, lrv = ipv & 0xff;
                    lr = lrv; ip = ipv;
                    k += 6;
                    if (r5 > cr) goto next;
                    k += 3;
                    if (r5 + half <= cr) goto next;
                    k += 3;
                    if (r8 > cg) goto next;
                    ip = r8 + half; k += 3;
                    if (ip <= cg) goto next;
                    ip = cb; k += 3;
                    if (lrv > cb) goto next;
                    ip = lrv + half; k += 4;
                    if (ip <= cb) goto next;
                    found = 1; ci = i; cj = j; cl = l;
                    break;
                next:
                    k += 3;
                }
                if (!found) k += 3;
            }
            if (!found) k += 3;
        }
        if (!found) {                                   // b 0x1004F2B6: r0 = half, r1 = r2 = r3 = 2, the flags of cmp r3, #2
            k += 1;
            r0 = half; r1 = r2 = r3 = 2; fn = 0; fz = 1; fc = 1; fv = 0;
            break;
        }
        uint32_t ca = node + (ci << 4) + (cj << 3) + (cl << 2) + 4;
        if (!ds_rd(ca, 4, &child) || nat_ovl(ca, 4, S - 80, 80) || nat_ovl(ca, 4, B, 8)) return 0;
        k += 6;
        if (!child) {                                   // beq: r0 the slot's address - 4, r1 0, the flags of cmp r1, #0
            k += 1;
            r0 = ca - 4; r1 = 0; r2 = cj; r3 = ci; fn = 0; fz = 1; fc = 1; fv = 0;
            break;
        }
        if (nat_ovl(child, 0x34, S - 80, 80) || nat_ovl(child, 0x34, B, 8)) return 0;
        uint32_t c24, lv, c2c = 0, c30 = 0;
        if (!ds_rd(child + 0x24, 1, &c24)) return 0;
        k += 2;
        if (c24) {                                // the next level (ldr r2; ldr r0; add sp; pop.w; b)
            k += 5;
            node = child;
            continue;
        }
        if (!ds_rd(child + 0x25, 1, &lv)) return 0;
        uint32_t d4 = lv - 4;
        k += 3;
        fn = d4 >> 31; fz = d4 == 0; fc = lv >= 4; fv = 0;
        r0 = lv;
        if (lv < 4) { k += 1; r1 = child; r2 = cj; r3 = ci; break; }
        if ((child & 3) || !ds_rd(child + 0x2c, 4, &c2c) || !ds_rd(child + 0x30, 1, &c30)) return 0;
        best = c2c; bidx = c30;
        r1 = c30; r2 = best; r3 = ci;
        k += 5;
        break;
    }
    k += 2;                                             // add sp, #0x1c; pop.w {r4-fp, pc}
    if (k > budget) return 0;
    // the stores: the best, the stack as the last level leaves it
    if (best != LD32(bp + 4)) NL_ST32(bp + 4, B + 4, best);
#ifdef ARM_NATIVE_VERIFY
    if (bidx != bp[0]) nat_log_w(B, bidx, 1);
#else
    bp[0] = (uint8_t)bidx;
#endif
    uint32_t w[20] = {cpu.r[4], cr, cpu.r[5], NR->ds_sq_ret, cb, cg, ng, nr, T, node, col,
                      cpu.r[4], cpu.r[5], cpu.r[6], cpu.r[7], cpu.r[8], cpu.r[9], cpu.r[10], cpu.r[11], ret};
    for (int i = NR->wd_push > 3 ? 0 : 1; i < 20; i++) NL_ST32(st + 4 * i, S - 80 + 4 * i, w[i]);   // (S-80: the watchdog's r4)
    NL_R(0, r0); NL_R(1, r1); NL_R(2, r2); NL_R(3, r3); NL_R(12, ip); NL_R(14, lr); NL_R(15, ret & ~1u);
#ifdef ARM_NATIVE_VERIFY
    o->n = fn; o->z = fz; o->c = fc; o->v = fv; o->k = k; o->reads = lev;
#else
    cpu.n = fn << 31; cpu.z = !fz; cpu.c = fc; cpu.v = fv;
    uint32_t left0 = left;                              // the watchdog: one store through the core's way (as the last one,
    left = budget - kw;                                 // at its time), the epoch stepped for every one
    wr32(0x4000800cu, 0x5afa55aau);
    left = left0;
    cpu.epoch += lev - 1; counts[ARM_COUNT_HW_WRITE] += lev - 1;
#endif
    return k;
#else
    (void)budget;
    return 0;
#endif
}
ARM_COLD __attribute__((noinline)) static uint32_t nat_desc(NatOut *o, uint32_t budget) { return nat_desc_r(&NR_PARTY, o, budget); }
ARM_COLD __attribute__((noinline)) static uint32_t nat_desc3(NatOut *o, uint32_t budget) { return nat_desc_r(&NR_V3, o, budget); }

// The octree's build from the photo (0x1004F2BC, the loop at 0x1004F2F0): each 15-bit pixel at [r4] (r5 counts the row's
// r8 pixels, uxth; r6 the rows up to sl, uxth, each begun with the watchdog 0x10045EE8, its push at sp-16) is skipped
// when its bit 15 is set, else its 12-bit colour's slot T + 0x68214 + 4 * colour (T = r7) is read: a leaf there gets the
// pixel's distance to its centre (+0x28) through 0x100506DC (sq_core) added to its +0x2C; an empty slot calls 0x1004F16C
// to insert the pixel (the code's: the native stops at the head before such a round). Done here from the loop's head
// 0x1004F2F0 (reached by the blo at 0x1004F37A): the rounds that go round again (into the next row too), as many as fit,
// stopping at the head. 41 instructions and the square root's a pixel, 8 with bit 15, 32 more at a row's end (the
// watchdog's store the 24th). Every read and store made in the code's order on memory (so a later round sees what an
// earlier one wrote); the square root's push (sp-12) as each round makes it, the watchdog's push at each row's end,
// the watchdog's stores as one store through the core's own path at the last one's time with the epoch
// stepped for each. Registers and flags as at the head (cmp r5, r8). Declines: the stack unaligned or [sp-16, sp) not
// plain RAM in one page, the watchdog register memory, an IT block, the budget; a round whose pixel, slot or leaf is not
// plain memory, unaligned, or meets the stack words is left to the code. The verify build does one round.
// Per ROM (NatRom): the loop head, lr after the square root and after the watchdog call, the watchdog's count, store place,
// r1, lr and pushed words (a row's end is 9 instructions besides the watchdog's; its push {r4, r5, r6, lr} or {r4, lr} ends
// at sp; with the shorter push the square root's first word at sp-12 stays).
static inline __attribute__((always_inline)) uint32_t nat_build_r(const NatRom *NR, NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    const uint32_t RE = 9 + NR->wd_n;                   // a row's end: adds, uxth, cmp, blo, bl, the watchdog, movs, b, cmp, blo
    uint32_t S = cpu.r[13];
    if (budget < 8 || cpu.itstate || (S & 3) || ((S - 16) >> 12) != ((S - 1) >> 12)) return 0;
    uint8_t *st = nat_wp(S - 16, 16);
    if (!st || nat_plain(0x4000800cu, 4, 0)) return 0;
    uint32_t r0 = cpu.r[0], r1 = cpu.r[1], r2 = cpu.r[2], r3 = cpu.r[3], r4 = cpu.r[4], r5 = cpu.r[5], r6 = cpu.r[6];
    uint32_t T = cpu.r[7], r8 = cpu.r[8], sb = cpu.r[9], sl = cpu.r[10], fp = cpu.r[11], ip = cpu.r[12], lr = cpu.r[14];
    uint32_t k = 0, nr = 0, nw = 0, kw = 0;
#ifdef ARM_NATIVE_VERIFY
    uint32_t nmax = 1;
#else
    uint32_t nmax = 0xffffffffu;
#endif
    while (nr < nmax) {
        uint32_t n5 = (r5 + 1) & 0xffff, endrow = !(n5 < r8), n6 = r6, kr;
        if (endrow) {
            n6 = (r6 + 1) & 0xffff;
            if (!(n6 < sl) || !(0 < r8)) break;          // leaves the loops (or an empty row follows): the code's
        }
        if ((r4 & 1) || (r4 & 0xfff) == 0xfff || nat_ovl(r4, 2, S - 16, 16)) break;
        const uint8_t *pp = nat_rp(r4, 2);
        if (!pp) break;
        uint32_t v = LD16(pp);
        if (v & 0x8000) {
            kr = 8 + (endrow ? RE : 0);
            if (kr > budget - k) break;
            r0 = v << 16; r2 = v;
        } else {
            uint32_t c12 = ((v >> 3) & 0xf00) | ((v >> 2) & 0xf0) | ((v >> 1) & 15), sa = T + (c12 << 2) + 0x68214u;
            if ((sa & 3) || (sa & 0xfff) > 0xffc || nat_ovl(sa, 4, S - 16, 16)) break;
            const uint8_t *qp = nat_rp(sa, 4);
            if (!qp) break;
            uint32_t leaf = LD32(qp);
            if (!leaf) break;                           // an insert (0x1004F16C): the code's
            if ((leaf & 3) || nat_ovl(leaf + 0x28, 8, S - 16, 16)) break;
            const uint8_t *cp = nat_rp(leaf + 0x28, 2);  // (a leaf may lie across two pages: its two fields apart)
            uint8_t *lp = nat_wp(leaf + 0x2c, 4);
            if (!cp || !lp) break;
            uint32_t ce = LD16(cp), cr = (v >> 10) & 31, cg = (v >> 5) & 31, cb = v & 31;
            int32_t dr = (int32_t)((ce >> 10) & 31) - (int32_t)cr, dg = (int32_t)((ce >> 5) & 31) - (int32_t)cg, db = (int32_t)(ce & 31) - (int32_t)cb;
            uint32_t x = (uint32_t)(dr * 2) * (uint32_t)(dr * 2) + (uint32_t)(dg * 3) * (uint32_t)(dg * 3) + (uint32_t)db * (uint32_t)db;
            uint32_t s1, s2, s3, f1, f2, f3, f4, ks = sq_core(x, (uint32_t)((int32_t)x >> 31), &s1, &s2, &s3, &f1, &f2, &f3, &f4);
            if (!ks) break;
            kr = 41 + ks + (endrow ? RE : 0);
            if (kr > budget - k) break;
            // the round in the code's order: the square root's push, then the leaf's sum
#ifdef ARM_NATIVE_VERIFY
            if (!endrow || NR->wd_push < 3) nat_log_w(S - 12, r4, 4);       // (else the watchdog's push covers them)
            if (!endrow) { nat_log_w(S - 8, r5, 4); nat_log_w(S - 4, NR->bd_sq_ret, 4); }
            uint32_t sum = LD32(lp) + s2;
            nat_log_w(leaf + 0x2c, sum, 4);
#else
            ST32(st + 4, r4); ST32(st + 8, r5); ST32(st + 12, NR->bd_sq_ret);
            uint32_t sum = LD32(lp) + s2;
            ST32(lp, sum);
#endif
            r0 = s2; r1 = sum; r2 = s2; r3 = s3; ip = (ce >> 5) & 31; sb = leaf; fp = sa - 0x214u; lr = NR->bd_sq_ret;
            (void)s1; (void)f1; (void)f2; (void)f3; (void)f4;
        }
        r5 = n5; r4 += 2;
        if (endrow) {                                   // adds r6; uxth; cmp; blo; bl the watchdog (push r4, r5, r6, lr / r4, lr); movs r5, #0; b; cmp; blo
            r6 = n6;
            uint32_t pw[4] = {r4, r5, r6, NR->bd_wd_ret}, np = NR->wd_push;
            if (np < 4) { pw[1] = NR->bd_wd_ret; }      // {r4, lr}
            for (uint32_t i = 0; i < np; i++) {
#ifdef ARM_NATIVE_VERIFY
                nat_log_w(S - 4 * np + 4 * i, pw[i], 4);
#else
                ST32(st + 16 - 4 * np + 4 * i, pw[i]);
#endif
            }
            nw++; kw = k + (kr - RE) + 5 + NR->wd_st;
            r5 = 0; r0 = 0; r1 = NR->wd_r1; lr = NR->wd_lr;
        }
        k += kr; nr++;
    }
    if (!nr) return 0;
    uint32_t d = r5 - r8;
    NL_R(0, r0); NL_R(1, r1); NL_R(2, r2); NL_R(3, r3); NL_R(4, r4); NL_R(5, r5); NL_R(6, r6); NL_R(9, sb); NL_R(11, fp);
    NL_R(12, ip); NL_R(14, lr); NL_R(15, NR->bd_head);
    NL_NZ(d); NL_CV(r5 >= r8, ((r5 ^ r8) & (r5 ^ d)) >> 31);
#ifdef ARM_NATIVE_VERIFY
    o->k = k; o->reads = nw;
#else
    if (nw) {
        uint32_t left0 = left;
        left = budget - kw;
        wr32(0x4000800cu, 0x5afa55aau);
        left = left0;
        cpu.epoch += nw - 1; counts[ARM_COUNT_HW_WRITE] += nw - 1;
    }
#endif
    return k;
#else
    (void)budget;
    return 0;
#endif
}
ARM_COLD __attribute__((noinline)) static uint32_t nat_build(NatOut *o, uint32_t budget) { return nat_build_r(&NR_PARTY, o, budget); }
ARM_COLD __attribute__((noinline)) static uint32_t nat_build3(NatOut *o, uint32_t budget) { return nat_build_r(&NR_V3, o, budget); }

// The photo's pixels into 8 bits (0x1004F712, after its 4096-entry table; the loop at 0x1004F79C): each RGB565 halfword
// at [r6] becomes the byte at T + 0x6C214 + its 12-bit colour (((v >> 3) & fp) | ((v >> 2) & r3) | ((v >> 1) & 15), fp
// = 0xF00, r3 = 0xF0) stored at [r4], or r2 (0) when its bit 15 is set; r0 counts the row's sb pixels (uxth), r7 the
// rows up to sl (uxth), each row begun with the watchdog (0x10045EE8, its push at sp-16). Done here from the loop's head
// 0x1004F79C (reached by the blo at 0x1004F7D4): the rounds that go round again (into the next row too), as many as fit,
// stopping at the head; the round that leaves the loops is the code's. 18 instructions a pixel, 11 with bit 15, 35 more
// at a row's end (the watchdog's store the 24th). Stores: each byte in its place (plain RAM the core writes directly), the
// watchdog's push as the last row's end leaves it, its stores as one store through the core's own path at the last one's
// time with the epoch stepped for each (it only keeps what is written). Registers and flags as at the head (cmp r0, sb).
// Declines: the stack unaligned or [sp-16, sp) not plain RAM in one page, an IT block, the budget; a round whose pixel,
// table byte or output is not plain memory, or whose reads meet the output written here, is left to the code. The verify
// build does one round.
#ifdef ARM_NATIVE_VERIFY
#define PW_ST8(p, a, v) nat_log_w((a), (v), 1)
#else
#define PW_ST8(p, a, v) (*(p) = (uint8_t)(v))
#endif
// Per ROM (NatRom): the loop head, lr after the watchdog call, the watchdog's count, store place, r1, lr, pushed words (a
// row's end is 12 instructions besides the watchdog's).
static inline __attribute__((always_inline)) uint32_t nat_pxw_r(const NatRom *NR, NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    const uint32_t RE = 12 + NR->wd_n;
    uint32_t S = cpu.r[13];
    if (budget < 18 || cpu.itstate || (S & 3) || ((S - 16) >> 12) != ((S - 1) >> 12)) return 0;
    uint8_t *st = nat_wp(S - 16, 16);
    if (!st || nat_plain(0x4000800cu, 4, 0)) return 0;
    uint32_t r0 = cpu.r[0], r1 = cpu.r[1], r2 = cpu.r[2], r3 = cpu.r[3], r4 = cpu.r[4], T = cpu.r[5] + 0x6c214u, r6 = cpu.r[6];
    uint32_t r7 = cpu.r[7], r8 = cpu.r[8], sb = cpu.r[9], sl = cpu.r[10], fp = cpu.r[11], ip = cpu.r[12], lr = cpu.r[14];
    uint32_t k = 0, nr = 0, nw = 0, kw = 0, o0 = r4, w4 = 0, w5 = cpu.r[5], w6 = 0;
#ifdef ARM_NATIVE_VERIFY
    uint32_t nmax = 1;
#else
    uint32_t nmax = 0xffffffffu;
#endif
    if (nat_ovl(S - 16, 16, o0, 1)) return 0;
    while (nr < nmax) {
        uint32_t n0 = (r0 + 1) & 0xffff, endrow = !(n0 < sb), n7 = r7, kr;
        if (endrow) {
            n7 = (r7 + 1) & 0xffff;
            if (!(n7 < sl) || !(0 < sb)) break;          // leaves the loops (or an empty row follows): the code's
        }
        // the pixel
        if ((r6 & 0xfff) == 0xfff) break;
        const uint8_t *sp_ = nat_rp(r6, 2);
        if (!sp_ || (r4 != o0 && nat_ovl(r6, 2, o0, r4 - o0)) || nat_ovl(r6, 2, S - 16, 16)) break;
        uint32_t v = LD16(sp_), b, nip, n8 = r8, n1;
        if (v & 0x8000) { b = r2; nip = v << 16; n1 = v; kr = 11; }
        else {
            nip = ((v >> 3) & fp) | ((v >> 2) & r3) | ((v >> 1) & 15);
            n8 = (v >> 2) & r3;
            uint32_t ta = nip + T;
            const uint8_t *tp = nat_rp(ta, 1);
            if (!tp || (r4 != o0 && nat_ovl(ta, 1, o0, r4 - o0)) || nat_ovl(ta, 1, S - 16, 16)) break;
            b = *tp; n1 = b; kr = 18;
        }
        if (endrow) kr += RE;
        if (kr > budget - k) break;
        uint8_t *dp = nat_wp(r4, 1);
        if (!dp || nat_ovl(r4, 1, S - 16, 16)) break;
        PW_ST8(dp, r4, b);
        r1 = n1; ip = nip; r8 = n8;
        r4 += 1; r6 += 2; r0 = n0;
        if (endrow) {                                   // adds r7; uxth; cmp; blo; bl 0x10045EE8; movs r0 / mov r2 / fp / r3; b; cmp; blo
            r7 = n7; w4 = r4; w6 = r6;
            nw++; kw = k + (kr - RE) + 5 + NR->wd_st;
            r0 = 0; r1 = NR->wd_r1; r2 = 0; fp = 0xf00; r3 = 0xf0; lr = NR->wd_lr;
        }
        k += kr; nr++;
    }
    if (!nr) return 0;
    if (nw) {                                           // the last row end's watchdog push ({r4, r5, r6, lr} or {r4, lr})
        uint32_t w[4] = {w4, w5, w6, NR->pw_wd_ret}, np = NR->wd_push;
        if (np < 4) w[1] = NR->pw_wd_ret;
        for (uint32_t i = 0; i < np; i++) NL_ST32(st + 16 - 4 * np + 4 * i, S - 4 * np + 4 * i, w[i]);
    }
    uint32_t d = r0 - sb;
    NL_R(0, r0); NL_R(1, r1); NL_R(2, r2); NL_R(3, r3); NL_R(4, r4); NL_R(6, r6); NL_R(7, r7); NL_R(8, r8); NL_R(11, fp);
    NL_R(12, ip); NL_R(14, lr); NL_R(15, NR->pw_head);
    NL_NZ(d); NL_CV(r0 >= sb, ((r0 ^ sb) & (r0 ^ d)) >> 31);
#ifdef ARM_NATIVE_VERIFY
    o->k = k; o->reads = nw;
#else
    if (nw) {
        uint32_t left0 = left;                          // the watchdog: one store through the core's way (as the last one,
        left = budget - kw;                             // at its time), the epoch stepped for every one
        wr32(0x4000800cu, 0x5afa55aau);
        left = left0;
        cpu.epoch += nw - 1; counts[ARM_COUNT_HW_WRITE] += nw - 1;
    }
#endif
    return k;
#else
    (void)budget;
    return 0;
#endif
}
ARM_COLD __attribute__((noinline)) static uint32_t nat_pxw(NatOut *o, uint32_t budget) { return nat_pxw_r(&NR_PARTY, o, budget); }
ARM_COLD __attribute__((noinline)) static uint32_t nat_pxw3(NatOut *o, uint32_t budget) { return nat_pxw_r(&NR_V3, o, budget); }

// The shutter's picture of the screen, read back from the panel (0x10047B8C, after its 0x2E command; 3 frames of 1.28
// million instructions a photo): 128 x 128 pixels, each three calls of 0x1006F54C(0) (read 0x400500C0 twice; write back
// the second & 0xFF00; 0x1007270C: read it, write (it & ~7) | 3, a one-byte read transfer; poll bit 0 until clear; write
// the first & 0xFF00; read the byte at 0x400500C8), packed into RGB565 and stored by strh r0, [r4], #2; each row ends
// with the watchdog (0x10045EE8). Done here from the pixel loop's head 0x10047BD6 (reached by the blt at 0x10047C0A):
// the rounds that go round again (into the next row too), as many as fit, stopping at the head; the round that leaves
// the loops is the code's. Every hardware access of the code is made here, in the code's order, through the core's own
// rd32 / wr32 with the cycle count at the instruction that makes it (the display interface and the watchdog have
// effects: a write with bit 0 set reads the next panel byte). The pixel stores go through wr16 in their place; the
// stack words (the two calls' frames, the watchdog's) are written as each push makes them. The instructions: 58 a call
// with one poll (4 more for each further one), 193 a pixel, 31 more at a row's end (the watchdog's store the 20th).
// A round starts only when it fits with one poll and a row's end; a poll that finds bit 0 still set polls again while
// that fits, else the native stops at the poll loop's head 0x1006F5A8 inside the call, with the state the code has
// there. Declines: the stack unaligned or [sp-48, sp) not plain RAM in one page, the pixel's halfword odd, not plain
// memory or meeting the stack, an IT block, the budget. The verify build cannot run both (the accesses have effects): it
// declines; this native is checked by natives on against off, a log of every hardware access with its cycle count, and
// a direct test with a scripted display interface.
#define RB_DISP 0x400500c0u
#ifdef ARM_PAGED_MEM
typedef struct { uint32_t budget, k; uint8_t *st; uint32_t S; } RbCtx;
static inline uint32_t rb_rd(RbCtx *c, uint32_t a, uint32_t at) {
    uint32_t left0 = left; left = c->budget - (c->k + at);
    uint32_t v = rd32(a);
    left = left0;
    return v;
}
static inline void rb_wr(RbCtx *c, uint32_t a, uint32_t v, uint32_t at) {
    uint32_t left0 = left; left = c->budget - (c->k + at);
    wr32(a, v);
    left = left0;
}
// one call of 0x1006F54C(0) from its bl: the instructions from the bl (included) to the pop, made with the code's accesses.
// r7 / r8 as the caller has them at the call (pushed); ret the bl's return. Returns 1 and the byte read; 0 when it stopped
// at the poll head (c->k is then the count there, *pr1 the value of 1007270C's write, *pr6 / *pr7 its r6 / r7).
static inline __attribute__((always_inline)) int rb_call(const NatRom *NR, RbCtx *c, uint32_t r4, uint32_t r5, uint32_t r6, uint32_t r7, uint32_t r8, uint32_t ret, uint32_t *val,
                   uint32_t *pr1, uint32_t *pr6, uint32_t *pr7) {
    uint8_t *f = c->st + 24;                            // the call's frame at S-24, 1007270C's at S-48
    ST32(f, r4); ST32(f + 4, r5); ST32(f + 8, r6); ST32(f + 12, r7); ST32(f + 16, r8); ST32(f + 20, ret);
    uint32_t a = rb_rd(c, RB_DISP, 1 + 8);              // (the bl is 1)
    uint32_t b = rb_rd(c, RB_DISP, 1 + 14);
    uint32_t x6 = a & 0xff00u, x7 = b & 0xff00u;
    rb_wr(c, RB_DISP, x7, 1 + 20);
    uint8_t *g = c->st;
    ST32(g, RB_DISP); ST32(g + 4, 0); ST32(g + 8, x6); ST32(g + 12, x7); ST32(g + 16, r8); ST32(g + 20, NR->rb_r270c);
    uint32_t w = (rb_rd(c, RB_DISP, 1 + 34) & ~7u) | 3u;
    rb_wr(c, RB_DISP, w, 1 + 42);
    *pr1 = w; *pr6 = x6; *pr7 = x7;
    c->k += 1 + 47;                                     // to the poll loop's head
    for (;;) {
        uint32_t p = rb_rd(c, RB_DISP, 1);
        c->k += 4;
        if (!(p & 1)) break;
        if (c->k + 4 + 10 + 3 + 224 > c->budget) return 0;    // another poll would not leave room: stop at the head
    }
    rb_wr(c, RB_DISP, x6, 4);
    *val = rb_rd(c, RB_DISP + 8, 6);
    c->k += 7;
    return 1;
}
#endif
// Per ROM (NatRom): the loop head and every return address; the row end's watchdog call where the ROM has one (the
// Party's: 31 instructions, its push at S-16, its store the 20th); v3's row end has none (adds r5; cmp; blt; movs r6, #0;
// b; cmp; blt: 7 instructions, r0, r1 and lr as the last pixel left them).
static inline __attribute__((always_inline)) uint32_t nat_rdback_r(const NatRom *NR, NatOut *o, uint32_t budget) {
    (void)o;
#if defined(ARM_PAGED_MEM) && !defined(ARM_NATIVE_VERIFY)
    uint32_t S = cpu.r[13];
    if (budget < 224 || cpu.itstate || (S & 3) || ((S - 48) >> 12) != ((S - 1) >> 12)) return 0;
    uint8_t *st = nat_wp(S - 48, 48);
    if (!st) return 0;
    RbCtx c = {budget, 0, st, S};
    uint32_t r0 = cpu.r[0], r1 = cpu.r[1], r2 = cpu.r[2], lr = cpu.r[14], r4 = cpu.r[4], r5 = cpu.r[5], r6 = cpu.r[6];
    uint32_t r7 = cpu.r[7], r8 = cpu.r[8], sb = cpu.r[9], nr = 0;
    uint32_t fn = 0, fz = 0, fc = 0, fv = 0;
    for (;;) {
        // this round goes round again (else it is the code's)?
        uint32_t n6 = r6 + 1, endrow = !((int32_t)n6 < 0x80);
        if (endrow && !((int32_t)(r5 + 1) < 0x80)) break;
        if (c.k + 224 > budget) break;
        if ((r4 & 1) || !nat_plain(r4, 2, 1) || nat_ovl(r4, 2, S - 48, 48)) break;
        uint32_t v[3], x1, x6, x7, ret[3] = {NR->rb_c1, NR->rb_c2, NR->rb_c3};
        for (int i = 0; i < 3; i++) {
            c.k += 1;                                   // movs r0, #0
            if (!rb_call(NR, &c, r4, r5, r6, r7, r8, ret[i], &v[i], &x1, &x6, &x7)) {
                // stopped at 0x1006F5A8 inside call i: the state the code has there
                NL_R(0, 1); NL_R(1, x1); NL_R(2, 7); NL_R(4, RB_DISP); NL_R(5, 0); NL_R(6, x6); NL_R(7, x7);
                NL_R(8, r8); NL_R(9, sb);               // (the caller's: the call does not change them)
                NL_R(14, NR->rb_rpoll); NL_R(13, S - 24); NL_R(15, NR->rb_poll);
                cpu.n = cpu.z = 1; cpu.c = 1; cpu.v = 0;    // cmp r0, #0 (r0 = 1)
                return c.k;
            }
            c.k += 1;                                   // mov r7 / r8 / sb, r0
            if (i == 0) r7 = v[0]; else if (i == 1) r8 = v[1]; else sb = v[2];
        }
        uint32_t px = ((r7 >> 3) & 31) << 11 | ((r8 >> 2) & 63) << 5 | ((sb >> 3) & 31);
        {
            uint32_t left0 = left; left = budget - (c.k + 7);
            wr16(r4, px);
            left = left0;
        }
        r4 += 2; r0 = px; r1 = (sb >> 3) & 31; r2 = 7; lr = NR->rb_r26c0;
        c.k += 10;
        r6 = n6;
        uint32_t d = r6 - 0x80u;
        fn = d >> 31; fz = d == 0; fc = r6 >= 0x80u; fv = ((r6 ^ 0x80u) & (r6 ^ d)) >> 31;
        if (endrow && !NR->rb_wd_ret) {                 // adds r5; cmp; blt; movs r6, #0; b; cmp; blt (no watchdog call)
            r5 += 1; r6 = 0;
            fn = 1; fz = 0; fc = 0; fv = 0;             // cmp r6, #0x80 with r6 = 0
            c.k += 7;
        } else if (endrow) {                            // bl 0x10045EE8 (its push at S-16), adds r5; cmp; blt; movs r6, #0; b; cmp; blt
            ST32(st + 32, r4); ST32(st + 36, r5); ST32(st + 40, r6); ST32(st + 44, NR->rb_wd_ret);
            {
                uint32_t left0 = left; left = budget - (c.k + 1 + NR->wd_st);
                wr32(0x4000800cu, 0x5afa55aau);         // (made here like every other access)
                left = left0;
            }
            r5 += 1; r6 = 0; r0 = 0; r1 = NR->wd_r1; lr = NR->wd_lr;
            fn = 1; fz = 0; fc = 0; fv = 0;             // cmp r6, #0x80 with r6 = 0
            c.k += 8 + NR->wd_n;
        }
        nr++;
    }
    if (!nr) return 0;
    NL_R(0, r0); NL_R(1, r1); NL_R(2, r2); NL_R(4, r4); NL_R(5, r5); NL_R(6, r6); NL_R(7, r7); NL_R(8, r8); NL_R(9, sb);
    NL_R(14, lr); NL_R(15, NR->rb_head);
    cpu.n = fn << 31; cpu.z = !fz; cpu.c = fc; cpu.v = fv;
    return c.k;
#else
    (void)budget; (void)NR;
    return 0;
#endif
}
ARM_COLD __attribute__((noinline)) static uint32_t nat_rdback(NatOut *o, uint32_t budget) { return nat_rdback_r(&NR_PARTY, o, budget); }
ARM_COLD __attribute__((noinline)) static uint32_t nat_rdback3(NatOut *o, uint32_t budget) { return nat_rdback_r(&NR_V3, o, budget); }

// The cooking scene's reading of each food photo (0x10014EF2, its state 0x67 at 0x1001507E; 575,000 instructions in one
// frame a photo): 64 x 64 pixels, every second one of the photo's 128-pixel rows (r6 += 4, rows 0x200 bytes apart), each
// asked of the scene object's mask (([0x300000BC] + 0xA0) through 0x1006B3AA -> 0x2B6C, as in the colour reading
// 0x10047A5E) and stored to [r5] as a 15-bit colour (R5 G5 B5 of the RGB565 pixel) when it counts, 0x8000 when not.
// Done here from the pixel loop's head 0x100150B8 (reached by the blt at 0x100150EE): the rounds that go round again
// (into the next row too, through 0x100150B0), as many as fit, stopping at the head; the round that leaves the loops is
// the code's. The mask as nat_colour's col_mask (its count, its found path by pixel format), with the registers it leaves
// on every way (its r3, ip and lr reach the head); a pixel is 9 + the mask + 8 or 2 + 5 instructions, 7 more at a row's
// end. The scene object pointer is read again each round as the code does (it must not lie in what the rounds write).
// Stores: each round's halfword in its place (plain RAM the core writes directly), the mask's push (9 words below sp) as
// the last round leaves it; registers and flags as at the head (cmp r4, #0x40; at a row's end cmp r7, #0x40 and movs r4,
// #0). Declines: the stack unaligned or [sp-36, sp) not plain RAM in one page, the mask object, its header, pieces or the
// 0xBCBC size table as for nat_colour or meeting the stack or the output the rounds can reach, [0x300000BC] the same, an
// IT block, the budget; a round whose pixel, mask pixels or output are not plain memory or meet what the rounds write is
// left to the code. The verify build does one round.
#define PR_HEAD 0x100150b8u
#ifdef ARM_PAGED_MEM
typedef struct { uint32_t pg, slo, olo, ohi; const uint8_t *p; } PrRd;   // reads: the stack [slo, slo + 36) and the output written so far [olo, ohi) excluded
static inline int pr_rd16(PrRd *c, uint32_t a, uint32_t *v) {
    if (a - c->slo < 36 || c->slo - a < 2) return 0;
    if (c->ohi != c->olo && (a - c->olo < c->ohi - c->olo || c->olo - a < 2)) return 0;
    if ((a & ~0xfffu) != c->pg) {
        if ((a & 0xfff) == 0xfff) return 0;
        const uint8_t *p = nat_rp(a & ~0xfffu, 4096);
        if (!p) return 0;
        c->pg = a & ~0xfffu; c->p = p;
    }
    if ((a & 0xfff) == 0xfff) return 0;
    *v = LD16(c->p + (a & 0xfff));
    return 1;
}
// col_mask with pr_rd16 and the registers of every way: r2, r3, ip, lr as 0x2B6C leaves them (nl: the not-found values)
typedef struct { uint32_t r2, r3, lr; } PrNf;
static inline int pr_mask(const ColM *M, PrRd *c, const PrNf *nf, uint32_t x, uint32_t y, uint32_t *k, uint32_t *res, uint32_t *r2, uint32_t *r3, uint32_t *rip, uint32_t *rlr) {
    int32_t ip = (int16_t)(x - M->h12), r8 = (int16_t)(y - M->h14);
    uint32_t kk = 31;
    for (uint32_t i = 0; i < M->n; i++) {
        const ColPc *q = &M->p[i];
        kk += q->kb + 3;
        if (q->x - (q->w >> 1) > ip) { kk += 6; continue; }
        kk += 3;
        if (q->x + (q->w >> 1) <= ip) { kk += 6; continue; }
        kk += 3;
        if (q->y - (q->h >> 1) > r8) { kk += 6; continue; }
        kk += 3;
        if (q->y + (q->h >> 1) <= r8) { kk += 5; continue; }
        int32_t xm = (ip - (q->x - (q->w >> 1))) & (q->w - 1), ym = (r8 - (q->y - (q->h >> 1))) & (q->h - 1);
        kk += 6 + 2 + 7 + 2 + 14 + (q->f >> 15) + 6;
        uint32_t idx = (uint32_t)q->w * (uint32_t)ym + (uint32_t)xm, v, s, A, B, C;
        *rip = (uint32_t)ym; *r3 = q->f << 30; *rlr = (q->f >> 6) & 3;
        switch (q->mode) {
        case 0:
            if (!pr_rd16(c, q->row + (((idx >> 3) & 0x0fffffffu) << 1), &v)) return 0;
            s = (uint32_t)xm & 7; kk += 7 + 2;
            *res = (v >> (2 * s)) & 3; *r2 = s;
            break;
        case 1:
            if (!pr_rd16(c, q->row + (((idx >> 2) & 0x0fffffffu) << 1), &v)) return 0;
            s = (uint32_t)xm & 3; kk += 2 + 5 + (s == 0 ? 2 : s == 1 ? 4 : s == 2 ? 6 : 9);
            *res = (v >> (4 * s)) & 15; *r2 = s;
            break;
        case 2: {
            uint32_t g = ((idx + (idx << 1)) << 1) / 48 * 3, t = q->row + (g << 1);
            if (!pr_rd16(c, t, &A) || !pr_rd16(c, t + 2, &B) || !pr_rd16(c, t + 4, &C)) return 0;
            A = ((A >> 8) | (A << 8)) & 0xffff; B = ((B >> 8) | (B << 8)) & 0xffff; C = ((C >> 8) | (C << 8)) & 0xffff;
            s = (uint32_t)xm & 3; kk += 4 + 22 + (s == 2 ? 4 : 2);
            *res = s == 0 ? A >> 10 : s == 1 ? (A >> 4) & 0x3f : s == 2 ? ((A & 15) << 2) | (B >> 14) : (B >> 8) & 0x3f;
            *r2 = A; *r3 = C;
            break; }
        default:
            kk += 5; *res = 0xffffffffu; *r2 = idx;
        }
        *k = kk + 3;
        return 1;
    }
    // not found: -1; r2 / r3 the last piece's width / height (lr its ubfx), or with no piece the header's byte 3 and
    // 0x257C's product (lr its bl's return); ip the x offset
    *k = kk + 3; *res = 0xffffffffu; *r2 = nf->r2; *r3 = nf->r3; *rip = (uint32_t)ip; *rlr = nf->lr;
    return 1;
}
#endif
#ifdef ARM_NATIVE_VERIFY
#define PR_ST16(p, a, v) nat_log_w((a), (v), 2)
#else
#define PR_ST16(p, a, v) ST16((p), (v))
#endif
ARM_COLD __attribute__((noinline)) static uint32_t nat_pread(NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t S = cpu.r[13];
    if (budget < 60 || cpu.itstate || (S & 3) || ((S - 36) >> 12) != ((S - 1) >> 12)) return 0;
    uint8_t *st = nat_wp(S - 36, 36);
    const uint8_t *slp = nat_rp(cpu.r[10], 4);
    uint32_t sl = cpu.r[10];
    if (!st || !slp || (sl & 3) || nat_ovl(sl, 4, S - 36, 36)) return 0;
    uint32_t x = cpu.r[4], y = cpu.r[7], o5 = cpu.r[5], src = cpu.r[6], rb = cpu.r[8], fp = cpu.r[11];
    // the rounds that can follow (an upper bound) and the output they can reach
    uint32_t maxr = budget / 17 + 1, ob;                // (no round is shorter than 50)
    if (maxr > 0x2000u) maxr = 0x2000u;                 // (a call does at most that many: 64 x 64 in the code's loops)
    ob = 2 * maxr;
    if (nat_ovl(o5, ob, sl, 4) || nat_ovl(o5, ob, S - 36, 36)) return 0;
    uint32_t P = LD32(slp), mk = P + 0xa0;
    ColM M; PrNf nf = {0, 0, 0x2b85u};
    if (mk & 3) return 0;
    {
        const uint8_t *op = nat_rp(mk, 0x1c), *bt = nat_rp(0xbcbcu, 32);
        if (!op || !bt || nat_ovl(mk, 0x1c, S - 36, 36) || nat_ovl(0xbcbcu, 32, S - 36, 36) || nat_ovl(mk, 0x1c, o5, ob) || nat_ovl(0xbcbcu, 32, o5, ob)) return 0;
        uint32_t hd = LD32(op), pbase = LD32(op + 4), dbase = LD32(op + 0xc), fr = LD16(op + 0x18) & 0x1ff;
        M.on = 1; M.h12 = LD16(op + 0x12); M.h14 = LD16(op + 0x14);
        const uint8_t *hp = nat_rp(hd + 2, 2);
        if (!hp || nat_ovl(hd + 2, 2, S - 36, 36) || nat_ovl(hd + 2, 2, o5, ob)) return 0;
        uint32_t n = (uint32_t)hp[0] * hp[1], pb = pbase + ((fr * n) << 3);
        if (n > COL_MAXP) return 0;
        M.n = n;
        nf.r2 = hp[1]; nf.r3 = hp[0] * hp[1] * fr;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t pa = pb + 8 * i;
            const uint8_t *pp = nat_rp(pa, 8);
            if ((pa & 1) || !pp || nat_ovl(pa, 8, S - 36, 36) || nat_ovl(pa, 8, o5, ob)) return 0;
            ColPc *q = &M.p[i];
            uint32_t f = LD16(pp + 6), sz, r5;
            q->x = (int16_t)LD16(pp + 2); q->y = (int16_t)LD16(pp + 4); q->f = f; q->mode = f & 3;
            q->w = (int16_t)(8u << ((f >> 4) & 3)); q->h = (int16_t)(8u << ((f >> 6) & 3));
            if (f & 0x8000) { q->w = (int16_t)(q->w << 2); q->h = (int16_t)(q->h << 2); }
            q->kb = 12 + ((f >> 15) << 2);
            sz = LD16(bt + ((f >> 6) & 3) * 8 + ((f >> 4) & 3) * 2);
            r5 = sz * (((f & 3) + 1) << 1);
            if (f & 0x8000) r5 <<= 4;
            q->row = LD16(pp) * r5 + dbase;
            nf.r2 = (uint32_t)q->w; nf.r3 = (uint32_t)q->h; nf.lr = (f >> 6) & 3;
        }
    }
    PrRd c = {1, S - 36, o5, o5, 0};
    uint32_t k = 0, nr = 0, r0 = 0, r1 = 0, r2 = 0, r3 = 0, ip = 0, lr = 0, fn = 0, fz = 0, fc = 0, fv = 0, lx = 0, ly = 0, lfp = 0;
    uint32_t lo5 = o5, lsrc = src, lrb = rb;
#ifdef ARM_NATIVE_VERIFY
    uint32_t nmax = 1;
#else
    uint32_t nmax = 0xffffffffu;
#endif
    while (nr < nmax) {
        uint32_t nx = x + 1, endrow = !((int32_t)nx < 0x40), ny = y + 1;
        if (endrow && !((int32_t)ny < 0x40)) break;          // the round that leaves the loops: the code's
        if (nr >= maxr) break;
        uint32_t km, res, m2, m3, mip, mlr, kr;
        if (!pr_mask(&M, &c, &nf, (uint32_t)(int32_t)(int16_t)x, fp, &km, &res, &m2, &m3, &mip, &mlr)) break;
        kr = 9 + km;
        uint32_t v = 0, val;
        if (res) {
            if (!pr_rd16(&c, src, &v)) break;
            val = ((v >> 11) << 10) | (((v >> 6) & 31) << 5) | (v & 31);
            kr += 8;
        } else { val = 0x8000; kr += 2; }
        kr += 5;
        if (endrow) kr += 7;
        if (kr > budget - k) break;
        if ((o5 & 1) || nat_ovl(o5, 2, S - 36, 36)) break;
        uint8_t *op = nat_wp(o5, 2);
        if (!op) break;
        // the round, as it leaves things
        PR_ST16(op, o5, val);
        c.ohi = o5 + 2;
        if (res) { r0 = val; r1 = (v & 31) | (((v >> 6) & 31) << 5); r2 = (v >> 6) & 31; }
        else { r0 = 0x8000; r1 = 0; r2 = m2; }
        r3 = m3; ip = mip; lr = mlr;
        lx = x; ly = y; lfp = fp; lo5 = o5; lsrc = src; lrb = rb;
        o5 += 2; src += 4; x = nx;
        uint32_t d = x - 0x40u;
        fn = d >> 31; fz = d == 0; fc = x >= 0x40u; fv = ((x ^ 0x40u) & (x ^ d)) >> 31;
        if (endrow) {
            rb += 0x200; y = ny;
            d = y - 0x40u;
            fc = y >= 0x40u; fv = ((y ^ 0x40u) & (y ^ d)) >> 31; fn = 0; fz = 1;      // cmp r7, #0x40; movs r4, #0
            src = rb; x = 0; fp = (uint32_t)(int32_t)(int16_t)y;
        }
        k += kr; nr++;
    }
    if (!nr) return 0;
    // 0x2B6C's push of the last round: r4 .. fp, lr
    uint32_t w[9] = {lx, lo5, lsrc, ly, lrb, cpu.r[9], sl, lfp, 0x100150c7u};
    for (int i = 0; i < 9; i++) NL_ST32(st + 4 * i, S - 36 + 4 * i, w[i]);
    NL_R(0, r0); NL_R(1, r1); NL_R(2, r2); NL_R(3, r3); NL_R(12, ip); NL_R(14, lr);
    NL_R(4, x); NL_R(5, o5); NL_R(6, src); NL_R(7, y); NL_R(8, rb); NL_R(11, fp); NL_R(15, PR_HEAD);
#ifdef ARM_NATIVE_VERIFY
    o->n = fn; o->z = fz; o->c = fc; o->v = fv; o->k = k;
#else
    cpu.n = fn << 31; cpu.z = !fz; cpu.c = fc; cpu.v = fv;
#endif
    return k;
#else
    (void)budget;
    return 0;
#endif
}

// 0x1C68, an image of colour mode 2 unpacked to bytes (6 bits a pixel, three bytes for four pixels: the pot's pictures
// when a photo drops in and during the mixing; 122,000 to 215,000 instructions in a frame): rows of r2 pixels (r4 counts
// them by 4, uxth), r3 rows (r6, uxth); r1 the packed bytes, r5 = r1 + 1, r0 the output. Done here from the inner loop's
// head 0x1C74 (reached by the blo at 0x1CAE): the rounds that go round again (into the next row too: 8 more), as many as
// fit, stopping at the head; the round that leaves the loops is the code's. 25 instructions a round. Stores: the four
// bytes of each round in order (plain RAM the core writes directly); registers and flags as at the head (cmp r4, r2).
// Declines: an IT block, the budget; a round whose bytes are not plain memory, or whose source meets an output byte of
// the rounds done here (the code reads its source again after its first store), is left to the code. The verify build
// does one round.
#ifdef ARM_NATIVE_VERIFY
#define U6_ST8(p, a, v) nat_log_w((a), (v), 1)
#else
#define U6_ST8(p, a, v) (*(p) = (uint8_t)(v))
#endif
static inline __attribute__((always_inline)) uint32_t nat_unpack6_r(const NatRom *NR, NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    if (budget < 25 || cpu.itstate) return 0;
    uint32_t r0 = cpu.r[0], r1 = cpu.r[1], r2 = cpu.r[2], r3 = cpu.r[3], r4 = cpu.r[4], r5 = cpu.r[5], r6 = cpu.r[6];
    uint32_t r7 = cpu.r[7], ip = cpu.r[12], k = 0, nr = 0, fa = 0, fb = 0;
    uint32_t o0 = r0;                                   // the output written so far: [o0, r0)
#ifdef ARM_NATIVE_VERIFY
    uint32_t nmax = 1;
#else
    uint32_t nmax = 0xffffffffu;
#endif
    if (r5 != r1 + 1) return 0;                         // (as the routine keeps them; else the code)
    while (nr < nmax) {
        uint32_t n4 = (r4 + 4) & 0xffff, kr = 25, endrow = !(n4 < r2), n6 = r6;
        if (endrow) {
            n6 = (r6 + 1) & 0xffff;
            if (!(n6 < r3) || !(0 < r2)) break;          // leaves the loops (or the next row has no round): the code's
            kr += 8;
        }
        if (kr > budget - k) break;
        // the round's bytes: source r1 .. r1 + 2, output r0 .. r0 + 3, each in one page
        if (((r1 & 0xfff) > 0xffd) || ((r0 & 0xfff) > 0xffc)) break;
        const uint8_t *s = nat_rp(r1, 3);
        uint8_t *d = nat_wp(r0, 4);
        if (!s || !d || nat_ovl(r1, 3, r0, 4) || (r0 != o0 && nat_ovl(r1, 3, o0, r0 - o0))) break;
        uint32_t b0 = s[0], b1 = s[1], b2 = s[2];
        U6_ST8(d, r0, b0 >> 2);
        U6_ST8(d + 1, r0 + 1, ((b0 & 3) << 4) | (b1 >> 4));
        U6_ST8(d + 2, r0 + 2, ((b1 & 15) << 2) | (b2 >> 6));
        U6_ST8(d + 3, r0 + 3, b2 & 0x3f);
        r7 = b2 & 0x3f; ip = b2;
        r0 += 4; r1 += 3; r5 += 3;
        if (endrow) { r6 = n6; r4 = 0; } else r4 = n4;
        fa = r4; fb = r2;                               // cmp r4, r2
        k += kr; nr++;
    }
    if (!nr) return 0;
    uint32_t dd = fa - fb;
    NL_R(0, r0); NL_R(1, r1); NL_R(4, r4); NL_R(5, r5); NL_R(6, r6); NL_R(7, r7); NL_R(12, ip); NL_R(15, NR->unpack6_head);
    NL_NZ(dd); NL_CV(fa >= fb, ((fa ^ fb) & (fa ^ dd)) >> 31);
#ifdef ARM_NATIVE_VERIFY
    o->k = k;
#endif
    return k;
#else
    (void)budget;
    return 0;
#endif
}
// The earlier Pix (v3) only: 0x1D44, an image of 4 bits a pixel copied with the two pixels of each byte swapped (v3's
// loader 0x2508; v3 keeps 4-bit pixels the other way round in a byte, README "A second ROM"; 31,000 instructions a call,
// a fifth of the wake-up's catch-up frames, and in screen loads): rows of r2 pixels (r4 counts them by 2, uxth), r3 rows
// (r6, uxth); r1 the source, r0 the output. Done here from the inner loop's head 0x1D4E (reached by the blo at 0x1D62)
// as nat_unpack6: the rounds that go round again (into the next row too: 8 more), as many as fit, stopping at the head;
// the round that leaves the loops is the code's. 8 instructions a round (ldrb r5, [r1], #1; lsrs r7, r5, #4; orr.w r5,
// r7, r5, lsl #4; strb r5, [r0], #1; adds r4, #2; uxth; cmp r4, r2; blo). Stores: each byte in its place (plain RAM the
// core writes directly); registers and flags as at the head. Declines: an IT block, the budget; a round whose bytes are
// not plain memory, or whose source byte is an output byte of the rounds done here, is left to the code. The verify
// build does one round.
static uint32_t nat_nib3(NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    if (budget < 8 || cpu.itstate) return 0;
    uint32_t r0 = cpu.r[0], r1 = cpu.r[1], r2 = cpu.r[2], r3 = cpu.r[3], r4 = cpu.r[4], r5 = cpu.r[5], r6 = cpu.r[6];
    uint32_t r7 = cpu.r[7], k = 0, nr = 0, o0 = r0;
    uint32_t sp_ = 0xffffffffu, dp_ = 0xffffffffu; const uint8_t *s = 0; uint8_t *d = 0;     // the pages in hand
#ifdef ARM_NATIVE_VERIFY
    uint32_t nmax = 1;
#else
    uint32_t nmax = 0xffffffffu;
#endif
    (void)d;
    while (nr < nmax) {
        uint32_t n4 = (r4 + 2) & 0xffff, kr = 8, endrow = !(n4 < r2), n6 = r6;
        if (endrow) {
            n6 = (r6 + 1) & 0xffff;
            if (!(n6 < r3) || !(0 < r2)) break;          // leaves the loops (or the next row has no round): the code's
            kr += 8;
        }
        if (kr > budget - k) break;
        if (r1 - o0 < r0 - o0) break;                   // the source byte is one this native wrote: the code's
        if ((r1 & ~0xfffu) != sp_) { s = nat_rp(r1 & ~0xfffu, 4096); if (!s) break; sp_ = r1 & ~0xfffu; }
        if ((r0 & ~0xfffu) != dp_) { d = nat_wp(r0 & ~0xfffu, 4096); if (!d) break; dp_ = r0 & ~0xfffu; }
        uint32_t b = s[r1 & 0xfff];
        r7 = b >> 4; r5 = r7 | (b << 4);
#ifdef ARM_NATIVE_VERIFY
        nat_log_w(r0, r5 & 0xff, 1);
#else
        d[r0 & 0xfff] = (uint8_t)r5;
#endif
        r0 += 1; r1 += 1;
        if (endrow) { r6 = n6; r4 = 0; } else r4 = n4;
        k += kr; nr++;
    }
    if (!nr) return 0;
    uint32_t dd = r4 - r2;
    NL_R(0, r0); NL_R(1, r1); NL_R(4, r4); NL_R(5, r5); NL_R(6, r6); NL_R(7, r7); NL_R(15, 0x1d4eu);
    NL_NZ(dd); NL_CV(r4 >= r2, ((r4 ^ r2) & (r4 ^ dd)) >> 31);
#ifdef ARM_NATIVE_VERIFY
    o->k = k;
#endif
    return k;
#else
    (void)budget;
    return 0;
#endif
}
__attribute__((noinline)) static uint32_t nat_unpack6(NatOut *o, uint32_t budget) { return nat_unpack6_r(&NR_PARTY, o, budget); }
__attribute__((noinline)) static uint32_t nat_unpack6_3(NatOut *o, uint32_t budget) { return nat_unpack6_r(&NR_V3, o, budget); }

// The CRC-16 at 0x10045B08 (reflected, polynomial 0xA001, starting at 0; the save's and the loader's checksum: most of
// the power-off, the wake-up's loading and the screen changes that save): push {r4, r5, r6, lr}; r5 = r0; r0 = r3 = 0;
// r4 = 0xA001; while ((int)r3 < (int)r1) { r0 ^= byte [r5 + r3]; for (r2 = 0; r2 < 8; r2 = (int16)(r2 + 1)) r0 = r0 & 1 ?
// r4 ^ r0 >> 1 : r0 >> 1 (r6 = r0 << 31 first); r3 = (int16)(r3 + 1); }; pop. Done from the entry (src = 1: the push and
// the 8 instructions to the first test) and from the byte loop's head 0x10045B16 (reached by the blt at 0x10045B36):
// as many whole bytes as fit (63 instructions a byte, one more for each 1 shifted out), stopping at the head or, when the
// test fails, at the pop (0x10045B38), which the core runs. Every register and flag as the code leaves them (the flags of
// the last cmp r3, r1); a byte on a page that is not plain memory, or (from the entry) in the four words it pushed, stops
// it at the head before that byte (the verify build has not stored them). Lean: the stack page and each source page
// once through the page cache. The verify build does no byte from the entry and one from the head, so that the
// prediction ends where the code next reaches the head or the pop.
// a byte of the CRC (0xA001) by table: index the low byte of crc ^ data; xor | the 1s shifted out << 16 | the last bit tested << 20
static const uint32_t crc_tab[256] = {
    0x000000u, 0x18c0c1u, 0x17c181u, 0x010140u, 0x16c301u, 0x0203c0u, 0x010280u, 0x17c241u,
    0x15c601u, 0x0306c0u, 0x020780u, 0x16c741u, 0x010500u, 0x17c5c1u, 0x16c481u, 0x020440u,
    0x14cc01u, 0x040cc0u, 0x030d80u, 0x15cd41u, 0x020f00u, 0x16cfc1u, 0x15ce81u, 0x030e40u,
    0x010a00u, 0x17cac1u, 0x16cb81u, 0x020b40u, 0x15c901u, 0x0309c0u, 0x020880u, 0x16c841u,
    0x13d801u, 0x0518c0u, 0x041980u, 0x14d941u, 0x031b00u, 0x15dbc1u, 0x14da81u, 0x041a40u,
    0x021e00u, 0x16dec1u, 0x15df81u, 0x031f40u, 0x14dd01u, 0x041dc0u, 0x031c80u, 0x15dc41u,
    0x011400u, 0x17d4c1u, 0x16d581u, 0x021540u, 0x15d701u, 0x0317c0u, 0x021680u, 0x16d641u,
    0x14d201u, 0x0412c0u, 0x031380u, 0x15d341u, 0x021100u, 0x16d1c1u, 0x15d081u, 0x031040u,
    0x12f001u, 0x0630c0u, 0x053180u, 0x13f141u, 0x043300u, 0x14f3c1u, 0x13f281u, 0x053240u,
    0x033600u, 0x15f6c1u, 0x14f781u, 0x043740u, 0x13f501u, 0x0535c0u, 0x043480u, 0x14f441u,
    0x023c00u, 0x16fcc1u, 0x15fd81u, 0x033d40u, 0x14ff01u, 0x043fc0u, 0x033e80u, 0x15fe41u,
    0x13fa01u, 0x053ac0u, 0x043b80u, 0x14fb41u, 0x033900u, 0x15f9c1u, 0x14f881u, 0x043840u,
    0x012800u, 0x17e8c1u, 0x16e981u, 0x022940u, 0x15eb01u, 0x032bc0u, 0x022a80u, 0x16ea41u,
    0x14ee01u, 0x042ec0u, 0x032f80u, 0x15ef41u, 0x022d00u, 0x16edc1u, 0x15ec81u, 0x032c40u,
    0x13e401u, 0x0524c0u, 0x042580u, 0x14e541u, 0x032700u, 0x15e7c1u, 0x14e681u, 0x042640u,
    0x022200u, 0x16e2c1u, 0x15e381u, 0x032340u, 0x14e101u, 0x0421c0u, 0x032080u, 0x15e041u,
    0x11a001u, 0x0760c0u, 0x066180u, 0x12a141u, 0x056300u, 0x13a3c1u, 0x12a281u, 0x066240u,
    0x046600u, 0x14a6c1u, 0x13a781u, 0x056740u, 0x12a501u, 0x0665c0u, 0x056480u, 0x13a441u,
    0x036c00u, 0x15acc1u, 0x14ad81u, 0x046d40u, 0x13af01u, 0x056fc0u, 0x046e80u, 0x14ae41u,
    0x12aa01u, 0x066ac0u, 0x056b80u, 0x13ab41u, 0x046900u, 0x14a9c1u, 0x13a881u, 0x056840u,
    0x027800u, 0x16b8c1u, 0x15b981u, 0x037940u, 0x14bb01u, 0x047bc0u, 0x037a80u, 0x15ba41u,
    0x13be01u, 0x057ec0u, 0x047f80u, 0x14bf41u, 0x037d00u, 0x15bdc1u, 0x14bc81u, 0x047c40u,
    0x12b401u, 0x0674c0u, 0x057580u, 0x13b541u, 0x047700u, 0x14b7c1u, 0x13b681u, 0x057640u,
    0x037200u, 0x15b2c1u, 0x14b381u, 0x047340u, 0x13b101u, 0x0571c0u, 0x047080u, 0x14b041u,
    0x015000u, 0x1790c1u, 0x169181u, 0x025140u, 0x159301u, 0x0353c0u, 0x025280u, 0x169241u,
    0x149601u, 0x0456c0u, 0x035780u, 0x159741u, 0x025500u, 0x1695c1u, 0x159481u, 0x035440u,
    0x139c01u, 0x055cc0u, 0x045d80u, 0x149d41u, 0x035f00u, 0x159fc1u, 0x149e81u, 0x045e40u,
    0x025a00u, 0x169ac1u, 0x159b81u, 0x035b40u, 0x149901u, 0x0459c0u, 0x035880u, 0x159841u,
    0x128801u, 0x0648c0u, 0x054980u, 0x138941u, 0x044b00u, 0x148bc1u, 0x138a81u, 0x054a40u,
    0x034e00u, 0x158ec1u, 0x148f81u, 0x044f40u, 0x138d01u, 0x054dc0u, 0x044c80u, 0x148c41u,
    0x024400u, 0x1684c1u, 0x158581u, 0x034540u, 0x148701u, 0x0447c0u, 0x034680u, 0x158641u,
    0x138201u, 0x0542c0u, 0x044380u, 0x148341u, 0x034100u, 0x1581c1u, 0x148081u, 0x044040u,
};
static inline __attribute__((always_inline)) uint32_t nat_crc16_r(const NatRom *NR, NatOut *o, uint32_t budget, int entry) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t r0, r1 = cpu.r[1], r2 = cpu.r[2], r3, r4, r5, r6 = cpu.r[6], k = 0, pg = 1, nb = 0, done = 0, sp = cpu.r[13];
    const uint8_t *bp = 0;
#ifdef ARM_NATIVE_VERIFY
    uint32_t nbmax = entry ? 0 : 1;                            // compared where the code first reaches the head or the pop
#else
    uint32_t nbmax = 0xffffffffu;
#endif
    if (cpu.itstate) return 0;
    if (entry) {
        if (budget < 8 || (sp & 3) || ((sp - 16) >> 12) != ((sp - 1) >> 12)) return 0;
        uint8_t *st = nat_wp(sp - 16, 16);
        if (!st) return 0;
        NL_ST32(st, sp - 16, cpu.r[4]); NL_ST32(st + 4, sp - 12, cpu.r[5]); NL_ST32(st + 8, sp - 8, r6);
        NL_ST32(st + 12, sp - 4, cpu.r[14]);
        sp -= 16; NL_R(13, sp);
        r5 = cpu.r[0]; r0 = 0; r3 = 0; r4 = 0xa001u; k = 8;    // to the first cmp r3, r1; blt
        if (!((int32_t)r3 < (int32_t)r1)) done = 1;
    } else { r0 = cpu.r[0]; r3 = cpu.r[3]; r4 = cpu.r[4]; r5 = cpu.r[5]; }
    while (!done && nb < nbmax) {                              // at the head: one byte
        uint32_t a = r5 + r3;
        if (entry && a - sp < 16) break;
        if ((a & ~0xfffu) != pg) {
            pg = a & ~0xfffu;
            bp = nat_rp(pg, 4096);
            if (!bp) break;
        }
        uint32_t c = r0 ^ bp[a & 0xfff], kb, s6;
        if (r4 == 0xa001u) { uint32_t t = crc_tab[c & 0xff]; c = (c >> 8) ^ (t & 0xffff); kb = 63 + ((t >> 16) & 15); s6 = t >> 20 << 31; }
        else { kb = 63; s6 = 0; for (int j = 0; j < 8; j++) { s6 = c << 31; if (c & 1) { c = r4 ^ (c >> 1); kb++; } else c >>= 1; } }
        if (k + kb > budget) break;
        r0 = c; r6 = s6; r2 = 8; r3 = (uint32_t)(int16_t)(r3 + 1); k += kb; nb++;
        if (!((int32_t)r3 < (int32_t)r1)) done = 1;
    }
    if (!k) return 0;
    uint32_t d = r3 - r1;
    NL_R(0, r0); NL_R(2, r2); NL_R(3, r3); NL_R(4, r4); NL_R(5, r5); NL_R(6, r6);
    NL_NZ(d); NL_CV(r3 >= r1, ((r3 ^ r1) & (r3 ^ d)) >> 31);  // cmp r3, r1
    NL_R(15, done ? NR->crc_pop : NR->crc_head);
#ifdef ARM_NATIVE_VERIFY
    o->k = k;
#endif
    return k;
#else
    (void)budget; (void)entry;
    return 0;
#endif
}
__attribute__((noinline)) static uint32_t nat_crc16(NatOut *o, uint32_t budget, int entry) { return nat_crc16_r(&NR_PARTY, o, budget, entry); }
__attribute__((noinline)) static uint32_t nat_crc16_3(NatOut *o, uint32_t budget, int entry) { return nat_crc16_r(&NR_V3, o, budget, entry); }

// The C library's block loops (start-up, wake-up, loading): fills and copies of 8, 16 or 32 bytes a round, done at their
// loop heads for as many whole rounds as fit and go round again (the round that leaves the loop is the code's own):
//   NAT_FILL16 0x1FC (scatter-load zero fill): subs r2, #16; it hs; stmhs r1!, {r3-r6}; bhi: 4 a round, while r2 > 16
//   NAT_CLR32 0x7AF2 (memset's body, entered with C set): ittt hs; stmhs.w r0!, {r2, r3, ip, lr} twice; subshs.w r1, #32;
//              bhs.w: 5 a round, r1 / 32 rounds that go round again
//   NAT_CPY32 0x7A34 (memcpy, both aligned): ldm.w r1!, {r3, r4, ip, lr}; subs r2, #32; stm.w r0!; ldm.w; stm.w; bhs.w:
//              6 a round, r2 / 32 rounds that go round again
//   NAT_CPY8U 0x7958 (memcpy, source not aligned; entered with C set): blo.w; ldr r3, [r1], #4; subs r2, #8;
//              ldr ip, [r1], #4; stm.w r0!, {r3, ip}; b: 6 a round, 1 + r2 / 8 rounds
// The stores go as the interpreter's would: into plain RAM directly, a 0 into a page that does not exist nowhere (it stays
// zeros), anything else into such a page or into a page the machine wants to hear of through wr32 (the interpreter's own
// store, which makes or notes the page). A round that would reach flash, hardware, read-only memory, the write watch or
// (a copy) a source that is not memory is left to the code, as are an unaligned destination (and source for CPY32) and
// copies whose ranges meet; so are fewer rounds than 40 instructions' worth (a call costs about that on the board). The loads read memory as the code would (rd32, the same page cache). Registers and flags as
// the code leaves them at the head: the last subs's flags, the last words loaded. The verify build does one round.
typedef struct { uint32_t pg; int mode; uint8_t *p; uint32_t nd; } NatDst;
#ifdef ARM_PAGED_MEM
// how a word goes into the page pg: 2 plain RAM (p), 3 a page that does not exist, 1 through wr32, 0 not by a native;
// 4 (set by nat_dst32): a page that does not exist and that the machine will not make (pix_drop_cache_ram): a word other
// than 0 only counts, as the interpreter's slow write's armmem_alloc would (nd of them, handed on when the page changes)
static int nat_dmode(uint32_t pg, uint8_t **p) {
    uint8_t *q = wptr_fast(pg, 4096);
    int k, ar;
    if (q) { *p = q; return 2; }
    if (pg + 4096 > watch_lo && pg < watch_hi) return 0;
    page_of(pg, &k, &ar);
    if (k == ARMMEM_RAM) { q = wptr_fast(pg, 4096); if (q) { *p = q; return 2; } return 1; }
    return k == ARMMEM_ZERO ? 3 : k == ARMMEM_RAM_NOTE ? 1 : 0;
}
static inline void nat_dflush(NatDst *b) { if (b->nd) { armmem_dropped(b->pg, b->nd); b->nd = 0; } }
static inline int nat_dok(NatDst *b, uint32_t a) {
    if ((a & ~0xfffu) != b->pg) { nat_dflush(b); b->pg = a & ~0xfffu; b->mode = nat_dmode(b->pg, &b->p); }
    return b->mode;
}
static inline void nat_dst32(NatDst *b, uint32_t a, uint32_t v) {
#ifdef ARM_NATIVE_VERIFY
    (void)b;                                    // what the word there will read: 0 in a page the machine drops
    uint8_t *q; nat_log_w(a, nat_dmode(a & ~0xfffu, &q) == 3 && armmem_dropped(a & ~0xfffu, 0) ? 0 : v, 4);
#else
    if ((a & ~0xfffu) != b->pg) { nat_dflush(b); b->pg = a & ~0xfffu; b->mode = nat_dmode(b->pg, &b->p); }
    if (b->mode == 2) ST32(b->p + (a & 0xfff), v);
    else if (b->mode == 4) b->nd += v != 0;
    else if (b->mode == 3 && v && armmem_dropped(b->pg, 1)) b->mode = 4;      // (the page stays as it is: no lookup)
    else if (b->mode != 3 || v) { wr32(a, v); b->pg = 1; }       // (the page may exist or be plain now: look again)
#endif
}
#endif
__attribute__((noinline)) static uint32_t nat_block(const Native *f, NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t *r = cpu.r, B, cyc, kmax, dst, src = 0, cnt, v0, v1, v2, v3, copy = 0, k = 0, w0 = 0, w1 = 0, w2 = 0, w3 = 0;
    if (cpu.itstate) return 0;
    switch (f->kind) {
    case NAT_FILL16: B = 16; cyc = 4; dst = r[1]; cnt = r[2]; v0 = r[3]; v1 = r[4]; v2 = r[5]; v3 = r[6];
        kmax = cnt > 16 ? (cnt - 1) / 16 : 0; break;
    case NAT_CLR32: B = 32; cyc = 5; dst = r[0]; cnt = r[1]; v0 = r[2]; v1 = r[3]; v2 = r[12]; v3 = r[14];
        if (!cpu.c) return 0;
        kmax = cnt / 32; break;
    case NAT_CPY32: B = 32; cyc = 6; dst = r[0]; src = r[1]; cnt = r[2]; copy = 1; v0 = v1 = v2 = v3 = 0;
        if (src & 3) return 0;
        kmax = cnt / 32; break;
    default: B = 8; cyc = 6; dst = r[0]; src = r[1]; cnt = r[2]; copy = 1; v0 = v1 = v2 = v3 = 0;       // NAT_CPY8U
        if (!cpu.c) return 0;
        kmax = 1 + cnt / 8; break;
    }
    if (kmax > budget / cyc) kmax = budget / cyc;
    if (kmax * cyc < 40) return 0;                              // a few rounds: the code is about as quick as a call
#ifdef ARM_NATIVE_VERIFY
    if (kmax > 1) kmax = 1;
#endif
    if (!kmax || (dst & 3)) return 0;
    if (copy) {                                                 // the ranges the rounds that fit could cover must not meet
        uint64_t n = (uint64_t)B * kmax;
        if ((uint64_t)src + n > 0x100000000ull || (uint64_t)dst + n > 0x100000000ull) return 0;
        if (src < dst + n && dst < src + n) return 0;
    }
    NatDst b = {1, 0, 0, 0};
    uint32_t spg = 1;
    while (k < kmax) {
        uint32_t d = dst + B * k, s = src + B * k;
        if (!nat_dok(&b, d) || !nat_dok(&b, d + B - 4)) break;   // (two pages at most: B <= 32, the round aligned to 4)
        if (copy) {
            if ((s & ~0xfffu) != spg && !nat_rp(s & ~0xfffu, 4096)) break;
            if (((s + B - 1) & ~0xfffu) != (s & ~0xfffu) && !nat_rp((s + B - 1) & ~0xfffu, 4096)) break;
            spg = s & ~0xfffu;
#ifndef ARM_NATIVE_VERIFY
            if (b.mode == 2 || b.mode == 4) {                       // whole rounds inside both pages at once (nat_dok has
                uint32_t mm = (4096 - (d & 0xfff)) / B, ms = (4096 - (s & 0xfff)) / B;       // set the page; the source page is
                if (ms < mm) mm = ms;                               // memory): a memcpy, or for a page the machine drops
                if (mm > kmax - k) mm = kmax - k;                   // the words other than 0 counted. (Since 12 November
                const uint8_t *sq = mm ? ptr(s, B * mm) : 0;        // the 8-byte loop too: a screen's unpacking copies 66 KB
                if (sq) {                                           // through it, 25 ms on the board a round at a time.)
                    if (b.mode == 2) memcpy(b.p + (d & 0xfff), sq, B * mm);
                    else for (uint32_t j = 0; j < B * mm; j += 4) b.nd += LD32(sq + j) != 0;
                    if (B == 8) { const uint8_t *l = sq + 8 * (mm - 1); w0 = LD32(l); w1 = LD32(l + 4); }
                    else { const uint8_t *l = sq + 32 * (mm - 1) + 16; w0 = LD32(l); w1 = LD32(l + 4); w2 = LD32(l + 8); w3 = LD32(l + 12); }
                    k += mm;
                    continue;
                }
            }
#endif
            for (uint32_t j = 0; j < B; j += 16) {
                if (B == 8) { w0 = rd32(s); w1 = rd32(s + 4); nat_dst32(&b, d, w0); nat_dst32(&b, d + 4, w1); break; }
                w0 = rd32(s + j); w1 = rd32(s + j + 4); w2 = rd32(s + j + 8); w3 = rd32(s + j + 12);
                nat_dst32(&b, d + j, w0); nat_dst32(&b, d + j + 4, w1); nat_dst32(&b, d + j + 8, w2); nat_dst32(&b, d + j + 12, w3);
            }
            k++;
            continue;
        }
#ifndef ARM_NATIVE_VERIFY
        if ((b.mode == 3 || b.mode == 4) && !(v0 | v1 | v2 | v3) && (d & ~0xfffu) == b.pg) {   // zeros into a page that does not
            uint32_t m = (4096 - (d & 0xfff)) / B;                     // exist, the round in it: nothing to store
            if (m > kmax - k) m = kmax - k;
            k += m;
            continue;
        }
#endif
#ifndef ARM_NATIVE_VERIFY
        if (b.mode == 2 && (d & ~0xfffu) == b.pg) {                  // whole rounds inside the page: the pattern stored at once
            uint32_t m = (4096 - (d & 0xfff)) / B;
            if (m > kmax - k) m = kmax - k;
            uint8_t *q = b.p + (d & 0xfff);
            for (uint32_t j = 0; j < B * m; j += 16) { ST32(q + j, v0); ST32(q + j + 4, v1); ST32(q + j + 8, v2); ST32(q + j + 12, v3); }
            k += m;
            continue;
        }
#endif
        for (uint32_t j = 0; j < B; j += 16) {
            nat_dst32(&b, d + j, v0); nat_dst32(&b, d + j + 4, v1); nat_dst32(&b, d + j + 8, v2); nat_dst32(&b, d + j + 12, v3);
        }
        k++;
    }
#ifndef ARM_NATIVE_VERIFY
    nat_dflush(&b);
#endif
    if (!k) return 0;
    // the last round's subs: a - B (a: the count before it)
    uint32_t a, res;
    if (f->kind == NAT_FILL16) { res = cnt - 16 * k; a = res + 16; NL_R(1, dst + 16 * k); NL_R(2, res); }
    else if (f->kind == NAT_CLR32) { res = cnt - 32 * k; a = res + 32; NL_R(0, dst + 32 * k); NL_R(1, res); }
    else {
        res = cnt - B * k; a = res + B;
        NL_R(0, dst + B * k); NL_R(1, src + B * k); NL_R(2, res);
        if (B == 8) { NL_R(3, w0); NL_R(12, w1); }
        else { NL_R(3, w0); NL_R(4, w1); NL_R(12, w2); NL_R(14, w3); }
    }
    NL_NZ(res); NL_CV(a >= B, ((a ^ B) & (a ^ res)) >> 31);
    NL_R(15, f->pc);
    k *= cyc;
#ifdef ARM_NATIVE_VERIFY
    o->k = k;
#endif
    return k;
#else
    (void)f; (void)budget;
    return 0;
#endif
}

// The LZ4 decompressor (0x1005E706, LZ4_decompress_safe: endOnInput, no dictionary, not partial; the loader's unpacking
// at every power-up and wake-up), done a sequence at a time from its loop head 0x1005EA32 (the token's ldrb; reached by
// branches) and from 0x1005EA30 (src = 1: ldr r4, [sp, #0x20] first; reached by a bls and by wildCopy8's return). A
// sequence the native does: a token whose literal length is under 15 with ip < iend - 16 and op <= oend - 32 (the fast
// literal: memcpy(op, ip, 16) through the stub 0x1006B332 to 0x7916, done as the code does it for that alignment), the
// offset through LZ4_readLE16 (0x10053406 with 0x100533E4), then either the 18-byte match copy (match length under 15,
// offset 8 or more, match at or above the output's start) or the general match: the offset check, LZ4_write32(op, 0)
// (0x10053402), length bytes, the first 8 bytes (offset under 8: four bytes and the inc32 / dec64 tables at 0x1008188C),
// the next 8, wildCopy8 (0x10053442) for the rest; ending at the head with every register, flag and stack word as the
// code leaves them, one cycle per instruction. Since set L5 also a literal length of 15 (its length bytes) or a sequence
// near the ends that still passes the code's checks: wildCopy8 for the literals, then the general match. Everything
// else (the ends of input or output, the error ways, a dictionary or partial decoding) is the code's own: the native
// stops at the head before it. Each
// sequence is first run dry (no memory touched but the source bytes that decide its way, read on memory checked first),
// which gives its way, its instruction count and the ranges it reads and writes; it is done only when it fits in the
// budget, its writes go to RAM (plain, noted, or a page that does not exist: through the interpreter's own stores) above
// the program RAM and meet neither its source bytes nor the routine's stack frame, and its reads are memory; then it is
// done for real, every access in the code's order (so an overlapping match copy reads what it just wrote). The verify
// build does one sequence (none from 0x1005EA30) with its stores in a byte overlay that its reads look through.
#ifdef ARM_PAGED_MEM
typedef struct {
    uint32_t r[15], n, z, c, v, k, sp;      // r0..r12, lr in r[14]; flags as 0 / 1
    int dry;                                // 1 = a dry run; 2 = memcpy's registers only, its source read from hs (lz_direct)
    const uint8_t *hs; uint32_t hsa;
    uint64_t slo, shi, mlo, mhi, dlo, dhi;  // a dry run's ranges: source reads, output reads (the match), writes
} Lz;
typedef struct { uint32_t sp, shortiend, shortoend, iend, dictsize, oend, low, one;
                 uint32_t inc, dec, r_le16, r_cpy, r_le16a, r_cpy2, r_le16b, r_wild, r_head2; } LzC;   // (NatRom lz_*)
#ifdef ARM_NATIVE_VERIFY
#define LZ_OVL 512
static uint32_t lz_oa[LZ_OVL]; static uint8_t lz_ov[LZ_OVL]; static int lz_on, lz_ovf;
static uint32_t lz_g8(uint32_t a) { for (int i = lz_on - 1; i >= 0; i--) if (lz_oa[i] == a) return lz_ov[i]; return rd8(a); }
static void lz_p8(uint32_t a, uint32_t v) {
    for (int i = lz_on - 1; i >= 0; i--) if (lz_oa[i] == a) { lz_ov[i] = (uint8_t)v; return; }
    if (lz_on < LZ_OVL) { lz_oa[lz_on] = a; lz_ov[lz_on++] = (uint8_t)v; } else lz_ovf = 1;
}
static uint32_t lz_grd(uint32_t a, uint32_t n) { uint32_t v = 0; for (uint32_t i = 0; i < n; i++) v |= lz_g8(a + i) << (8 * i); return v; }
static void lz_gwr(uint32_t a, uint32_t n, uint32_t v) { for (uint32_t i = 0; i < n; i++) lz_p8(a + i, v >> (8 * i)); }
#else
static inline uint32_t lz_grd(uint32_t a, uint32_t n) { return n == 4 ? rd32(a) : n == 2 ? rd16(a) : rd8(a); }
static inline void lz_gwr(uint32_t a, uint32_t n, uint32_t v) { if (n == 4) wr32(a, v); else if (n == 2) wr16(a, v); else wr8(a, v); }
#endif
static inline void lz_note(uint64_t *lo, uint64_t *hi, uint32_t a, uint32_t n) {
    if (a < *lo) *lo = a;
    if ((uint64_t)a + n > *hi) *hi = (uint64_t)a + n;
}
// a data read: of the source (m = 0) or of the output (m = 1); a dry run only notes it
static inline uint32_t lz_rd(Lz *L, int m, uint32_t a, uint32_t n) {
    if (L->dry == 2) { const uint8_t *p = L->hs + (a - L->hsa); uint32_t v = 0; for (uint32_t i = 0; i < n; i++) v |= (uint32_t)p[i] << (8 * i); return v; }
    if (L->dry) { if (m) lz_note(&L->mlo, &L->mhi, a, n); else lz_note(&L->slo, &L->shi, a, n); return 0; }
    return lz_grd(a, n);
}
static inline void lz_wr(Lz *L, uint32_t a, uint32_t n, uint32_t v) { if (L->dry == 1) lz_note(&L->dlo, &L->dhi, a, n); else if (!L->dry) lz_gwr(a, n, v); }
static inline void lz_kwr(Lz *L, uint32_t a, uint32_t v) { if (!L->dry) lz_gwr(a, 4, v); }      // the stack (checked once)
// a source read that decides the way (token, offset, length bytes): made in both runs, the dry one checks the memory first
static inline int lz_prd(Lz *L, uint32_t a, uint32_t n, uint32_t *v) {
    if (L->dry) {
        if ((a & 0xfff) > 4096 - n || !nat_rp(a, n)) return 0;
        lz_note(&L->slo, &L->shi, a, n);
    }
    *v = lz_grd(a, n);
    return 1;
}
static inline void lz_add(Lz *L, uint32_t a, uint32_t b) {
    uint32_t r = a + b; L->n = r >> 31; L->z = r == 0; L->c = r < a; L->v = (~(a ^ b) & (a ^ r)) >> 31;
}
static inline void lz_sub(Lz *L, uint32_t a, uint32_t b) {
    uint32_t r = a - b; L->n = r >> 31; L->z = r == 0; L->c = a >= b; L->v = ((a ^ b) & (a ^ r)) >> 31;
}
static inline void lz_nz(Lz *L, uint32_t r) { L->n = r >> 31; L->z = r == 0; }

// memcpy(r0, r1, r2 > 3) through the stub 0x1006B332 (movw / movt ip; bx ip) to 0x7916, to its bx lr: the instructions.
static uint32_t lz_memcpy(Lz *L) {
    uint32_t *r = L->r, k = 3 + 4;                      // the stub; cmp r2, #3; bls.w; ands ip, r0, #3; beq.w
    lz_sub(L, r[2], 3);
    r[12] = r[0] & 3; lz_nz(L, r[12]);
    if (r[12]) {                                        // the destination aligned a byte at a time (IT blocks)
        uint32_t a = r[12];
        r[3] = lz_rd(L, 0, r[1], 1); r[1]++;
        lz_sub(L, a, 2);                                // cmp.w ip, #2
        r[2] += a;
        if (a <= 2) { r[12] = lz_rd(L, 0, r[1], 1); r[1]++; }
        lz_wr(L, r[0], 1, r[3]); r[0]++;
        if (a < 2) { r[3] = lz_rd(L, 0, r[1], 1); r[1]++; }
        r[2] -= 4;
        if (a <= 2) { lz_wr(L, r[0], 1, r[12]); r[0]++; }
        if (a < 2) { lz_wr(L, r[0], 1, r[3]); r[0]++; }
        k += 13;
    }
    r[3] = r[1] & 3; lz_nz(L, r[3]); k += 2;            // ands r3, r1, #3; beq.w 0x7A2C
    if (r[3]) {                                         // source not aligned: 0x7956
        lz_sub(L, r[2], 8); r[2] -= 8; k++;
        for (;;) {
            k++;                                        // blo.w
            if (!L->c) break;
            r[3] = lz_rd(L, 0, r[1], 4); r[1] += 4;
            lz_sub(L, r[2], 8); r[2] -= 8;
            r[12] = lz_rd(L, 0, r[1], 4); r[1] += 4;
            lz_wr(L, r[0], 4, r[3]); lz_wr(L, r[0] + 4, 4, r[12]); r[0] += 8;
            k += 5;
        }
        lz_add(L, r[2], 4); r[2] += 4;
        if (!L->n) { r[3] = lz_rd(L, 0, r[1], 4); r[1] += 4; lz_wr(L, r[0], 4, r[3]); r[0] += 4; }
        L->c = (r[2] >> 1) & 1; r[2] <<= 31; lz_nz(L, r[2]);            // lsls r2, r2, #31
        if (L->c) { r[3] = lz_rd(L, 0, r[1], 1); r[1]++; r[12] = lz_rd(L, 0, r[1], 1); r[1]++; }
        if (L->n) { r[2] = lz_rd(L, 0, r[1], 1); r[1]++; }
        if (L->c) { lz_wr(L, r[0], 1, r[3]); r[0]++; lz_wr(L, r[0], 1, r[12]); r[0]++; }
        if (L->n) { lz_wr(L, r[0], 1, r[2]); r[0]++; }
        return k + 17;
    }
    uint32_t s4 = r[4], slr = r[14];                    // both aligned: 0x7A2C, push {r4, lr}
    lz_kwr(L, L->sp - 8, s4); lz_kwr(L, L->sp - 4, slr);
    lz_sub(L, r[2], 32); r[2] -= 32; k += 3;            // push; subs r2, #32; blo.w
    while (L->c) {                                      // ldm.w; subs r2, #32; stm.w; ldm.w; stm.w; bhs.w
        for (int h = 0; h < 2; h++) {
            r[3] = lz_rd(L, 0, r[1], 4); r[4] = lz_rd(L, 0, r[1] + 4, 4); r[12] = lz_rd(L, 0, r[1] + 8, 4); r[14] = lz_rd(L, 0, r[1] + 12, 4);
            r[1] += 16;
            if (!h) { lz_sub(L, r[2], 32); r[2] -= 32; }
            lz_wr(L, r[0], 4, r[3]); lz_wr(L, r[0] + 4, 4, r[4]); lz_wr(L, r[0] + 8, 4, r[12]); lz_wr(L, r[0] + 12, 4, r[14]);
            r[0] += 16;
        }
        k += 6;
    }
    L->c = (r[2] >> 4) & 1; r[12] = r[2] << 28; lz_nz(L, r[12]); k += 4;      // lsls.w ip, r2, #28; itt hs; ldm; stm
    if (L->c) {
        r[3] = lz_rd(L, 0, r[1], 4); r[4] = lz_rd(L, 0, r[1] + 4, 4); r[12] = lz_rd(L, 0, r[1] + 8, 4); r[14] = lz_rd(L, 0, r[1] + 12, 4);
        r[1] += 16;
        lz_wr(L, r[0], 4, r[3]); lz_wr(L, r[0] + 4, 4, r[4]); lz_wr(L, r[0] + 8, 4, r[12]); lz_wr(L, r[0] + 12, 4, r[14]);
        r[0] += 16;
    }
    k += 3;                                             // itt mi; ldmmi; stmmi
    if (L->n) {
        r[3] = lz_rd(L, 0, r[1], 4); r[4] = lz_rd(L, 0, r[1] + 4, 4); r[1] += 8;
        lz_wr(L, r[0], 4, r[3]); lz_wr(L, r[0] + 4, 4, r[4]); r[0] += 8;
    }
    r[4] = s4; r[14] = slr; k++;                        // pop.w {r4, lr}
    L->c = (r[2] >> 2) & 1; r[12] = r[2] << 30; lz_nz(L, r[12]); k += 4;      // lsls.w ip, r2, #30; itt hs; ldr; str
    if (L->c) { r[3] = lz_rd(L, 0, r[1], 4); r[1] += 4; lz_wr(L, r[0], 4, r[3]); r[0] += 4; }
    k += 2;                                             // it eq; bxeq lr
    if (L->z) return k;
    L->c = (r[2] >> 1) & 1; r[2] <<= 31; lz_nz(L, r[2]); k += 1;              // lsls r2, r2, #31
    if (L->c) { r[3] = lz_rd(L, 0, r[1], 2); r[1] += 2; }
    if (L->n) { r[2] = lz_rd(L, 0, r[1], 1); r[1]++; }
    if (L->c) { lz_wr(L, r[0], 2, r[3]); r[0] += 2; }
    if (L->n) { lz_wr(L, r[0], 1, r[2]); r[0]++; }
    return k + 9;                                       // four it and their four, bx lr
}

// LZ4_readLE16 (r0 = r5): push {r4, lr}; mov r4, r0; bl 0x100533E4 (push {r3, lr}; ldr r0, =0x10081888; ldr r0, [r0];
// str r0, [sp]; ldrb.w r0, [sp]; pop {r3, pc}); cbz r0; mov r0, r4; pop.w {r4, lr}; b; ldrh r0, [r0]; bx lr: 15
static inline int lz_le16(Lz *L, const LzC *C, uint32_t ret, uint32_t *t) {
    uint32_t sp = C->sp;
    lz_kwr(L, sp - 8, L->r[4]); lz_kwr(L, sp - 4, ret); lz_kwr(L, sp - 16, L->r[3]); lz_kwr(L, sp - 12, C->r_le16);
    lz_kwr(L, sp - 16, C->one);
    L->r[3] = C->one; L->r[14] = ret;
    if (!lz_prd(L, L->r[5], 2, t)) return 0;
    L->r[0] = *t;
    return 1;
}

// wildCopy8 (0x1005EA.., called with r0 the output, r1 the source, r2 the end): ldr r3, [r1]; str r3, [r0]; ldr r3,
// [r1, #4]; str r3, [r0, #4]; adds r0, #8; adds r1, #8; cmp r0, r2; blo, 8 instructions a round, the bx lr not counted
// here. m: its reads are of the source (0) or of the output (1). The machine's build, for real (not a dry run): the rounds
// (known from r0 and r2 at once) on host memory a stretch at a time, where the stretch's source and its writes (plain RAM)
// each lie in one page; a word at a time in the code's order (the reads after the writes before them: a match that meets
// its own output repeats as in the code), or by memcpy where the two do not meet; a word a stretch cannot take goes
// through lz_rd / lz_wr. r3 the last word loaded (what the last store wrote), the last cmp's flags. 0 = more than 0x4000
// rounds (as the loop's own guard; a real run never gets there: lz_pre or the dry run counted them).
static int lz_wild(Lz *L, int m, uint32_t *k) {
    uint32_t *r = L->r;
#ifndef ARM_NATIVE_VERIFY
    if (!L->dry) {
        uint32_t n = r[0] < r[2] ? (r[2] - r[0] + 7) / 8 : 1;
        if (n > 0x4000) return 0;
        uint32_t len = 8 * n, s0 = r[1], d0 = r[0], i = 0, last = r[3];
        while (i < len) {
            uint32_t s = s0 + i, d = d0 + i, c = len - i, c1 = 4096 - (s & 0xfff), c2 = 4096 - (d & 0xfff);
            if (c1 < c) c = c1;
            if (c2 < c) c = c2;
            c &= ~3u;
            const uint8_t *sp_ = c ? nat_rp(s, c) : 0;
            uint8_t *dp = sp_ ? nat_wp(d, c) : 0;
            if (dp) {
                if (dp + c <= sp_ || sp_ + c <= dp) memcpy(dp, sp_, c);
                else { uint8_t w[4]; for (uint32_t j = 0; j < c; j += 4) { memcpy(w, sp_ + j, 4); memcpy(dp + j, w, 4); } }
                last = LD32(dp + c - 4); i += c;
            } else { last = lz_rd(L, m, s, 4); lz_wr(L, d, 4, last); i += 4; }
        }
        r[3] = last; r[0] = d0 + len; r[1] = s0 + len; lz_sub(L, r[0], r[2]); *k += len;
        return 1;
    }
#endif
    uint32_t n = 0;
    do {
        if (++n > 0x4000) return 0;
        r[3] = lz_rd(L, m, r[1], 4); lz_wr(L, r[0], 4, r[3]); r[3] = lz_rd(L, m, r[1] + 4, 4); lz_wr(L, r[0] + 4, 4, r[3]);
        lz_add(L, r[0], 8); r[0] += 8; lz_add(L, r[1], 8); r[1] += 8; lz_sub(L, r[0], r[2]); *k += 8;
    } while (r[0] < r[2]);
    return 1;
}

// One sequence from the head (r4 op, r5 ip, r7 oend, sb 1, sl the output's start): 1 = done (dry: one the native does)
static int lz_seq(Lz *L, const LzC *C) {
    uint32_t *r = L->r, k, t, tok, sp = C->sp;
    if (!lz_prd(L, r[5], 1, &tok)) return 0;            // ldrb r0, [r5], #1; str r0, [sp, #8]; ldr r0, [sp, #8]
    r[5]++; lz_kwr(L, sp + 8, tok);
    r[6] = tok >> 4;                                    // lsrs r6, r0, #4; cmp.w sb, #0; beq.w; b; cmp r6, #15; bne
    // (the flags until adds r5 below are the code's own business: every one of them is set again there)
    // cmp.w sb; beq; ldr r0, [sp, #0x10]; cmp r5, r0; bhs; movs; b / ldr r1, [sp, #0xc]; cmp r4, r1; bhi; movs; b; tst; beq
    if (r[6] != 15 && r[5] < C->shortiend && r[4] <= C->shortoend) {
        k = 9 + 7 + 5 + 2;
        r[2] = 16; r[1] = r[5]; r[0] = r[4]; r[14] = C->r_cpy; k += 7;  // cmp.w sb; beq; movs r2, #16; b; mov; mov; bl
        k += lz_memcpy(L);
        r[4] += r[6]; r[5] += r[6]; r[8] = tok & 15; r[0] = r[5]; k += 6; // add; add; ldr r0, [sp, #8]; and; mov r0, r5; bl
        if (!lz_le16(L, C, C->r_le16a, &t)) return 0;
        k += 15;
        r[11] = t; lz_add(L, r[5], 2); r[5] += 2; r[6] = r[4] - r[11]; k += 3; // mov fp, r0; adds r5, #2; sub.w r6, r4, fp
        lz_sub(L, r[8], 15); k += 2;                    // cmp.w r8, #15; beq
        if (r[8] != 15) {
            lz_sub(L, r[11], 8); k += 2;                // cmp.w fp, #8; blo
            if (r[11] >= 8) {
                r[0] = 0; lz_sub(L, r[6], C->low); k += 5;      // ldr r0, [sp, #0x34]; cmp r0, #1; beq; cmp r6, sl; blo
                if (r[6] >= C->low) {                   // the 18 bytes: four words and a halfword, then op += ml + 4
                    for (uint32_t i = 0; i < 16; i += 4) { r[0] = lz_rd(L, 1, r[6] + i, 4); lz_wr(L, r[4] + i, 4, r[0]); }
                    r[0] = lz_rd(L, 1, r[6] + 16, 2); lz_wr(L, r[4] + 16, 2, r[0]);
                    r[4] += r[8]; lz_add(L, r[4], 4); r[4] += 4; k += 13;
                    L->k = k;
                    return 1;
                }
            }
        }
        k += 1;                                         // 0x1005E8C0: b 0x1005E8E4
    } else {                                            // 0x1005E7F6 (set L5): the literals the long way
        if (r[6] == 15) {                               // ...; bne; b 0x1005E7F6; cmp r6, #15; bne; movs r0, #0;
            r[0] = 0; lz_kwr(L, sp + 4, 0); r[2] = C->iend - 15; k = 10 + 2 + 8;       // str r0, [sp, #4]; ldr r2, [sp, #0x24];
            if (r[5] >= r[2]) return 0;                 // subs r2, #15; cmp.w sb; beq; cmp r5, r2; bhs
            for (uint32_t nb = 0; ; nb++) {             // ldrb r1, [r5], #1; add r0, r1; movs.w r3, sb; beq; cmp r5, r2; bhs;
                if (nb >= 4096 || !lz_prd(L, r[5], 1, &t)) return 0;            // cmp r1, #255; beq
                r[1] = t; r[5]++; r[0] += t; r[3] = 1; k += 8;
                if (r[5] >= r[2]) return 0;
                if (t != 0xff) break;
            }
            r[6] += r[0];                               // add r6, r0; ldrsb.w r0, [sp, #4]; adds r0, #1; beq; ldr r0, [sp, #0x18];
            if (r[4] + r[6] < r[4] || r[5] + r[6] < r[5]) return 0;     // cbz; adds r0, r4, r6; cmp r0, r4; blo; ldr; cbz;
            r[0] = r[5] + r[6]; k += 14;                // adds r0, r5, r6; cmp r0, r5; blo
        } else k = 9 + 7 + (r[4] <= C->shortoend ? 5 : 4) + 2 + 2;     // ... tst; beq 0x1005E7F6; cmp r6, #15; bne
        r[8] = r[4] + r[6];                             // add.w r8, r4, r6; b; cmp.w sb; beq; sub.w r0, r7, #12; cmp r8, r0; bhi;
        if (r[8] > C->oend - 12 || r[5] + r[6] > C->iend - 8) return 0;  // ldr r0, [sp, #0x24]; adds r1, r5, r6; subs r0, #8;
        k += 14;                                        // cmp r1, r0; bhi; cmp.w sb; bne 0x1005E8C2
        r[2] = r[8]; r[1] = r[5]; r[0] = r[4]; r[14] = C->r_cpy2; k += 4;      // mov r2, r8; mov r1, r5; mov r0, r4; bl
        if (!lz_wild(L, 0, &k)) return 0;               // wildCopy8 of the literals
        k += 1;                                         // bx lr
        r[5] += r[6]; r[4] = r[8]; r[0] = r[5]; k += 4; // add r5, r6; mov r4, r8; mov r0, r5; bl
        if (!lz_le16(L, C, C->r_le16b, &t)) return 0;
        k += 15;
        r[11] = t; lz_add(L, r[5], 2); r[5] += 2; r[6] = r[4] - r[11]; r[0] = tok; r[8] = tok & 15; k += 5;
    }                                                   // (mov fp, r0; adds r5, #2; sub.w r6, r4, fp; ldr r0, [sp, #8]; and)
    // the general match, from 0x1005E8E4
    r[0] = C->dictsize + r[6]; lz_sub(L, r[0], C->low); k += 6;   // ldr [sp,#0x14]; cbz; ldr [sp,#0x38]; add r0, r6; cmp; blo
    if (r[0] < C->low) return 0;
    r[1] = 0; r[0] = r[4]; r[14] = C->r_wild; k += 5;  // ldr r0, [sp, #0x30]; cbnz; movs r1, #0; mov r0, r4; bl
    lz_wr(L, r[4], 4, 0); k += 2;                       // LZ4_write32: str r1, [r0]; bx lr
    lz_sub(L, r[8], 15); k += 2;                        // cmp.w r8, #15; bne
    if (r[8] == 15) {                                   // movs r0, #0; str r0, [sp, #4]; b; ldr r2, [sp, #0x24]; subs r2, #4
        r[0] = 0; lz_kwr(L, sp + 4, 0); r[2] = C->iend - 4; k += 5;
        for (uint32_t nb = 0; ; nb++) {                 // ldrb r1, [r5], #1; add r0, r1; movs.w r3, sb; beq; cmp r5, r2; bhs
            if (nb >= 4096 || !lz_prd(L, r[5], 1, &t)) return 0;
            r[1] = t; r[5]++; r[0] += t; r[3] = 1; k += 6;
            if (r[5] >= r[2]) return 0;
            lz_sub(L, t, 0xff); k += 2;                 // cmp r1, #255; beq
            if (t != 0xff) break;
        }
        r[8] += r[0];                                   // add r8, r0; ldrb.w r0, [sp, #4]; cbnz; ldr r0, [sp, #0x18]; cbz;
        r[0] = r[4] + r[8]; lz_sub(L, r[0], r[4]); k += 8;              // add.w r0, r4, r8; cmp r0, r4; blo
        if (r[0] < r[4]) return 0;
    }
    r[8] += 4; r[0] = 0; lz_sub(L, 0, 2); k += 4;       // add.w r8, #4; ldr r0, [sp, #0x34]; cmp r0, #2; bne
    uint32_t cpy = r[4] + r[8];
    lz_kwr(L, sp + 0x20, cpy); r[0] = 0; k += 4;        // add.w r0, r4, r8; str r0, [sp, #0x20]; ldr r0, [sp, #0x30]; cbz
    lz_sub(L, r[11], 8); k += 2;                        // cmp.w fp, #8; blo
    if (r[11] >= 8) {
        r[0] = lz_rd(L, 1, r[6], 4); lz_wr(L, r[4], 4, r[0]); r[0] = lz_rd(L, 1, r[6] + 4, 4); lz_wr(L, r[4] + 4, 4, r[0]);
        lz_add(L, r[6], 8); r[6] += 8; k += 5;
    } else {                                            // 0x1005EAA0: four bytes, then the tables
        for (uint32_t i = 0; i < 4; i++) { r[0] = lz_rd(L, 1, r[6] + i, 1); lz_wr(L, r[4] + i, 1, r[0]); }
        r[0] = lz_grd(C->inc + 4 * r[11], 4) + r[6];
        r[1] = lz_rd(L, 1, r[0], 4); lz_wr(L, r[4] + 4, 4, r[1]);
        lz_add(L, C->inc, 0x20); r[1] = lz_grd(C->dec + 4 * r[11], 4);
        lz_sub(L, r[0], r[1]); r[6] = r[0] - r[1]; k += 18;
    }
    lz_add(L, r[4], 8); r[4] += 8; k += 1;              // adds r4, #8
    r[0] = cpy; r[1] = C->oend - 12; lz_sub(L, r[0], r[1]); k += 4;      // ldr r0, [sp, #0x20]; sub.w r1, r7, #12; cmp; bhi
    if (r[0] > r[1]) return 0;
    r[0] = lz_rd(L, 1, r[6], 4); lz_wr(L, r[4], 4, r[0]); r[0] = lz_rd(L, 1, r[6] + 4, 4); lz_wr(L, r[4] + 4, 4, r[0]);
    lz_sub(L, r[8], 16); k += 6;                        // ... cmp.w r8, #16; bls 0x1005EA30
    if (r[8] > 16) {                                    // b; add.w r1, r6, #8; add.w r0, r4, #8; ldr r2, [sp, #0x20]; bl
        r[1] = r[6] + 8; r[0] = r[4] + 8; r[2] = cpy; r[14] = C->r_head2; k += 5;
        if (!lz_wild(L, 1, &k)) return 0;               // wildCopy8 of the match
        k += 1;                                         // bx lr
    }
    r[4] = cpy; k += 1;                                 // ldr r4, [sp, #0x20]
    L->k = k;
    return 1;
}

// lo..hi readable memory (write = 0) or RAM a native may store into, one area across pages
static int lz_range(uint64_t lo, uint64_t hi, int write) {
    if (lo >= hi) return 1;
    if (hi > 0x100000000ull) return 0;
    uint32_t p0 = (uint32_t)lo & ~0xfffu, p1 = (uint32_t)(hi - 1) & ~0xfffu;
    int a0 = -1;
    for (uint32_t p = p0; ; p += 0x1000) {
        uint8_t *q;
        if (write ? !nat_dmode(p, &q) : !nat_rp(p, 4096)) return 0;
        if (p0 != p1) { int kk, ar; armmem_lookup(p, &kk, &ar); if (a0 >= 0 && ar != a0) return 0; a0 = ar; }
        if (p == p1) return 1;
    }
}
#define LZ_MEET(a, b, c, d) ((a) < (d) && (c) < (b))
static int lz_ok(const Lz *D) {
    uint64_t klo = D->sp - 16, khi = (uint64_t)D->sp + 0x3c;
    if (D->dlo < D->dhi && (D->dlo < 0x10000u || LZ_MEET(D->dlo, D->dhi, D->slo, D->shi) || LZ_MEET(D->dlo, D->dhi, klo, khi))) return 0;
    if (LZ_MEET(D->slo, D->shi, klo, khi) || LZ_MEET(D->mlo, D->mhi, klo, khi)) return 0;
    return lz_range(D->slo, D->shi, 0) && lz_range(D->mlo, D->mhi, 0) && lz_range(D->dlo, D->dhi, 1);
}
// Any other sequence (long literals, the general match, wildCopy8): its way decided from the token, the length bytes and
// the offset alone, every check lz_seq makes before or between its stores made here first (so the real run cannot stop
// half-way), and ranges that hold the dry run's (each way's reads and writes, the 8-byte rounds counted), checked by the
// same lz_ok; *kmax bounds its instructions. 1 = lz_seq may do it for real without a dry run. (A superset of the dry run's
// ranges passes lz_ok only when they do.)
static int lz_byte(uint32_t a, uint32_t n, uint32_t *v) {
    if ((a & 0xfff) > 4096 - n) return 0;
    const uint8_t *p = nat_rp(a, n);
    if (!p) return 0;
    *v = n == 1 ? p[0] : (uint32_t)p[0] | (uint32_t)p[1] << 8;
    return 1;
}
// q (8 words): the token, the literal length, the token match length field, the offset, the literal length bytes, the
// match length bytes, 1 = the fast literal (memcpy 16), the inc32 / dec32 adjusted match start (m8)
static int lz_pre(const Lz *L, const LzC *C, Lz *D, uint32_t *kmax, uint32_t *q) {
    uint32_t ip = L->r[5], op = L->r[4], tok, t, lit, ml, off, nb = 0, nl8, n2 = 0, op2, m, m8, ip2;
    uint64_t shi, whi, mlo, mhi;
    if (!lz_byte(ip, 1, &tok)) return 0;
    ip++; lit = tok >> 4; ml = tok & 15;
    if (lit != 15 && ip < C->shortiend && op <= C->shortoend) {                 // the fast literal: memcpy 16
        ip2 = ip + lit; op2 = op + lit;
        if (!lz_byte(ip2, 2, &off)) return 0;
        m = op2 - off;
        if (ml != 15 && off >= 8 && m >= C->low) return 0;                     // the 18-byte match: lz_quick's
        shi = (uint64_t)ip + 16; whi = (uint64_t)op + 16; nl8 = 0;
    } else {
        if (lit == 15) {
            uint32_t lim = C->iend - 15;
            if (ip >= lim) return 0;
            for (;;) {
                if (nb >= 4096 || !lz_byte(ip, 1, &t)) return 0;
                ip++; lit += t; nb++;
                if (ip >= lim) return 0;
                if (t != 0xff) break;
            }
            if (op + lit < op || ip + lit < ip) return 0;
        }
        op2 = op + lit;
        if (op2 > C->oend - 12 || ip + lit > C->iend - 8) return 0;
        nl8 = lit <= 8 ? 1 : (lit + 7) / 8;                                     // wildCopy8 of the literals
        if (nl8 > 0x4000) return 0;
        ip2 = ip + lit;
        if (!lz_byte(ip2, 2, &off)) return 0;
        m = op2 - off;
        shi = (uint64_t)ip + 8 * nl8; whi = (uint64_t)op + 8 * nl8;
    }
    if ((uint64_t)ip2 + 2 > shi) shi = (uint64_t)ip2 + 2;
    if (C->dictsize + m < C->low) return 0;                                    // the general match
    uint32_t ip3 = ip2 + 2, nmb = 0;
    if (ml == 15) {
        uint32_t lim = C->iend - 4;
        for (;;) {
            if (nmb >= 4096 || !lz_byte(ip3, 1, &t)) return 0;
            ip3++; ml += t; nmb++;
            if (ip3 >= lim) return 0;
            if (t != 0xff) break;
        }
        if (op2 + ml < op2) return 0;
        if ((uint64_t)ip3 > shi) shi = ip3;
    }
    ml += 4;
    uint32_t cpy = op2 + ml;
    if (off >= 8) { m8 = m + 8; mlo = m; mhi = (uint64_t)m + 8; }
    else {
        uint32_t inc = lz_grd(C->inc + 4 * off, 4), dec = lz_grd(C->dec + 4 * off, 4), mi = m + inc;
        m8 = mi - dec;
        mlo = m < mi ? m : mi; mhi = (uint64_t)m + 4;
        if ((uint64_t)mi + 4 > mhi) mhi = (uint64_t)mi + 4;
        if (m8 < mlo) mlo = m8;
    }
    if (cpy > C->oend - 12) return 0;
    if ((uint64_t)m8 + 8 > mhi) mhi = (uint64_t)m8 + 8;
    if ((uint64_t)op2 + 16 > whi) whi = (uint64_t)op2 + 16;
    if (ml > 16) {
        n2 = (ml - 16 + 7) / 8; if (!n2) n2 = 1;
        if (n2 > 0x4000) return 0;
        if ((uint64_t)m8 + 8 + 8 * (uint64_t)n2 > mhi) mhi = (uint64_t)m8 + 8 + 8 * (uint64_t)n2;
        if ((uint64_t)op2 + 16 + 8 * (uint64_t)n2 > whi) whi = (uint64_t)op2 + 16 + 8 * (uint64_t)n2;
    }
    D->sp = L->sp; D->slo = L->r[5]; D->shi = shi; D->mlo = mlo; D->mhi = mhi; D->dlo = op; D->dhi = whi;
    q[0] = tok; q[1] = lit; q[2] = tok & 15; q[3] = off; q[4] = nb; q[5] = nmb; q[6] = nl8 == 0; q[7] = m8;
    *kmax = 400 + 10 * (nb + nmb) + 10 * (nl8 + n2);
    return 1;
}
// The common sequence (a fast literal under 15 and the 18-byte match: 79% of a power-up's) found from its token and offset
// alone, with the ranges the dry run would note, checked by lz_ok as the dry run's are; then lz_seq does it for real.
// (room: at most about 150 instructions for this way.) 1 = do it without a dry run.
static int lz_quick(const Lz *L, const LzC *C, uint32_t room, uint32_t *qo) {
    uint32_t ip = L->r[5], op = L->r[4];
    if (room < 200 || (ip & 0xfff) > 4095) return 0;
    const uint8_t *tp = nat_rp(ip, 1);
    if (!tp) return 0;
    uint32_t tok = *tp, lit = tok >> 4, ml = tok & 15, ip1 = ip + 1;
    if (lit == 15 || ml == 15 || !(ip1 < C->shortiend) || !(op <= C->shortoend)) return 0;
    uint32_t oa = ip1 + lit;
    if ((oa & 0xfff) > 4094) return 0;
    const uint8_t *q = nat_rp(oa, 2);
    if (!q) return 0;
    uint32_t off = q[0] | (uint32_t)q[1] << 8, op2 = op + lit, m = op2 - off;
    if (off < 8 || m < C->low) return 0;
    Lz D;
    D.sp = L->sp;
    D.slo = ip; D.shi = (uint64_t)ip + 17; if ((uint64_t)ip + 1 + lit + 2 > D.shi) D.shi = (uint64_t)ip + 1 + lit + 2;
    D.mlo = m; D.mhi = (uint64_t)m + 18;
    D.dlo = op; D.dhi = (uint64_t)op + lit + 18;
    qo[0] = tok; qo[1] = off;
    return lz_ok(&D);
}
#ifndef ARM_NATIVE_VERIFY
// lz_quick's sequence done straight on host memory when its source, its writes (plain RAM) and its match each lie in one
// page: the literals by memcpy (lz_ok has shown they do not meet), the match a word at a time in the code's order (an
// offset of 8 or more: no word meets itself; a later word may read an earlier one's bytes, as in the code), the frame's
// words; memcpy's registers (r1, r2, r12) and instruction count from lz_memcpy on the source bytes alone (L->dry 2), the
// rest as lz_seq leaves them for this way. 0 = not in one page each: lz_seq does it.
static int lz_direct(Lz *L, const LzC *C, uint8_t *fr, uint32_t tok, uint32_t off) {
    uint32_t *r = L->r, ip = r[5], op = r[4], lit = tok >> 4, ml = tok & 15, op2 = op + lit, m = op2 - off;
    uint32_t sn = lit + 3 > 17 ? lit + 3 : 17;
    if ((ip & 0xfff) > 4096 - sn || (op & 0xfff) > 4096 - (lit + 18) || (m & 0xfff) > 4096 - 18) return 0;
    const uint8_t *sp_ = ptr(ip, sn), *mp;
    uint8_t *wp = wptr_fast(op, lit + 18);
    if (!sp_ || !wp) return 0;
    Lz M = *L;                                          // memcpy(op, ip + 1, 16): its registers from the source bytes
    M.dry = 2; M.hs = sp_ + 1; M.hsa = ip + 1; M.r[0] = op; M.r[1] = ip + 1; M.r[2] = 16; M.r[14] = C->r_cpy;
    uint32_t km = lz_memcpy(&M);
    memcpy(wp, sp_ + 1, 16);
    mp = ptr(m, 18);                                    // (after the literals: the match may read them)
    if (!mp) return 0;                                  // (cannot happen: lz_ok checked it is memory; the literals are kept)
    uint8_t w[4];
    for (int i = 0; i < 16; i += 4) { memcpy(w, mp + i, 4); memcpy(wp + lit + i, w, 4); }
    memcpy(w, mp + 16, 2); memcpy(wp + lit + 16, w, 2);
    uint8_t *f = fr + 16;                               // the frame: f - n is sp - n
    ST32(f + 8, tok); ST32(f - 8, op2); ST32(f - 4, C->r_le16a); ST32(f - 12, C->r_le16); ST32(f - 16, C->one);
    r[0] = w[0] | (uint32_t)w[1] << 8; r[1] = ip + 17; r[2] = M.r[2]; r[3] = C->one; r[12] = M.r[12];
    uint32_t r4 = op2 + ml; lz_add(L, r4, 4);
    r[4] = r4 + 4; r[5] = ip + 1 + lit + 2; r[6] = m; r[8] = ml; r[11] = off; r[14] = C->r_le16a;
    L->k = 76 + km;
    return 1;
}
// a run of wildCopy8's words (n bytes, a multiple of 4) on host memory in the code's order: each word read after the
// stores before it (a match that meets its own output repeats as in the code); by memcpy when the two do not meet, and 8
// bytes at a time when the output is 8 or more ahead (each byte is then read after its own store, as a word at a time)
static inline void lz_hwords(uint8_t *d, const uint8_t *s, uint32_t n) {
    uint32_t j = 0;
    if (d + n <= s || s + n <= d) { if (n > 64) { memcpy(d, s, n); return; } }
    else if (d < s + 8) { uint8_t w[4]; for (; j < n; j += 4) { memcpy(w, s + j, 4); memcpy(d + j, w, 4); } return; }
    for (; j + 8 <= n; j += 8) { uint8_t v[8]; memcpy(v, s + j, 8); memcpy(d + j, v, 8); }
    if (j < n) { uint8_t w[4]; memcpy(w, s + j, 4); memcpy(d + j, w, 4); }
}
// The other sequences lz_pre accepts (the fast 16 literals or the long way's wildCopy8 of them; then the general match:
// its length bytes, an offset under 8 through inc32 / dec32, its wildCopy8), done on host memory when P's three ranges
// (the source, the output read by the match, the writes: plain RAM) each lie in one page: the stores in the code's order
// and grain, the frame's words as they end, registers, flags and the count as lz_seq leaves them. q from lz_pre.
// 0 = a range not in one page (nothing written): lz_seq does it.
static int lz_direct2(Lz *L, const LzC *C, uint8_t *fr, const Lz *P, const uint32_t *q) {
    uint32_t *r = L->r, tok = q[0], lit = q[1], ml = q[2], off = q[3], nb = q[4], nmb = q[5], fast = q[6], m8 = q[7];
    if (P->slo >> 12 != (P->shi - 1) >> 12 || P->dlo >> 12 != (P->dhi - 1) >> 12 || P->mlo >> 12 != (P->mhi - 1) >> 12) return 0;
    uint32_t slo = (uint32_t)P->slo, dlo = (uint32_t)P->dlo, mlo = (uint32_t)P->mlo;
    const uint8_t *sb = nat_rp(slo, (uint32_t)(P->shi - P->slo)), *mb;
    uint8_t *wb = sb ? nat_wp(dlo, (uint32_t)(P->dhi - P->dlo)) : 0;
    if (!wb || !(mb = nat_rp(mlo, (uint32_t)(P->mhi - P->mlo)))) return 0;
#define LZ_S(a) (sb + ((a) - slo))
#define LZ_W(a) (wb + ((a) - dlo))
#define LZ_M(a) (mb + ((a) - mlo))
    uint8_t *f = fr + 16;                               // the frame: f - n is sp - n
    uint32_t ip = r[5], op = r[4], k, op2 = op + lit, ret, r1, r2, r3, r12 = r[12];
    ST32(f + 8, tok);
    if (fast) {                                         // memcpy(op, ip + 1, 16); its registers from the source bytes
        Lz M = *L;
        M.dry = 2; M.hs = LZ_S(ip + 1); M.hsa = ip + 1; M.r[0] = op; M.r[1] = ip + 1; M.r[2] = 16; M.r[14] = C->r_cpy;
        k = 30 + lz_memcpy(&M) + 6 + 15 + 3 + 2 + (ml != 15 ? 2 + (off >= 8 ? 5 : 0) : 0) + 1;
        memcpy(LZ_W(op), LZ_S(ip + 1), 16);
        r1 = M.r[1]; r2 = M.r[2]; r12 = M.r[12]; r3 = C->one; ret = C->r_le16a;
        ip = ip + 1 + lit;
    } else {                                            // the long way: the length bytes, wildCopy8 of the literals
        uint32_t ipl = ip + 1 + nb, n = lit > 8 ? (lit + 7) / 8 : 1;
        if (lit >= 15) { ST32(f + 4, 0); k = 20 + 8 * nb + 14; }
        else k = 9 + 7 + (op <= C->shortoend ? 5 : 4) + 2 + 2;
        k += 14 + 4 + 8 * n + 1 + 4 + 15 + 5;
        lz_hwords(LZ_W(op), LZ_S(ipl), 8 * n);
        r1 = ipl + 8 * n; r2 = op2; r3 = C->one; ret = C->r_le16b;
        ip = ipl + lit;
    }
    ST32(f - 16, C->one); ST32(f - 12, C->r_le16); ST32(f - 8, op2); ST32(f - 4, ret);   // LZ4_readLE16's words
    ip += 2;                                            // the offset
    uint32_t m = op2 - off;
    k += 6 + 5 + 2 + 2;                                 // the general match: LZ4_write32(op, 0)
    memset(LZ_W(op2), 0, 4);
    r1 = 0;
    if (ml == 15) {                                     // its length bytes
        uint32_t sum = 0;
        for (uint32_t i = 0; i < nmb; i++) sum += *LZ_S(ip + i);
        ST32(f + 4, 0); r2 = C->iend - 4; r3 = 1; r1 = *LZ_S(ip + nmb - 1);
        ip += nmb; ml += sum; k += 5 + 8 * nmb + 8;
    }
    ml += 4;
    uint32_t cpy = op2 + ml, r0;
    ST32(f + 0x20, cpy);
    k += 4 + 4 + 2;
    if (off >= 8) {
        lz_hwords(LZ_W(op2), LZ_M(m), 8);
        k += 5;
    } else {                                            // four bytes, then the tables
        for (uint32_t i = 0; i < 4; i++) *LZ_W(op2 + i) = *LZ_M(m + i);
        uint32_t mi = m + lz_grd(C->inc + 4 * off, 4);
        uint8_t w[4]; memcpy(w, LZ_M(mi), 4); memcpy(LZ_W(op2 + 4), w, 4);       // (the two may meet)
        k += 18;
    }
    k += 1 + 4 + 6;                                     // adds r4, #8; the end check; two words from m8
    lz_hwords(LZ_W(op2 + 8), LZ_M(m8), 8);
    r0 = LD32(LZ_W(op2 + 12)); r1 = C->oend - 12;
    uint32_t r14 = C->r_wild;
    if (ml > 16) {                                      // wildCopy8 of the rest
        uint32_t n2 = (cpy - (op2 + 16) + 7) / 8;
        lz_hwords(LZ_W(op2 + 16), LZ_M(m8 + 8), 8 * n2);
        r3 = LD32(LZ_W(op2 + 16 + 8 * n2 - 4));
        r0 = op2 + 16 + 8 * n2; r1 = m8 + 8 + 8 * n2; r2 = cpy; r14 = C->r_head2;
        lz_sub(L, r0, r2);
        k += 5 + 8 * n2 + 1;
    } else lz_sub(L, ml, 16);
    k += 1;
#undef LZ_S
#undef LZ_W
#undef LZ_M
    r[0] = r0; r[1] = r1; r[2] = r2; r[3] = r3; r[4] = cpy; r[5] = ip; r[6] = m8; r[8] = ml; r[11] = off; r[12] = r12; r[14] = r14;
    L->k = k;
    return 1;
}
// Set L30: the two common ways in a streak on host memory, the registers once at its end. A sequence is taken only when
// lz_quick and lz_direct (or lz_seq after lz_quick) would take it (the fast literal and the 18-byte match), or lz_pre and
// lz_ok with lz_direct2 or lz_seq (the fast literal and the general match): the same checks on the same bytes, with the
// pages the source and the match read readable and the pages written plain RAM (a range across two pages in one area, as
// lz_range has it), and the same stores in the same order and grain. A page that is not plain RAM (one that does not
// exist yet, a noted one), a range over more than two pages, a long literal or anything else ends the streak, and that
// sequence goes the old way. Nothing but these stores runs in a streak (no store goes the interpreter's way), so no page
// changes its kind and the host pointers hold (a lookup only fills the page cache). What a sequence leaves that the next
// one overwrites (the registers, the flags, the frame's words below sp and at [sp, #8]) is made once, for the last one:
// memcpy's r2 and r12 by lz_memcpy on its 16 source bytes (kept from the sequence), the rest as lz_direct / lz_direct2
// leave them; [sp, #0x20] and [sp, #4] as each general match stores them. memcpy's count depends only on the two
// alignments (lz_memcpy with r2 = 16): lz_kmt, filled from lz_memcpy itself the first time.
static uint8_t lz_kmt[16];                              // memcpy(op, ip + 1, 16)'s instructions by op & 3 | (ip + 1 & 3) << 2
static void lz_kmt_fill(void) {
    for (uint32_t i = 0; i < 16; i++) {
        uint8_t z[16] = {0};
        Lz M; memset(&M, 0, sizeof M);
        M.dry = 2; M.r[0] = 0x30400000u + (i & 3); M.r[1] = 0x30300000u + (i >> 2); M.r[2] = 16; M.hs = z; M.hsa = M.r[1];
        lz_kmt[i] = (uint8_t)lz_memcpy(&M);
    }
}
// [lo, hi) readable (write 0) or plain RAM (write 1), in one page or in two of one area (lz_range's rule); a page not in the
// page cache is looked up as nat_rp / nat_wp do (that only fills the page cache: the pointers held stay good)
typedef struct { uint32_t pg; uint8_t *p0, *p1; } LzWin;
static int lz_win(LzWin *w, uint32_t lo, uint64_t hi, int write) {
    if (hi > 0x100000000ull || hi <= lo) return 0;
    uint32_t p0 = lo & ~0xfffu, p1 = (uint32_t)(hi - 1) & ~0xfffu;
    w->pg = p0; w->p1 = 0;
    if (!(w->p0 = write ? nat_wp(p0, 4096) : (uint8_t *)nat_rp(p0, 4096))) return 0;
    if (p1 == p0) return 1;
    if (p1 - p0 != 0x1000u || !(w->p1 = write ? nat_wp(p1, 4096) : (uint8_t *)nat_rp(p1, 4096))) return 0;
    int k0, a0, k1, a1;
    armmem_lookup(p0, &k0, &a0); armmem_lookup(p1, &k1, &a1);
    return a0 == a1;
}
#define LZ_WA(w, a) ((a) - (w)->pg < 4096u ? (w)->p0 + ((a) - (w)->pg) : (w)->p1 + ((a) - (w)->pg - 4096u))
// n bytes (a multiple of 4) from s to d as a word at a time, each word read before it is written (wildCopy8's grain): the
// whole words that lie in one page on both sides by lz_hwords, a word across a page end a byte at a time
static void lz_xwords(const LzWin *dw, uint32_t d, const LzWin *sw, uint32_t s, uint32_t n) {
    for (uint32_t j = 0; j < n; ) {
        uint32_t cs = 4096 - ((s + j) & 0xfff), cd = 4096 - ((d + j) & 0xfff), c = n - j;
        if (cs < c) c = cs;
        if (cd < c) c = cd;
        c &= ~3u;
        if (c) { lz_hwords(LZ_WA(dw, d + j), LZ_WA(sw, s + j), c); j += c; continue; }
        uint8_t w[4];
        for (uint32_t b = 0; b < 4; b++) w[b] = *LZ_WA(sw, s + j + b);
        for (uint32_t b = 0; b < 4; b++) *LZ_WA(dw, d + j + b) = w[b];
        j += 4;
    }
}
// n bytes of b to d (they meet nothing read here)
static void lz_xput(const LzWin *dw, uint32_t d, const uint8_t *b, uint32_t n) {
    uint32_t c = 4096 - (d & 0xfff);
    if (c > n) c = n;
    memcpy(LZ_WA(dw, d), b, c);
    if (c < n) memcpy(LZ_WA(dw, d + c), b + c, n - c);
}
typedef struct {
    const LzC *C; uint8_t *f;                           // the frame: f - n is sp - n
    uint32_t budget, k, ip, op, klo, khi;
    uint64_t klo64, khi64;
    // the last sequence: general (1) or the 18-byte match (0); its ip, op, token, literal length, offset, the token's
    // match length; for the general match its length, cpy, m8, rounds, the next ip, the words for r0 and r3
    uint32_t gen, sip, sop, tok, lit, off, mt, ml, cpy, m8, n2, ipn, w0, r0, r3;
    const uint8_t *src; uint8_t buf[16];                // its 16 literal bytes (src: in its page, or buf)
} LzS;
// lz_pre's checks for the general match after the fast literal: 1 = all pass, the ranges in *shi.. (0 = the old way's)
static inline int lz_gchk(LzS *S, uint32_t ip, uint32_t op, uint32_t l, uint32_t mt, uint32_t o, uint32_t ip3, uint32_t nmb,
                          uint32_t mlv, uint64_t shi, uint32_t *mm8p, uint32_t *nnp, uint64_t *whip, uint64_t *mlop, uint64_t *mhip) {
    const LzC *C = S->C;
    uint32_t op2 = op + l, m = op2 - o, nn = 0, mm8, cp = op2 + mlv;
    uint64_t whi, mlo, mhi;
    (void)mt; (void)ip3;
    if (o >= 8) { mm8 = m + 8; mlo = m; mhi = (uint64_t)m + 8; }
    else {
        uint32_t inc = lz_grd(C->inc + 4 * o, 4), dec = lz_grd(C->dec + 4 * o, 4), mi = m + inc;
        mm8 = mi - dec;
        mlo = m < mi ? m : mi; mhi = (uint64_t)m + 4;
        if ((uint64_t)mi + 4 > mhi) mhi = (uint64_t)mi + 4;
        if (mm8 < mlo) mlo = mm8;
    }
    if (cp > C->oend - 12) return 0;
    if ((uint64_t)mm8 + 8 > mhi) mhi = (uint64_t)mm8 + 8;
    whi = (uint64_t)op + 16;
    if ((uint64_t)op2 + 16 > whi) whi = (uint64_t)op2 + 16;
    if (mlv > 16) {
        nn = (mlv - 16 + 7) / 8; if (!nn) nn = 1;
        if (nn > 0x4000) return 0;
        if ((uint64_t)mm8 + 8 + 8 * (uint64_t)nn > mhi) mhi = (uint64_t)mm8 + 8 + 8 * (uint64_t)nn;
        if ((uint64_t)op2 + 16 + 8 * (uint64_t)nn > whi) whi = (uint64_t)op2 + 16 + 8 * (uint64_t)nn;
    }
    if (400 + 10 * nmb + 10 * nn > S->budget - S->k) return 0;                  // lz_pre's bound
    if (op < 0x10000u || LZ_MEET((uint64_t)op, whi, (uint64_t)ip, shi) || LZ_MEET((uint64_t)op, whi, S->klo64, S->khi64) ||
        LZ_MEET((uint64_t)ip, shi, S->klo64, S->khi64) || LZ_MEET(mlo, mhi, S->klo64, S->khi64)) return 0;      // lz_ok's
    *mm8p = mm8; *nnp = nn; *whip = whi; *mlop = mlo; *mhip = mhi;
    return 1;
}
// what a general match leaves (the stores made): count, frame words, the last sequence
static inline void lz_gend(LzS *S, uint32_t ip, uint32_t op, uint32_t t, uint32_t l, uint32_t o, uint32_t mt, uint32_t nmb,
                           uint32_t mlv, uint32_t mm8, uint32_t nn, uint32_t ip3, uint32_t km) {
    uint32_t cp = op + l + mlv;
    ST32(S->f + 0x20, cp);
    if (mt == 15) ST32(S->f + 4, 0);
    S->k += 30 + km + 6 + 15 + 3 + 2 + (mt != 15 ? 2 + (o >= 8 ? 5 : 0) : 0) + 1 + 6 + 5 + 2 + 2 + (mt == 15 ? 5 + 8 * nmb + 8 : 0) +
            4 + 4 + 2 + (o >= 8 ? 5 : 18) + 1 + 4 + 6 + (mlv > 16 ? 5 + 8 * nn + 1 : 0) + 1;
    S->gen = 1; S->sip = ip; S->sop = op; S->tok = t; S->lit = l; S->off = o; S->mt = mt;
    S->ml = mlv; S->cpy = cp; S->m8 = mm8; S->n2 = nn; S->ipn = ip3;
    S->ip = ip3; S->op = cp;
}
// one general match after the fast literal, its three ranges each in one page in the page cache (s: the token's bytes).
// 1 = done, 0 = not the streak's (the old way), 2 = try lz_sslow
__attribute__((noinline)) static int lz_sgen(LzS *S, const uint8_t *s) {
    const LzC *C = S->C;
    uint32_t ip = S->ip, op = S->op, t = s[0], l = t >> 4, mt = t & 15, o = s[1 + l] | (uint32_t)s[2 + l] << 8, op2 = op + l, m = op2 - o;
    if (C->dictsize + m < C->low) return 0;
    uint32_t ip3 = ip + 3 + l, nmb = 0, mlv = mt, nn, mm8;
    uint64_t shi = (uint64_t)ip + 17, whi, mlo, mhi;
    if (mt == 15) {                                     // the length bytes, in the token's page
        uint32_t lim = C->iend - 4, b;
        for (;;) {
            if (nmb >= 4096) return 0;
            if ((ip3 ^ ip) & ~0xfffu) return 2;
            b = s[ip3 - ip]; ip3++; mlv += b; nmb++;
            if (ip3 >= lim) return 0;
            if (b != 0xff) break;
        }
        if (op2 + mlv < op2) return 0;
        if ((uint64_t)ip3 > shi) shi = ip3;
    }
    mlv += 4;
    if (o >= 8 && ip < 0xffffe000u && op < 0xffffe000u && m < 0xffffe000u) {
        // the same in 32 bits: each range first found in one page (else lz_sslow's), so that no end wraps; the match
        // [m, m + 16 + 8 rounds), the writes [op, op + lit + 16 + 8 rounds)
        uint32_t cp = op2 + mlv, sl = ip3 - ip > 17 ? ip3 - ip : 17, dl, ln;
        nn = 0;
        if (cp > C->oend - 12) return 0;
        if (mlv > 16) { nn = (mlv - 16 + 7) / 8; if (nn > 0x4000) return 0; }
        if (400 + 10 * nmb + 10 * nn > S->budget - S->k || op < 0x10000u) return 0;      // lz_pre's bound
        dl = l + 16 + 8 * nn; ln = 16 + 8 * nn;
        if ((ip & 0xfff) + sl > 4096 || (op & 0xfff) + dl > 4096 || (m & 0xfff) + ln > 4096) return 2;
        if (LZ_MEET(op, op + dl, ip, ip + sl) || LZ_MEET(op, op + dl, S->klo, S->khi) || LZ_MEET(ip, ip + sl, S->klo, S->khi) ||
            LZ_MEET(m, m + ln, S->klo, S->khi)) return 0;       // lz_ok's
        uint8_t *wb = wptr_fast(op, dl);
        const uint8_t *mb = ptr(m, ln);
        if (!wb || !mb) return 2;
        memcpy(wb, s + 1, 16);                          // lz_direct2's stores
        memset(wb + l, 0, 4);
        lz_hwords(wb + l, mb, 8);
        lz_hwords(wb + l + 8, mb + 8, 8);
        if (nn) lz_hwords(wb + l + 16, mb + 16, 8 * nn);
        S->r0 = LD32(wb + l + 12); S->r3 = nn ? LD32(wb + l + 16 + 8 * nn - 4) : 0;
        S->src = s + 1;
        lz_gend(S, ip, op, t, l, o, mt, nmb, mlv, m + 8, nn, ip3, lz_kmt[(op & 3) | ((ip + 1) & 3) << 2]);
        return 1;
    }
    if (!lz_gchk(S, ip, op, l, mt, o, ip3, nmb, mlv, shi, &mm8, &nn, &whi, &mlo, &mhi)) return 0;
    if (ip >> 12 != (shi - 1) >> 12 || op >> 12 != (whi - 1) >> 12 || mlo >> 12 != (mhi - 1) >> 12) return 2;
    uint8_t *wb = wptr_fast(op, (uint32_t)(whi - op));
    const uint8_t *mb = ptr((uint32_t)mlo, (uint32_t)(mhi - mlo));
    if (!wb || !mb) return 2;
#define LZ_W(a) (wb + ((a) - op))
#define LZ_M(a) (mb + ((a) - (uint32_t)mlo))
    memcpy(LZ_W(op), s + 1, 16);                        // lz_direct2's stores
    memset(LZ_W(op2), 0, 4);
    if (o >= 8) lz_hwords(LZ_W(op2), LZ_M(m), 8);
    else {
        for (uint32_t i = 0; i < 4; i++) *LZ_W(op2 + i) = *LZ_M(m + i);
        uint32_t mi = m + lz_grd(C->inc + 4 * o, 4);
        uint8_t w[4]; memcpy(w, LZ_M(mi), 4); memcpy(LZ_W(op2 + 4), w, 4);
    }
    lz_hwords(LZ_W(op2 + 8), LZ_M(mm8), 8);
    if (mlv > 16) lz_hwords(LZ_W(op2 + 16), LZ_M(mm8 + 8), 8 * nn);
    S->r0 = LD32(LZ_W(op2 + 12)); S->r3 = mlv > 16 ? LD32(LZ_W(op2 + 16 + 8 * nn - 4)) : 0;
#undef LZ_W
#undef LZ_M
    S->src = s + 1;
    lz_gend(S, ip, op, t, l, o, mt, nmb, mlv, mm8, nn, ip3, lz_kmt[(op & 3) | ((ip + 1) & 3) << 2]);
    return 1;
}
// one sequence of either way through windows: a range in one page or across two of one area. 1 = done, 0 = the old way's
__attribute__((noinline)) static int lz_sslow(LzS *S) {
    const LzC *C = S->C;
    uint32_t ip = S->ip, op = S->op;
    LzWin sw, dw, mw;
    if (!lz_win(&sw, ip, (uint64_t)ip + 17, 0)) return 0;
#define LZ_SB(a) (*LZ_WA(&sw, (a)))
    uint32_t t = LZ_SB(ip), l = t >> 4, mt = t & 15, ipo = ip + 1 + l;
    if (l == 15 || !(ip + 1 < C->shortiend) || !(op <= C->shortoend) || (ipo & 0xfff) > 4094) return 0;
    uint32_t o = LZ_SB(ipo) | (uint32_t)LZ_SB(ipo + 1) << 8, op2 = op + l, m = op2 - o, km = lz_kmt[(op & 3) | ((ip + 1) & 3) << 2];
    uint8_t sb[16];                                     // (into buf only once the sequence is done)
    for (uint32_t i = 0; i < 16; i++) sb[i] = LZ_SB(ip + 1 + i);
    if (mt != 15 && o >= 8 && m >= C->low) {            // lz_quick's
        uint64_t shi = (uint64_t)ip + 17, dhi = (uint64_t)op + l + 18, mhi = (uint64_t)m + 18;
        if (S->budget - S->k < 200 || op < 0x10000u) return 0;
        if (LZ_MEET((uint64_t)op, dhi, (uint64_t)ip, shi) || LZ_MEET((uint64_t)op, dhi, S->klo64, S->khi64) ||
            LZ_MEET((uint64_t)ip, shi, S->klo64, S->khi64) || LZ_MEET((uint64_t)m, mhi, S->klo64, S->khi64)) return 0;
        if (!lz_win(&dw, op, dhi, 1) || !lz_win(&mw, m, mhi, 0)) return 0;
        lz_xput(&dw, op, sb, 16);
        lz_xwords(&dw, op2, &mw, m, 16);
        uint8_t w[2];
        for (uint32_t b = 0; b < 2; b++) w[b] = *LZ_WA(&mw, m + 16 + b);
        for (uint32_t b = 0; b < 2; b++) *LZ_WA(&dw, op2 + 16 + b) = w[b];
        S->k += 76 + km;
        S->gen = 0; S->sip = ip; S->sop = op; S->tok = t; S->lit = l; S->off = o; S->mt = mt; S->w0 = w[0] | (uint32_t)w[1] << 8;
        memcpy(S->buf, sb, 16); S->src = S->buf;
        S->ip = ip + 3 + l; S->op = op2 + mt + 4;
        return 1;
    }
    if (C->dictsize + m < C->low) return 0;             // lz_pre's
    uint32_t ip3 = ip + 3 + l, nmb = 0, mlv = mt, nn, mm8;
    uint64_t shi = (uint64_t)ip + 17, whi, mlo, mhi;
    if (mt == 15) {
        uint32_t lim = C->iend - 4, b;
        for (;;) {
            if (nmb >= 4096) return 0;
            if (ip3 - sw.pg >= 4096u && !sw.p1 && !lz_win(&sw, ip, (uint64_t)ip3 + 1, 0)) return 0;
            if (ip3 - sw.pg >= 8192u) return 0;
            b = LZ_SB(ip3); ip3++; mlv += b; nmb++;
            if (ip3 >= lim) return 0;
            if (b != 0xff) break;
        }
        if (op2 + mlv < op2) return 0;
        if ((uint64_t)ip3 > shi) shi = ip3;
    }
    mlv += 4;
    if (!lz_gchk(S, ip, op, l, mt, o, ip3, nmb, mlv, shi, &mm8, &nn, &whi, &mlo, &mhi)) return 0;
    if (!lz_win(&sw, ip, shi, 0) || !lz_win(&dw, op, whi, 1) || !lz_win(&mw, (uint32_t)mlo, mhi, 0)) return 0;
    lz_xput(&dw, op, sb, 16);
    { static const uint8_t z4[4]; lz_xput(&dw, op2, z4, 4); }
    if (o >= 8) lz_xwords(&dw, op2, &mw, m, 8);
    else {
        for (uint32_t i = 0; i < 4; i++) *LZ_WA(&dw, op2 + i) = *LZ_WA(&mw, m + i);
        uint32_t mi = m + lz_grd(C->inc + 4 * o, 4);
        lz_xwords(&dw, op2 + 4, &mw, mi, 4);
    }
    lz_xwords(&dw, op2 + 8, &mw, mm8, 8);
    if (mlv > 16) lz_xwords(&dw, op2 + 16, &mw, mm8 + 8, 8 * nn);
    uint32_t r0 = 0, r3 = 0;
    for (uint32_t b = 0; b < 4; b++) r0 |= (uint32_t)*LZ_WA(&dw, op2 + 12 + b) << 8 * b;
    if (mlv > 16) for (uint32_t b = 0; b < 4; b++) r3 |= (uint32_t)*LZ_WA(&dw, op2 + 16 + 8 * nn - 4 + b) << 8 * b;
#undef LZ_SB
    S->r0 = r0; S->r3 = r3; memcpy(S->buf, sb, 16); S->src = S->buf;
    lz_gend(S, ip, op, t, l, o, mt, nmb, mlv, mm8, nn, ip3, km);
    return 1;
}
// Returns the sequences done (*kp and L advanced as the old ways leave them), 0 = none (L untouched).
static uint32_t lz_streak(Lz *L, const LzC *C, uint8_t *fr, uint32_t budget, uint32_t *kp) {
    if (C->sp >= 0xffffe000u) return 0;                 // (the frame below the last pages: no end below wraps)
    if (!lz_kmt[0]) lz_kmt_fill();
    LzS S;
    S.C = C; S.f = fr + 16; S.budget = budget; S.klo = C->sp - 16; S.khi = C->sp + 0x3c; S.klo64 = C->sp - 16; S.khi64 = (uint64_t)C->sp + 0x3c;
    const uint32_t shortiend = C->shortiend, shortoend = C->shortoend, low = C->low, klo = S.klo, khi = S.khi;
    uint32_t ip = L->r[5], op = L->r[4], k = *kp, ns = 0;
    // the last page each of the source, the writes and the match found in the page cache, and its memory: a page's kind
    // cannot change in a streak, so it stays what the page cache would answer (memory 0 = none yet)
    uint32_t spg = 1, dpg = 1, mpg = 1;
    const uint8_t *sbp = 0, *mbp = 0; uint8_t *dbp = 0;
    for (;;) {
        const uint8_t *s;                               // the token, the 16 literal bytes, the offset in one page
        if (sbp && ip - spg <= 4096 - 17) s = sbp + (ip - spg);
        else if ((s = ptr(ip, 17)) != 0) { spg = ip & ~0xfffu; sbp = s - (ip & 0xfff); }
        if (s) {
            uint32_t t = s[0], l = t >> 4, mt = t & 15;
            if (l == 15 || !(ip + 1 < shortiend) || !(op <= shortoend)) break;
            uint32_t o = s[1 + l] | (uint32_t)s[2 + l] << 8, op2 = op + l, m = op2 - o;
            if (mt != 15 && o >= 8 && m >= low) {       // lz_quick's: the 18-byte match
                if (budget - k < 200 || op < 0x10000u) break;
                uint8_t *wp;
                const uint8_t *mp;
                if (dbp && op - dpg <= 4096 - 18 - l) wp = dbp + (op - dpg);
                else if ((wp = op < 0xfffff000u ? wptr_fast(op, l + 18) : 0) != 0) { dpg = op & ~0xfffu; dbp = wp - (op & 0xfff); }
                if (mbp && m - mpg <= 4096 - 18) mp = mbp + (m - mpg);
                else if ((mp = ptr(m, 18)) != 0) { mpg = m & ~0xfffu; mbp = mp - (m & 0xfff); }
                if (!wp || !mp) goto slow;
                if ((op < ip + 17 && ip < op + l + 18) || (op < khi && klo < op + l + 18) || (ip < khi && klo < ip + 17) ||
                    (m < khi && klo < m + 18)) break;   // lz_ok's meets (an end that wraps is in the last page: none meets)
                memcpy(wp, s + 1, 16);                  // lz_direct's stores; the match 8 or more ahead of its output:
                uint8_t v[8];                           // 8 bytes at a time read after their stores, as a word at a time
                memcpy(v, mp, 8); memcpy(wp + l, v, 8); memcpy(v, mp + 8, 8); memcpy(wp + l + 8, v, 8);
                memcpy(v, mp + 16, 2); memcpy(wp + l + 16, v, 2);
                k += 76 + lz_kmt[(op & 3) | ((ip + 1) & 3) << 2];
                S.gen = 0; S.sip = ip; S.sop = op; S.src = s + 1; S.w0 = v[0] | (uint32_t)v[1] << 8;
                ip += 3 + l; op = op2 + mt + 4;
                ns++;
                continue;
            }
            S.ip = ip; S.op = op; S.k = k;              // the general match
            int g = lz_sgen(&S, s);
            if (g == 1) { ip = S.ip; op = S.op; k = S.k; ns++; continue; }
            if (!g) break;
        }
    slow:
        S.ip = ip; S.op = op; S.k = k;
        if (!lz_sslow(&S)) break;
        ip = S.ip; op = S.op; k = S.k; ns++;
    }
    if (!ns) return 0;
    uint32_t *r = L->r, sip = S.sip, sop = S.sop, tok, lit, off, mt;
    if (!S.gen && S.src != S.buf) {                     // (the fast 18-byte match keeps only its place: its bytes are there)
        tok = S.src[-1]; lit = tok >> 4; mt = tok & 15; off = S.src[lit] | (uint32_t)S.src[lit + 1] << 8;
    } else { tok = S.tok; lit = S.lit; off = S.off; mt = S.mt; }
    uint32_t op2 = sop + lit;
    uint8_t *f = S.f;
    Lz M = *L;                                          // the last sequence's memcpy(op, ip + 1, 16): its registers
    M.dry = 2; M.hs = S.src; M.hsa = sip + 1; M.r[0] = sop; M.r[1] = sip + 1; M.r[2] = 16; M.r[14] = C->r_cpy;
    lz_memcpy(&M);
    ST32(f + 8, tok); ST32(f - 16, C->one); ST32(f - 12, C->r_le16); ST32(f - 8, op2); ST32(f - 4, C->r_le16a);
    r[11] = off; r[12] = M.r[12];
    if (!S.gen) {                                       // as lz_direct leaves it
        uint32_t r4 = op2 + mt;
        r[0] = S.w0; r[1] = sip + 17; r[2] = M.r[2]; r[3] = C->one;
        lz_add(L, r4, 4);
        r[4] = r4 + 4; r[5] = sip + 3 + lit; r[6] = op2 - off; r[8] = mt; r[14] = C->r_le16a;
    } else {                                            // as lz_direct2 leaves it
        r[0] = S.r0; r[1] = C->oend - 12; r[2] = mt == 15 ? C->iend - 4 : M.r[2]; r[3] = mt == 15 ? 1 : C->one; r[14] = C->r_wild;
        if (S.ml > 16) {
            r[3] = S.r3; r[0] = op2 + 16 + 8 * S.n2; r[1] = S.m8 + 8 + 8 * S.n2; r[2] = S.cpy; r[14] = C->r_head2;
            lz_sub(L, r[0], r[2]);
        } else lz_sub(L, S.ml, 16);
        r[4] = S.cpy; r[5] = S.ipn; r[6] = S.m8; r[8] = S.ml;
    }
    *kp = k;
    return ns;
}
#endif
#endif

// A delay loop at 0x37F2 (in 0x37EA, which counts a stack word down from 0x90A, 2315 rounds, at every wake-up and
// power-up): ldr r1, [sp]; subs r2, r1, #1; str r2, [sp]; bhs 0x37F2, 4 instructions a round. The rounds that go round
// again (the word above 0), or as many as fit, at the head (reached by the bhs); the round that leaves is the code's.
// At least 10 rounds (the verify build: one); the stack word plain RAM in the page cache.
static inline __attribute__((always_inline)) uint32_t nat_delay_r(const NatRom *NR, NatOut *o, uint32_t budget) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t sp = cpu.r[13];
    if (cpu.itstate || (sp & 3)) return 0;
    uint8_t *p = nat_wp(sp, 4);
    if (!p) return 0;
    uint32_t v = LD32(p), n = budget / 4;
    if (n > v) n = v;
#ifdef ARM_NATIVE_VERIFY
    if (n > 1) n = 1;
#else
    if (n < 10) return 0;
#endif
    if (!n) return 0;
    uint32_t a = v - n + 1, res = a - 1;            // the last round: r1 = a, r2 = a - 1 (no borrow: a >= 1)
    NL_ST32(p, sp, res);
    NL_R(1, a); NL_R(2, res); NL_NZ(res); NL_CV(1, ((a ^ 1) & (a ^ res)) >> 31); NL_R(15, NR->delay_head);
#ifdef ARM_NATIVE_VERIFY
    o->k = 4 * n;
#endif
    return 4 * n;
#else
    (void)budget;
    return 0;
#endif
}
__attribute__((noinline)) static uint32_t nat_delay(NatOut *o, uint32_t budget) { return nat_delay_r(&NR_PARTY, o, budget); }
__attribute__((noinline)) static uint32_t nat_delay3(NatOut *o, uint32_t budget) { return nat_delay_r(&NR_V3, o, budget); }

static inline __attribute__((always_inline)) uint32_t nat_lz4_r(const NatRom *NR, NatOut *o, uint32_t budget, int entry) {
    (void)o;
#ifdef ARM_PAGED_MEM
    uint32_t sp = cpu.r[13], k = 0, ns = 0;
    if (cpu.itstate || cpu.r[9] != 1 || (sp & 3) || ((sp - 16) >> 12) != ((sp + 0x3b) >> 12)) return 0;
    const uint8_t *st = nat_wp(sp - 16, 0x4c);
    if (!st || !nat_rp(NR->lz_one, 0x44)) return 0;
    st += 16;                                           // the frame: [sp + 0x0c .. 0x38]
    if (LD32(st + 0x34) || LD32(st + 0x30) || LD32(st + 0x14) != 1 || LD32(st + 0x18) != 1) return 0;
    LzC C = {sp, LD32(st + 0x10), LD32(st + 0xc), LD32(st + 0x24), LD32(st + 0x38), cpu.r[7], cpu.r[10], rd32(NR->lz_one),
       NR->lz_inc, NR->lz_dec, NR->lz_r_le16, NR->lz_r_cpy, NR->lz_r_le16a, NR->lz_r_cpy2, NR->lz_r_le16b, NR->lz_r_wild, NR->lz_r_head2};
    if (!(C.one & 0xff)) return 0;
    Lz L;
    for (int i = 0; i < 13; i++) L.r[i] = cpu.r[i];
    L.r[13] = sp; L.r[14] = cpu.r[14]; L.n = FN(); L.z = FZ(); L.c = cpu.c; L.v = cpu.v; L.sp = sp; L.dry = 0; L.k = 0;
    if (entry) { L.r[4] = LD32(st + 0x20); k = 1; }    // ldr r4, [sp, #0x20]
    if (k > budget) return 0;
#ifdef ARM_NATIVE_VERIFY
    uint32_t nmax = entry ? 0 : 1;
    lz_on = 0; lz_ovf = 0;
#else
    uint32_t nmax = 0xffffffffu;
#endif
    while (ns < nmax) {
        uint32_t qo[2];
#ifndef ARM_NATIVE_VERIFY
        ns += lz_streak(&L, &C, (uint8_t *)st - 16, budget, &k);      // (then the next sequence the old way, if any)
#endif
        if (lz_quick(&L, &C, budget - k, qo)) {
#ifndef ARM_NATIVE_VERIFY
            if (!lz_direct(&L, &C, (uint8_t *)st - 16, qo[0], qo[1]))
#endif
                lz_seq(&L, &C);
            k += L.k; ns++; continue;
        }
        {   Lz P; uint32_t kmax, q[8];
            if (lz_pre(&L, &C, &P, &kmax, q) && kmax <= budget - k && lz_ok(&P)) {
#ifndef ARM_NATIVE_VERIFY
                if (!lz_direct2(&L, &C, (uint8_t *)st - 16, &P, q))
#endif
                    lz_seq(&L, &C);
                k += L.k; ns++; continue;
            }
        }
        Lz D = L;
        D.dry = 1; D.slo = D.mlo = D.dlo = ~0ull; D.shi = D.mhi = D.dhi = 0;
        if (!lz_seq(&D, &C) || D.k > budget - k || !lz_ok(&D)) break;
        lz_seq(&L, &C);
        k += L.k; ns++;
    }
#ifdef ARM_NATIVE_VERIFY
    if (lz_ovf || (!ns && !entry)) return 0;
    for (int i = 0; i < lz_on; i++) nat_log_w(lz_oa[i], lz_ov[i], 1);
#else
    if (!ns) return 0;
#endif
    for (int i = 0; i < 13; i++) NL_R(i, L.r[i]);
    NL_R(14, L.r[14]); NL_R(15, NR->lz_head);
#ifdef ARM_NATIVE_VERIFY
    o->n = L.n; o->z = L.z; o->c = L.c; o->v = L.v; o->k = k;
#else
    cpu.n = L.n << 31; cpu.z = !L.z; cpu.c = L.c; cpu.v = L.v;
#endif
    return k;
#else
    (void)budget; (void)entry;
    return 0;
#endif
}
__attribute__((noinline)) static uint32_t nat_lz4(NatOut *o, uint32_t budget, int entry) { return nat_lz4_r(&NR_PARTY, o, budget, entry); }
__attribute__((noinline)) static uint32_t nat_lz43(NatOut *o, uint32_t budget, int entry) { return nat_lz4_r(&NR_V3, o, budget, entry); }

static int native_compute(const Native *f, NatOut *o, uint32_t budget) {
    for (int i = 0; i < 16; i++) o->r[i] = cpu.r[i];
    o->n = FN(); o->z = FZ(); o->c = cpu.c; o->v = cpu.v;
    o->cp_n = 0; o->reads = 0; o->cp_and = 0xffffffffu; o->cp_fill = 0;
    nat_nlog = 0;
    int ok;
    switch (f->kind) {
    case NAT_LOOP16: ok = nat_loop16(f, o, budget); break;
    case NAT_WORDCOPY: ok = nat_wordcopy(f, o, budget); break;
    case NAT_ULDIVMOD: ok = nat_uldivmod(f, o, budget); break;
    case NAT_SCALER_WAIT: ok = nat_scaler_wait(f, o, budget); break;
    case NAT_MASKCOPY: ok = nat_maskcopy(f, o, budget); break;
    case NAT_FILL8: ok = nat_fill8(f, o, budget); break;
    case NAT_DDIV: ok = nat_ddiv(f, o, budget); break;
    case NAT_SCALER_WAIT3: ok = nat_scaler_wait3(f, o, budget); break;
    case NAT_DDIV3: ok = nat_ddiv3(f, o, budget); break;
#ifdef ARM_NATIVE_VERIFY
    case NAT_CAMLINE: ok = nat_camline(o, budget) != 0; break;       // (the machine's build calls these directly)
    case NAT_TASKSWITCH: ok = nat_taskswitch(o, budget) != 0; break;
    case NAT_TICK: ok = nat_tick(o, budget) != 0; break;
    case NAT_CRC16: ok = nat_crc16(o, budget, f->src) != 0; break;
    case NAT_FILL16: case NAT_CLR32: case NAT_CPY32: case NAT_CPY8U: ok = nat_block(f, o, budget) != 0; break;
    case NAT_LZ4: ok = nat_lz4(o, budget, f->src) != 0; break;
    case NAT_LZ4_3: ok = nat_lz43(o, budget, f->src) != 0; break;
    case NAT_DELAY: ok = nat_delay(o, budget) != 0; break;
    case NAT_SORT: ok = nat_sort(o, budget) != 0; break;
    case NAT_TSEARCH: ok = nat_tsearch(o, budget) != 0; break;
    case NAT_FLAGS4: ok = nat_flags4(o, budget) != 0; break;
    case NAT_ZSKIP: ok = nat_zskip(f, o, budget) != 0; break;
    case NAT_DATE: ok = nat_date(o, budget) != 0; break;
    case NAT_S2D: ok = nat_s2d(o, budget) != 0; break;
    case NAT_PET5: ok = nat_pet5(o, budget) != 0; break;
    case NAT_CHAIN: ok = nat_chain(f, o, budget) != 0; break;
    case NAT_CHAIN2: ok = nat_chain2(o, budget) != 0; break;
    case NAT_CHAIN3: ok = nat_chain3(o, budget) != 0; break;
    case NAT_EV3: ok = nat_ev3(o, budget) != 0; break;
    case NAT_SCAN: ok = nat_scan(f, o, budget) != 0; break;
    case NAT_NODE7: ok = nat_node7(o, budget) != 0; break;
    case NAT_PCACHE: ok = nat_pcache(o, budget) != 0; break;
    case NAT_RAMP: ok = nat_ramp(o, budget) != 0; break;
    case NAT_D616: ok = nat_d616(o, budget) != 0; break;
    case NAT_COLOUR: ok = nat_colour(o, budget) != 0; break;
    case NAT_WAITB: ok = nat_waitb(o, budget) != 0; break;
    case NAT_WAITB3: ok = nat_waitb3(o, budget) != 0; break;
    case NAT_SQRT: ok = nat_sqrt(o, budget) != 0; break;
    case NAT_DESC: ok = nat_desc(o, budget) != 0; break;
    case NAT_BUILD: ok = nat_build(o, budget) != 0; break;
    case NAT_PXW: ok = nat_pxw(o, budget) != 0; break;
    case NAT_RDBACK: ok = nat_rdback(o, budget) != 0; break;
    case NAT_PREAD: ok = nat_pread(o, budget) != 0; break;
    case NAT_UNPACK6: ok = nat_unpack6(o, budget) != 0; break;
    case NAT_TASKSWITCH3: ok = nat_taskswitch3(o, budget) != 0; break;
    case NAT_TICK3: ok = nat_tick3(o, budget) != 0; break;
    case NAT_CRC16_3: ok = nat_crc16_3(o, budget, f->src) != 0; break;
    case NAT_DELAY3: ok = nat_delay3(o, budget) != 0; break;
    case NAT_TSEARCH3: ok = nat_tsearch3(o, budget) != 0; break;
    case NAT_DATE3: ok = nat_date3(o, budget) != 0; break;
    case NAT_S2D3: ok = nat_s2d3(o, budget) != 0; break;
    case NAT_EV3_3: ok = nat_ev33(o, budget) != 0; break;
    case NAT_NODE7_3: ok = nat_node73(o, budget) != 0; break;
    case NAT_RAMP3: ok = nat_ramp3(o, budget) != 0; break;
    case NAT_UNPACK6_3: ok = nat_unpack6_3(o, budget) != 0; break;
    case NAT_BSRCH3: ok = nat_bsrch3(o, budget) != 0; break;
    case NAT_ISQRT3: ok = nat_isqrt3(o, budget) != 0; break;
    case NAT_NIB3: ok = nat_nib3(o, budget) != 0; break;
    case NAT_PET5_3: ok = nat_pet53(o, budget) != 0; break;
    case NAT_FLAGS4_3: ok = nat_flags43(o, budget) != 0; break;
    case NAT_ZSKIP3: ok = nat_zskip3(f, o, budget) != 0; break;
    case NAT_OSCAN3: ok = nat_oscan3(f, o, budget) != 0; break;
    case NAT_COLOUR3: ok = nat_colour3(o, budget) != 0; break;
    case NAT_CAMLINE3: ok = nat_camline3(o, budget) != 0; break;
    case NAT_RDBACK3: ok = nat_rdback3(o, budget) != 0; break;
    case NAT_PXW3: ok = nat_pxw3(o, budget) != 0; break;
    case NAT_BUILD3: ok = nat_build3(o, budget) != 0; break;
    case NAT_DESC3: ok = nat_desc3(o, budget) != 0; break;
    case NAT_PCACHE3: ok = nat_pcache3(o, budget) != 0; break;
    case NAT_MWAIT: ok = nat_mwait(f, o, budget) != 0; break;
    case NAT_VBWAIT: ok = nat_vbwait(f, o, budget) != 0; break;
    case NAT_MWAIT3: ok = nat_mwait3(f, o, budget) != 0; break;
    case NAT_VBWAIT3: ok = nat_vbwait3(f, o, budget) != 0; break;
#endif
    default: ok = 0;
    }
    return ok && nat_nlog <= NAT_LOG;
}

static void spec_put(uint32_t pc, int kind, int idx) {
    filt[(pc >> 6) & 31] |= 1u << ((pc >> 1) & 31);
    for (uint32_t h = (pc >> 1) & (SPEC_N - 1), i = 0; i < SPEC_N; h = (h + 1) & (SPEC_N - 1), i++)
        if (spec[h].kind == SPEC_NONE) { spec[h].pc = pc; spec[h].kind = (uint8_t)kind; spec[h].idx = (uint8_t)idx; return; }
}
// The filter and the table from idle_pc, idle_tab and natives (after any change to them).
static void spec_rebuild(void) {
    memset(filt, 0, sizeof filt); memset(spec, 0, sizeof spec);
    if (idle_pc != 0xffffffffu) spec_put(idle_pc, SPEC_IDLE, 0);
    for (int i = 0; i < nidle; i++) spec_put(idle_tab[i], SPEC_GUARD, i);
    for (int i = 0; i < nnat; i++) spec_put(natives[i].pc, SPEC_NATIVE, i);
}
// The table entry for pc, or -1 (the filter hit by chance).
static int spec_at(uint32_t pc) {
    for (uint32_t h = (pc >> 1) & (SPEC_N - 1), i = 0; i < SPEC_N; h = (h + 1) & (SPEC_N - 1), i++) {
        if (spec[h].kind == SPEC_NONE) return -1;
        if (spec[h].pc == pc) return (int)h;
    }
    return -1;
}

#ifndef ARM_NATIVE_VERIFY
// ---- The host's QR hook (README "Download codes", "The host's hook"). Not a native in the sense above: with the hook on
// (pix_qr_host), the code reader's task (Party 0x10046B3E, v3 0x1003E026) does not make its picture and does not run its
// decoder; the host answers the decoder's call. Entries (arm_natives_qr) at the two callees, each called from one place:
// - NAT_QRPIC, the picture step (Party 0x10046AB4 from 0x10046B92, v3 0x1003DF9C from 0x1003E074): returns at once.
//   Its only output, the 192 x 192 Y picture, is read by nothing but the decoder.
// - NAT_QRDEC, the decoder (Party 0x10070778 from 0x10046BA8, v3 0x1006797C from 0x1003E08A; r2 = out): with a payload
//   waiting, its n bytes and a 0 after them go to out (exactly what the decoder writes after a read: the segment's
//   bytes and a terminator, nothing else) and r0 = 1; the payload is taken. With none, r0 = 0 and nothing is written
//   (after a real "not found" the decoder leaves its message in out and its pointer at 0x300013C0: nothing outside the
//   decoder reads either).
// Both return to lr (as `bx lr`), r1-r3, r12, lr and the flags as at the entry: the code after either call reads only r0
// (and the flags only after its own cmp). Each costs 1 cycle, the return's: so it always fits the budget and never
// leaves the work to the program's code. They decline only when lr is not the one call's return (Native.exit).
// The payload is the host's (not machine state): kept until taken or replaced, dropped by arm_qr_drop (power-up).
static uint8_t qr_pay[0x80];
static uint32_t qr_n;
static int qr_wait;
int arm_qr_give(const uint8_t *p, uint32_t n) {
    if (n > 0x7f || (n && !p)) return 1;
    memcpy(qr_pay, p, n); qr_n = n; qr_wait = 1;
    return 0;
}
int arm_qr_waiting(void) { return qr_wait; }
void arm_qr_drop(void) { qr_wait = 0; }
ARM_COLD __attribute__((noinline)) static uint32_t nat_qr(const Native *f, uint32_t budget) {
    if (cpu.itstate || budget < 1 || cpu.r[14] != f->exit) return 0;
    if (f->kind == NAT_QRDEC) {
        if (qr_wait) {
            uint32_t out = cpu.r[2];
            for (uint32_t j = 0; j < qr_n; j++) wr8(out + j, qr_pay[j]);
            wr8(out + qr_n, 0);
            qr_wait = 0;
            cpu.r[0] = 1;
        } else cpu.r[0] = 0;
    }
    cpu.r[15] = cpu.r[14] & ~1u;
    return 1;
}
// Appends the hook's two entries for the Party (v3 = 0) or v3 (v3 = 1) to the natives set now (any, or none: the hook
// does not need pix_natives). The machine calls it after the ROM's natives while the hook is on.
int arm_natives_qr(int v3) {
    static const Native party[] = {
        {0x10046ab4, NAT_QRPIC, 0, 0, 0, 0, 0, 0x10046b97},     // the reader's picture step, from 0x10046B92
        {0x10070778, NAT_QRDEC, 0, 0, 0, 0, 0, 0x10046bad},     // the reader's decoder, from 0x10046BA8
    };
    static const Native v3t[] = {
        {0x1003df9c, NAT_QRPIC, 0, 0, 0, 0, 0, 0x1003e079},     // from 0x1003E074
        {0x1006797c, NAT_QRDEC, 0, 0, 0, 0, 0, 0x1003e08f},     // from 0x1003E08A
    };
    const Native *t = v3 ? v3t : party;
    for (int i = 0; i < 2 && nnat < NAT_MAX; i++) natives[nnat++] = t[i];
    spec_rebuild();
    return nnat;
}
// The natives that go through NatOut and the write log.
__attribute__((noinline)) static uint32_t native_run_logged(const Native *f, uint32_t budget) {
    int i = (int)(f - natives);
    NatOut o;
    if (cpu.itstate || !native_compute(f, &o, budget) || o.k > budget) { nat_declined[i]++; return 0; }
    for (int j = 0; j < nat_nlog; j++) {
        if (nat_log[j].size == 2) wr16(nat_log[j].a, nat_log[j].v); else wr32(nat_log[j].a, nat_log[j].v);
    }
    for (uint32_t j = 0; j < o.cp_n; j++) {
        if (o.cp_fill) wr8(o.cp_dst + j, o.cp_src);
        else if (o.cp_size == 2) wr16(o.cp_dst + 2 * j, rd16(o.cp_src + 2 * j)); else wr32(o.cp_dst + 4 * j, rd32(o.cp_src + 4 * j) & o.cp_and);
    }
    for (int j = 0; j < 16; j++) cpu.r[j] = o.r[j];
    cpu.n = o.n << 31; cpu.z = !o.z; cpu.c = o.c; cpu.v = o.v;
    if (o.reads) cpu.epoch += o.reads - 1;                      // as many hardware accesses as the code would make
    nat_calls[i]++; nat_cycles[i] += o.k;
    return o.k;
}
// Runs the native at pc if it fits in `budget` cycles: returns the cycles taken, 0 = the program's code runs instead.
// The lean ones (checks, stores and registers in place) are called straight away.
static uint32_t native_run(const Native *f, uint32_t budget, uint64_t now) {
    (void)now;
    uint32_t k, i = (uint32_t)(f - natives);
#ifdef ARM_NATIVE_HOST_TIME
    uint32_t host0 = ARM_NATIVE_HOST_TIME;
#endif
    switch (f->kind) {
    case NAT_TICK: k = nat_tick(0, budget); break;
    case NAT_TASKSWITCH: k = nat_taskswitch(0, budget); break;
    case NAT_CAMLINE: k = nat_camline(0, budget); break;
    case NAT_CRC16: k = nat_crc16(0, budget, f->src); break;
    case NAT_FILL16: case NAT_CLR32: case NAT_CPY32: case NAT_CPY8U: k = nat_block(f, 0, budget); break;
    case NAT_LZ4: k = nat_lz4(0, budget, f->src); break;
    case NAT_LZ4_3: k = nat_lz43(0, budget, f->src); break;
    case NAT_DELAY: k = nat_delay(0, budget); break;
    case NAT_SORT: k = nat_sort(0, budget); break;
    case NAT_TSEARCH: k = nat_tsearch(0, budget); break;
    case NAT_FLAGS4: k = nat_flags4(0, budget); break;
    case NAT_ZSKIP: k = nat_zskip(f, 0, budget); break;
    case NAT_DATE: k = nat_date(0, budget); break;
    case NAT_S2D: k = nat_s2d(0, budget); break;
    case NAT_PET5: k = nat_pet5(0, budget); break;
    case NAT_CHAIN: k = nat_chain(f, 0, budget); break;
    case NAT_CHAIN2: k = nat_chain2(0, budget); break;
    case NAT_CHAIN3: k = nat_chain3(0, budget); break;
    case NAT_EV3: k = nat_ev3(0, budget); break;
    case NAT_SCAN: k = nat_scan(f, 0, budget); break;
    case NAT_NODE7: k = nat_node7(0, budget); break;
    case NAT_PCACHE: k = nat_pcache(0, budget); break;
    case NAT_RAMP: k = nat_ramp(0, budget); break;
    case NAT_D616: k = nat_d616(0, budget); break;
    case NAT_COLOUR: k = nat_colour(0, budget); break;
    case NAT_WAITB: k = nat_waitb(0, budget); break;
    case NAT_WAITB3: k = nat_waitb3(0, budget); break;
    case NAT_SQRT: k = nat_sqrt(0, budget); break;
    case NAT_DESC: k = nat_desc(0, budget); break;
    case NAT_BUILD: k = nat_build(0, budget); break;
    case NAT_PXW: k = nat_pxw(0, budget); break;
    case NAT_RDBACK: k = nat_rdback(0, budget); break;
    case NAT_PREAD: k = nat_pread(0, budget); break;
    case NAT_UNPACK6: k = nat_unpack6(0, budget); break;
    case NAT_TICK3: k = nat_tick3(0, budget); break;
    case NAT_TASKSWITCH3: k = nat_taskswitch3(0, budget); break;
    case NAT_CRC16_3: k = nat_crc16_3(0, budget, f->src); break;
    case NAT_DELAY3: k = nat_delay3(0, budget); break;
    case NAT_TSEARCH3: k = nat_tsearch3(0, budget); break;
    case NAT_DATE3: k = nat_date3(0, budget); break;
    case NAT_S2D3: k = nat_s2d3(0, budget); break;
    case NAT_EV3_3: k = nat_ev33(0, budget); break;
    case NAT_NODE7_3: k = nat_node73(0, budget); break;
    case NAT_RAMP3: k = nat_ramp3(0, budget); break;
    case NAT_UNPACK6_3: k = nat_unpack6_3(0, budget); break;
    case NAT_BSRCH3: k = nat_bsrch3(0, budget); break;
    case NAT_ISQRT3: k = nat_isqrt3(0, budget); break;
    case NAT_NIB3: k = nat_nib3(0, budget); break;
    case NAT_PET5_3: k = nat_pet53(0, budget); break;
    case NAT_FLAGS4_3: k = nat_flags43(0, budget); break;
    case NAT_ZSKIP3: k = nat_zskip3(f, 0, budget); break;
    case NAT_OSCAN3: k = nat_oscan3(f, 0, budget); break;
    case NAT_COLOUR3: k = nat_colour3(0, budget); break;
    case NAT_CAMLINE3: k = nat_camline3(0, budget); break;
    case NAT_RDBACK3: k = nat_rdback3(0, budget); break;
    case NAT_PXW3: k = nat_pxw3(0, budget); break;
    case NAT_BUILD3: k = nat_build3(0, budget); break;
    case NAT_DESC3: k = nat_desc3(0, budget); break;
    case NAT_PCACHE3: k = nat_pcache3(0, budget); break;
    case NAT_QRPIC: case NAT_QRDEC: k = nat_qr(f, budget); break;
    case NAT_MWAIT: k = nat_mwait(f, 0, budget); break;
    case NAT_VBWAIT: k = nat_vbwait(f, 0, budget); break;
    case NAT_MWAIT3: k = nat_mwait3(f, 0, budget); break;
    case NAT_VBWAIT3: k = nat_vbwait3(f, 0, budget); break;
    default: return native_run_logged(f, budget);
    }
#ifdef ARM_NATIVE_HOST_TIME
    nat_host[i] += ARM_NATIVE_HOST_TIME - host0;
#endif
    if (k) { nat_calls[i]++; nat_cycles[i] += k; } else nat_declined[i]++;
    return k;
}
#else
// Verify: note what the native would leave, let the program's code run, compare when it gets to the same place.
static struct { int on; const Native *f; NatOut o; uint64_t at; uint32_t epoch; int nlog; } vp;
static uint64_t nat_checked[NAT_MAX], nat_bad[NAT_MAX], nat_interrupted[NAT_MAX];
static uint32_t nat_bad_pc[NAT_MAX];
static uint8_t vlog_size[NAT_LOG]; static uint32_t vlog_a[NAT_LOG], vlog_v[NAT_LOG];
static uint32_t native_run(const Native *f, uint32_t budget, uint64_t now) {
    (void)budget;
    if (vp.on || cpu.itstate) return 0;
    if (!native_compute(f, &vp.o, 0xffffffffu)) return 0;
    vp.on = 1; vp.f = f; vp.at = now; vp.epoch = cpu.epoch; vp.nlog = nat_nlog;
    for (int j = 0; j < nat_nlog && j < NAT_LOG; j++) { vlog_a[j] = nat_log[j].a; vlog_v[j] = nat_log[j].v; vlog_size[j] = nat_log[j].size; }
    return 0;
}
static void native_verify_at(uint32_t pc, uint64_t now) {
    if (vp.on && vp.f->kind >= NAT_MWAIT && now - vp.at > vp.o.k && cpu.epoch != vp.epoch + vp.o.reads) {
        vp.on = 0; nat_interrupted[vp.f - natives]++;       // (Set L31's waits: cut by an event and gone on; see there)
        return;
    }
    if (!vp.on || pc != vp.o.r[15] || cpu.r[13] != vp.o.r[13] || now == vp.at) return;   // (a loop native ends where it began)
    int i = (int)(vp.f - natives);
    vp.on = 0;
    if (cpu.epoch != vp.epoch + vp.o.reads) { nat_interrupted[i]++; return; }
    int bad = now - vp.at != vp.o.k;
    for (int j = 0; j < 16; j++) if (cpu.r[j] != vp.o.r[j]) bad = 1;
    if (FN() != vp.o.n || FZ() != vp.o.z || cpu.c != vp.o.c || cpu.v != vp.o.v) bad = 1;
    for (int j = 0; j < vp.nlog && j < NAT_LOG; j++)
        if ((vlog_size[j] == 1 ? rd8(vlog_a[j]) : vlog_size[j] == 2 ? rd16(vlog_a[j]) : rd32(vlog_a[j])) != vlog_v[j]) bad = 1;
    for (uint32_t j = 0; j < vp.o.cp_n; j++)
        if (vp.o.cp_fill ? rd8(vp.o.cp_dst + j) != (vp.o.cp_src & 0xff) : vp.o.cp_size == 2 ? rd16(vp.o.cp_dst + 2 * j) != rd16(vp.o.cp_src + 2 * j) : rd32(vp.o.cp_dst + 4 * j) != (rd32(vp.o.cp_src + 4 * j) & vp.o.cp_and)) bad = 1;
    nat_checked[i]++;
    if (bad) { nat_bad[i]++; nat_bad_pc[i] = vp.f->pc; }
}
// The verify build never runs the host's QR hook: its entries are not installed (the program's own code runs).
int arm_qr_give(const uint8_t *p, uint32_t n) { (void)p; return n > 0x7f; }
int arm_qr_waiting(void) { return 0; }
void arm_qr_drop(void) { }
int arm_natives_qr(int v3) { (void)v3; return nnat; }
#endif

// Counts per native: calls, cycles, declined (and with ARM_NATIVE_VERIFY: checked, mismatched, interrupted).
void arm_native_stats(int i, uint64_t *out) {
    if (i < 0 || i >= NAT_MAX) return;
    out[0] = natives[i].pc; out[1] = nat_calls[i]; out[2] = nat_cycles[i]; out[3] = nat_declined[i];
#ifdef ARM_NATIVE_VERIFY
    out[4] = nat_checked[i]; out[5] = nat_bad[i]; out[6] = nat_interrupted[i];
#else
    out[4] = out[5] = out[6] = 0;
#endif
}

// The natives of the Pix Party firmware (the machine sets them for that ROM only; arm_init clears them).
int arm_natives_pix_party(void) {
    static const Native tab[] = {
        {0x1004ed6a, NAT_LOOP16, 1, 0, 2, 3, 6, 0x1004ed78},   // the sprite table into the picture unit (0xC00 bytes a frame)
        {0x1004ed88, NAT_LOOP16, 0, 2, 1, 3, 6, 0x1004ed96},   // the palette into the picture unit (0x2000 bytes)
        {0x10045f98, NAT_WORDCOPY, 0, 0, 0, 0, 0, 0},           // a word copy: the camera picture into the screen's frames
        {0x0000729e, NAT_ULDIVMOD, 0, 0, 0, 0, 0, 0},           // __aeabi_uldivmod
        {0x1006c16e, NAT_SCALER_WAIT, 0, 0, 0, 0, 0, 0},        // the scaler's stop waiting for channel 7 (camera exit)
        {0x1006c168, NAT_SCALER_WAIT, 1, 0, 0, 0, 0, 0},        // the same, where its bne arrives
        {0x1004e9dc, NAT_MASKCOPY, 0, 0, 0, 0, 0, 0x1004e9ee},  // a masked word copy in the camera view (0x1004E84A)
        {0x000001b8, NAT_FILL8, 0, 0, 0, 0, 0, 0x000001c2},     // the start-up fill of the C library's scatter-load
        {0x00005fda, NAT_TASKSWITCH, 0, 0, 0, 0, 0, 0},         // FreeRTOS vTaskSwitchContext
        {0x00005ba2, NAT_TICK, 0, 0, 0, 0, 0, 0},               // FreeRTOS xTaskIncrementTick
        {0x0000a514, NAT_DDIV, 0, 0, 0, 0, 0, 0},               // __aeabi_ddiv
        {0x100469ee, NAT_CAMLINE, 0, 0, 0, 0, 0, 0},            // the camera's line interrupt (IRQ 11), 7 lines of 8
        {0x10045b08, NAT_CRC16, 1, 0, 0, 0, 0, 0},              // CRC-16 (0xA001) a bit at a time: the save, the loader
        {0x10045b16, NAT_CRC16, 0, 0, 0, 0, 0, 0},              // its byte loop's head
        {0x000001fc, NAT_FILL16, 0, 0, 0, 0, 0, 0},             // the scatter-load's zero fill (7.6 MB at each power-up)
        {0x00007af2, NAT_CLR32, 0, 0, 0, 0, 0, 0},              // memset / memclear, 32 bytes a round
        {0x00007a34, NAT_CPY32, 0, 0, 0, 0, 0, 0},              // memcpy, both aligned, 32 bytes a round
        {0x00007958, NAT_CPY8U, 0, 0, 0, 0, 0, 0},              // memcpy, source not aligned, 8 bytes a round
        {0x1005ea32, NAT_LZ4, 0, 0, 0, 0, 0, 0},                // the LZ4 decompressor's loop head: whole sequences
        {0x1005ea30, NAT_LZ4, 1, 0, 0, 0, 0, 0},                // the same, where a long match's copy comes back
        {0x000037f2, NAT_DELAY, 0, 0, 0, 0, 0, 0},              // a delay loop (0x37EA: 2315 rounds a call)
        {0x1004dad4, NAT_SORT, 0, 0, 0, 0, 0, 0},               // a gnome sort of pointers by their first word
        {0x0000202e, NAT_TSEARCH, 0, 0, 0, 0, 0, 0},            // a tree search by a 12-byte key (with memcmp)
        {0x10001a86, NAT_FLAGS4, 0, 0, 0, 0, 0, 0},             // the catch-up step: any of four flag bits set
        {0x10004d7c, NAT_ZSKIP, 7, 5, 4, 0x16, 2, 0x10004dc0},  // the catch-up step: 22 timers, the rounds of those at 0
        {0x10004e0c, NAT_ZSKIP, 6, 4, 5, 0x12, 3, 0x10004e66},  // the same, 18 timers 8 apart
        {0x1004434c, NAT_DATE, 0, 0, 0, 0, 0, 0},               // a date and time into seconds since 2021
        {0x10044382, NAT_S2D, 0, 0, 0, 0, 0, 0},                // seconds since 2021 into a date and time
        {0x100048e4, NAT_PET5, 0, 0, 0, 0, 0, 0},               // the catch-up step: flag 5 by the pet's stage
        {0x10004996, NAT_CHAIN, 0, 0, 0, 0, 0, 0},              // the catch-up step: a chain of seven tests
        {0x10004a5c, NAT_CHAIN, 1, 0, 0, 0, 0, 0},              // the same with the record's +0x18 and timer 1
        {0x10004dc2, NAT_CHAIN2, 0, 0, 0, 0, 0, 0},             // the catch-up step: five tests for timers 0 and 1
        {0x100037c8, NAT_CHAIN3, 0, 0, 0, 0, 0, 0},             // the catch-up step: three tests, then a state halfword
        {0x100046b8, NAT_EV3, 0, 0, 0, 0, 0, 0},                // the catch-up step: three timed events against t .. t + dt
        {0x1004e0e2, NAT_SCAN, 0, 0, 0, 0, 0, 0},               // the object list: find an entry by two halfwords
        {0x1004e3c6, NAT_SCAN, 1, 0, 0, 0, 0, 0},               // the object list: the entries whose word +0x2C is 0
        {0x1004c26c, NAT_NODE7, 0, 0, 0, 0, 0, 0},              // the scene tree: a node's seven 0x1004D616 calls
        {0x000017ea, NAT_PCACHE, 0, 0, 0, 0, 0, 0},             // the 16-entry block cache look-up (memcmp)
        {0x1006af84, NAT_RAMP, 0, 0, 0, 0, 0, 0},               // a ramp into two of the picture unit's line tables
        {0x1004d616, NAT_D616, 0, 0, 0, 0, 0, 0},               // 0x1004D616 on its own: its common way
        {0x10047a82, NAT_COLOUR, 0, 0, 0, 0, 0, 0},             // the camera picture's colour (0x10047A5E): its pixels
        {0x1004637a, NAT_WAITB, 0, 0, 0, 0, 0, 0},              // a wait for the camera's strip byte (0x30000720)
        {0x100506dc, NAT_SQRT, 0, 0, 0, 0, 0, 0},               // the 64-bit integer square root (the photo's octree)
        {0x1004f4be, NAT_DESC, 0, 0, 0, 0, 0, 0},               // the octree's nearest colour for one colour (0x1004F712)
        {0x1004f2f0, NAT_BUILD, 0, 0, 0, 0, 0, 0},              // the octree's build from the photo (0x1004F2BC): pixels
        {0x1004f79c, NAT_PXW, 0, 0, 0, 0, 0, 0},                // the photo's pixels into 8 bits (0x1004F712)
        {0x10047bd6, NAT_RDBACK, 0, 0, 0, 0, 0, 0},             // the shutter's read-back of the panel (0x10047B8C): pixels
        {0x100150b8, NAT_PREAD, 0, 0, 0, 0, 0, 0},              // the cooking scene reading a food photo (0x10014EF2): pixels
        {0x00001c74, NAT_UNPACK6, 0, 0, 0, 0, 0, 0},            // 6-bit pixels unpacked to bytes (0x1C68): rounds of four
        {0x10047d14, NAT_MWAIT, 0, 0, 0, 0, 0, 0},              // the clock switch (0x10047CF8): the jingle's end, the watchdog fed
        {0x10047d28, NAT_VBWAIT, 1, 0, 0, 0, 0, 0},             //   then the display's blanking bit: while it is set
        {0x10047d30, NAT_VBWAIT, 0, 0, 0, 0, 0, 0},             //   and while it is clear
    };
    nnat = 0;
    for (unsigned i = 0; i < sizeof tab / sizeof tab[0] && nnat < NAT_MAX; i++) {
        natives[nnat++] = tab[i];
    }
    spec_rebuild();
    return nnat;
}

// The natives of the earlier Pix (v3, firmware of March 2022; README "A second ROM"): each at the place of v3's code that
// is the same routine as the Party's, instruction for instruction but for the addresses (NR_V3) and, for the watchdog's
// callers and the catch-up natives, the per-ROM values they take; then (stage B) the natives written for v3's own code:
// its colour reading, the game step's object scans and two leaf functions, the 4-bit nibble swap. The Party natives that
// v3 has no such routine for are left out (that README section lists them and why); so is the square root (0x100506DC ->
// 0x10047ADC), the same in v3, until a checked v3 path reaches it.
int arm_natives_pix_v3(void) {
    static const Native tab[] = {
        {0x100460e6, NAT_LOOP16, 1, 0, 2, 3, 6, 0x100460f4},   // the sprite table into the picture unit (Party 0x1004ED6A)
        {0x10046104, NAT_LOOP16, 0, 2, 1, 3, 6, 0x10046112},   // the palette into the picture unit (0x1004ED88)
        {0x1003d4f8, NAT_WORDCOPY, 0, 0, 0, 0, 0, 0},           // a word copy (0x10045F98)
        {0x0000737e, NAT_ULDIVMOD, 0, 0, 0, 0, 0, 0},           // __aeabi_uldivmod (0x729E)
        {0x1006335a, NAT_SCALER_WAIT3, 0, 0, 0, 0, 0, 0},       // the scaler's stop waiting for channel 7 (0x1006C16E)
        {0x10063354, NAT_SCALER_WAIT3, 1, 0, 0, 0, 0, 0},       // the same, where its bne arrives (0x1006C168)
        {0x10045d58, NAT_MASKCOPY, 0, 0, 0, 0, 0, 0x10045d6a},  // the camera view's masked word copy (0x1004E9DC)
        {0x000001b8, NAT_FILL8, 0, 0, 0, 0, 0, 0x000001c2},     // the scatter-load's fill (the same address)
        {0x000060ba, NAT_TASKSWITCH3, 0, 0, 0, 0, 0, 0},        // FreeRTOS vTaskSwitchContext (0x5FDA)
        {0x00005c82, NAT_TICK3, 0, 0, 0, 0, 0, 0},              // FreeRTOS xTaskIncrementTick (0x5BA2)
        {0x0000a618, NAT_DDIV3, 0, 0, 0, 0, 0, 0},              // __aeabi_ddiv (0xA514)
        {0x1003d028, NAT_CRC16_3, 1, 0, 0, 0, 0, 0},            // CRC-16 (0x10045B08)
        {0x1003d036, NAT_CRC16_3, 0, 0, 0, 0, 0, 0},            // its byte loop's head (0x10045B16)
        {0x000001fc, NAT_FILL16, 0, 0, 0, 0, 0, 0},             // the scatter-load's zero fill (the same address)
        {0x00007af2, NAT_CLR32, 0, 0, 0, 0, 0, 0},              // memset / memclear (the same address)
        {0x00007a34, NAT_CPY32, 0, 0, 0, 0, 0, 0},              // memcpy, both aligned (the same address)
        {0x00007958, NAT_CPY8U, 0, 0, 0, 0, 0, 0},              // memcpy, source not aligned (the same address)
        {0x10055e32, NAT_LZ4_3, 0, 0, 0, 0, 0, 0},             // the LZ4 decompressor's loop head (0x1005EA32)
        {0x10055e30, NAT_LZ4_3, 1, 0, 0, 0, 0, 0},             // the same, where a long match's copy comes back (0x1005EA30)
        {0x00003882, NAT_DELAY3, 0, 0, 0, 0, 0, 0},             // a delay loop (0x37F2)
        {0x10044e50, NAT_SORT, 0, 0, 0, 0, 0, 0},               // a gnome sort of pointers (0x1004DAD4)
        {0x0000212c, NAT_TSEARCH3, 0, 0, 0, 0, 0, 0},           // the tree search by a 12-byte key (0x202E)
        {0x1003b9a8, NAT_DATE3, 0, 0, 0, 0, 0, 0},              // a date into seconds since 2021 (0x1004434C)
        {0x1003b9de, NAT_S2D3, 0, 0, 0, 0, 0, 0},               // seconds since 2021 into a date (0x10044382)
        {0x10004148, NAT_EV3_3, 0, 0, 0, 0, 0, 0},              // the catch-up step's three timed events (0x100046B8)
        {0x1004545e, NAT_SCAN, 0, 0, 0, 0, 0, 0},               // the object list: find an entry (0x1004E0E2)
        {0x10045742, NAT_SCAN, 1, 0, 0, 0, 0, 0},               // the object list: words +0x2C at 0 (0x1004E3C6)
        {0x100435e8, NAT_NODE7_3, 0, 0, 0, 0, 0, 0},            // the scene tree: a node's seven calls (0x1004C26C)
        {0x10062384, NAT_RAMP3, 0, 0, 0, 0, 0, 0},              // a ramp into the picture unit's line tables (0x1006AF84)
        {0x10044992, NAT_D616, 0, 0, 0, 0, 0, 0},               // 0x1004D616 on its own
        {0x1003d8d4, NAT_WAITB3, 0, 0, 0, 0, 0, 0},             // a wait for the camera's strip byte (0x1004637A)
        {0x00001856, NAT_PCACHE3, 0, 0, 0, 0, 0, 0},            // the block cache look-up (0x17EA; its table across a page end)
        {0x1003ded4, NAT_CAMLINE3, 0, 0, 0, 0, 0, 0},           // the camera's line interrupt (0x100469EE), the byte 0x3000061C clear
        {0x1003f09e, NAT_RDBACK3, 0, 0, 0, 0, 0, 0},            // the shutter's read-back of the panel (0x10047BD6; no watchdog a row)
        {0x1004683a, NAT_DESC3, 0, 0, 0, 0, 0, 0},              // the octree's nearest colour (0x1004F4BE)
        {0x1004666c, NAT_BUILD3, 0, 0, 0, 0, 0, 0},             // the octree's build from the photo (0x1004F2F0)
        {0x10046b18, NAT_PXW3, 0, 0, 0, 0, 0, 0},               // the photo's pixels into 8 bits (0x1004F79C)
        {0x1003ef32, NAT_COLOUR3, 0, 0, 0, 0, 0, 0},            // v3's own colour reading of the camera picture (0x1003EF0E)
        {0x100419c0, NAT_OSCAN3, 0, 0, 0, 0, 0, 0},             // the game step's object scans: entries with flag bit 0 clear
        {0x100419ea, NAT_OSCAN3, 1, 0, 0, 0, 0, 0},             //   (the same loop twice more in 0x100419B0, a halfword flag)
        {0x10041a14, NAT_OSCAN3, 1, 0, 0, 0, 0, 0},
        {0x100442e0, NAT_OSCAN3, 2, 0, 0, 0, 0, 0},             //   (0x100442BC's loop over [r4 + 0x34])
        {0x00001d4e, NAT_NIB3, 0, 0, 0, 0, 0, 0},               // a 4-bit image copied with each byte's pixels swapped (0x1D44)
        {0x10004798, NAT_ZSKIP3, 7, 5, 4, 0x17, 2, 0x100047dc}, // the catch-up step's timer loops (0x10004D7C, 0x10004E0C)
        {0x1000481e, NAT_ZSKIP3, 6, 4, 5, 0x11, 3, 0x10004878},
        {0x100017fc, NAT_FLAGS4_3, 0, 0, 0, 0, 0, 0},           // the catch-up step: any of four flag bits set (0x10001A86)
        {0x1000435e, NAT_PET5_3, 0, 0, 0, 0, 0, 0},             // the catch-up step: flag 5 by the pet's stage (0x100048E4)
        {0x00001d7a, NAT_UNPACK6_3, 0, 0, 0, 0, 0, 0},          // 6-bit pixels unpacked to bytes (0x1C74; the album's stickers)
        {0x10048146, NAT_ISQRT3, 0, 0, 0, 0, 0, 0},             // the game step's integer square root (Newton's steps)
        {0x100481ae, NAT_BSRCH3, 0, 0, 0, 0, 0, 0},             // the game step's nearest index in the table at 0x10074080
        {0x00000d36, NAT_MWAIT3, 0, 0, 0, 0, 0, 0},             // the clock switch (0xD1A; Party 0x10047CF8): the jingle's end
        {0x00000d4a, NAT_VBWAIT3, 1, 0, 0, 0, 0, 0},            //   the blanking bit while set (0x10047D28)
        {0x00000d52, NAT_VBWAIT3, 0, 0, 0, 0, 0, 0},            //   and while clear (0x10047D30)
    };
    nnat = 0;
    for (unsigned i = 0; i < sizeof tab / sizeof tab[0] && nnat < NAT_MAX; i++) natives[nnat++] = tab[i];
    spec_rebuild();
    return nnat;
}

// At a guarded idle point: 1 = the CPU was here before with the same registers and nothing has happened since.
// A visit compares the registers in place against the last visit's copy (it stops at the first difference) and copies
// them only when it does not skip.
static int idle_guard(int i) {
    COUNT(ARM_COUNT_GUARD_VISIT);
    uint32_t *s = cpu.idle_snap[i];
    uint32_t w15 = FN() << 31 | FZ() << 30 | cpu.c << 29 | cpu.v << 28 | cpu.q << 27 | cpu.itstate << 8 | cpu.ipsr;
    uint32_t w16 = cpu.primask | cpu.faultmask << 1 | cpu.control << 2 | cpu.basepri << 8;
    uint32_t w17 = cpu.ipsr || !(cpu.control & 2) ? cpu.psp_bank : cpu.msp_bank;
    if (cpu.idle_seen[i] == cpu.epoch + 1) {
        int k = 0;
        while (k < 15 && s[k] == cpu.r[k]) k++;
        if (k == 15 && s[15] == w15 && s[16] == w16 && s[17] == w17) { COUNT(ARM_COUNT_GUARD_SKIP); return 1; }
        COUNT(ARM_COUNT_GUARD_REGS);
    } else COUNT(ARM_COUNT_GUARD_EPOCH);
    for (int k = 0; k < 15; k++) s[k] = cpu.r[k];
    s[15] = w15; s[16] = w16; s[17] = w17;
    cpu.idle_seen[i] = cpu.epoch + 1;
    return 0;
}
// The run loop's fast path (see there): in the machine's own build only, not with the trace, breakpoints, measuring or
// native checking, which want every instruction to go the general way. -DARM_NO_FAST turns it off.
#if defined(ARM_PAGED_MEM) && defined(ARM_NO_DEBUG) && !defined(ARM_PROFILE) && !defined(ARM_NATIVE_VERIFY) && !defined(ARM_NO_FAST)
#define ARM_FAST 1
#endif

#ifdef ARM_FAST
// The fast path: the commonest 16-bit forms and BL, outside IT blocks, while their memory is in the page cache. Its
// state stays in locals (pc, the countdown, the fetch page, the idle filter); per instruction it tests only the
// countdown and the idle filter (for the next instruction). Anything else (another form, a miss in the page cache,
// another instruction page, an unaligned access, a branch to an exception return or to ARM code) leaves the
// instruction to the general path below, untouched; nothing here sets attn, so no other test is needed.
// A 32-bit data-processing operation (as dp32) with nothing that needs the general way: 0 = go the general way.
static inline int fast_dp(uint32_t op, uint32_t s, uint32_t rd, uint32_t rn, uint32_t b, uint32_t carry) {
    uint32_t *r = cpu.r, a, res;
    if (rd == 15) {                                 // the tests: TST, TEQ, CMN, CMP
        if (!s || rn == 15) return 0;
        a = r[rn];
        switch (op) {
        case 0: res = a & b; break;
        case 4: res = a ^ b; break;
        case 8: add_c(a, b, 0, 1); return 1;
        case 13: add_c(a, ~b, 1, 1); return 1;
        default: return 0;
        }
        NZ(res); cpu.c = carry;
        return 1;
    }
    if (rn == 15 && op != 2 && op != 3) return 0;
    a = rn == 15 ? 0 : r[rn];
    switch (op) {
    case 0: res = a & b; break;
    case 1: res = a & ~b; break;
    case 2: res = rn == 15 ? b : (a | b); break;
    case 3: res = rn == 15 ? ~b : (a | ~b); break;
    case 4: res = a ^ b; break;
    case 8: r[rd] = add_c(a, b, 0, s); return 1;
    case 10: r[rd] = add_c(a, b, cpu.c, s); return 1;
    case 11: r[rd] = add_c(a, ~b, cpu.c, s); return 1;
    case 13: r[rd] = add_c(a, ~b, 1, s); return 1;
    case 14: r[rd] = add_c(~a, b, 1, s); return 1;
    default: return 0;
    }
    r[rd] = res;
    if (s) { NZ(res); cpu.c = carry; }
    return 1;
}

// The 32-bit forms of the fast path (as exec32), a function of their own so that the 16-bit loop keeps its values in
// registers: the next pc, or 1 = the general way (nothing done).
__attribute__((noinline)) static uint32_t fast32(uint32_t pc, uint32_t op, uint32_t h2) {
    uint32_t *r = cpu.r, rn = op & 15, rd = (h2 >> 8) & 15, rt = h2 >> 12, rm = h2 & 15, c, a, b, x, npc = pc + 4;
    uint8_t *q;
    do {
                    if ((op & 0x1800) == 0x1000) {
                        if (h2 & 0x8000) {                      // branches
                            uint32_t s = (op >> 10) & 1, j1 = (h2 >> 13) & 1, j2 = (h2 >> 11) & 1, off;
                            if (h2 & 0x1000) {                  // B.W, BL
                                off = s << 24 | (!(j1 ^ s)) << 23 | (!(j2 ^ s)) << 22 | (op & 0x3ff) << 12 | (h2 & 0x7ff) << 1;
                                if (h2 & 0x4000) r[14] = (pc + 4) | 1;
                                npc = pc + 4 + (uint32_t)((int32_t)(off << 7) >> 7);
                                break;
                            }
                            if ((h2 & 0x4000) || (op & 0x0380) == 0x0380) goto general;
                            off = s << 20 | j2 << 19 | j1 << 18 | (op & 0x3f) << 12 | (h2 & 0x7ff) << 1;
                            if (cond_ok((op >> 6) & 15)) npc = pc + 4 + (uint32_t)((int32_t)(off << 11) >> 11);
                            break;
                        }
                        x = ((op >> 10) & 1) << 11 | ((h2 >> 12) & 7) << 8 | (h2 & 0xff);
                        if (!(op & 0x0200)) {                   // data processing, modified immediate
                            c = cpu.c;
                            b = expand_imm_c(x, &c);
                            if (!fast_dp((op >> 5) & 15, (op >> 4) & 1, rd, rn, b, c)) goto general;
                            break;
                        }
                        if (rd == 15) goto general;             // data processing, plain immediate
                        {
                            uint32_t lsb = ((h2 >> 12) & 7) << 2 | ((h2 >> 6) & 3), w = h2 & 31;
                            switch ((op >> 4) & 0x1f) {
                            case 0x00: if (rn == 15) goto general; r[rd] = r[rn] + x; break;
                            case 0x04: r[rd] = rn << 12 | x; break;
                            case 0x0a: if (rn == 15) goto general; r[rd] = r[rn] - x; break;
                            case 0x0c: r[rd] = (r[rd] & 0xffff) | (rn << 12 | x) << 16; break;
                            case 0x14: r[rd] = (uint32_t)((int32_t)(r[rn] << (31 - lsb - w)) >> (31 - w)); break;
                            case 0x1c: r[rd] = (r[rn] << (31 - lsb - w)) >> (31 - w); break;
                            case 0x16: {
                                uint32_t k = w - lsb + 1, m = (k >= 32 ? 0xffffffff : (1u << k) - 1) << lsb;
                                r[rd] = (r[rd] & ~m) | ((rn == 15 ? 0 : r[rn] << lsb) & m);
                                break; }
                            default: goto general;
                            }
                        }
                        break;
                    }
                    if ((op & 0x1800) == 0x0800) {
                        if (op & 0x0400) goto general;
                        if (op & 0x0200) {                      // data processing, shifted register
                            if (rm == 15) goto general;
                            c = cpu.c;
                            b = shift_imm(r[rm], (h2 >> 4) & 3, ((h2 >> 12) & 7) << 2 | ((h2 >> 6) & 3), &c);
                            if (!fast_dp((op >> 5) & 15, (op >> 4) & 1, rd, rn, b, c)) goto general;
                            break;
                        }
                        if (op == 0xe92d && !(h2 & 0xa000)) {   // PUSH.W (no PC, no SP), all in one page
                            uint32_t k = 0;
                            for (uint32_t t = h2; t; t &= t - 1) k++;
                            a = r[13] - 4 * k;
                            if (!k || a & 3 || !(q = wptr_fast(a, 4 * k))) goto general;
                            for (int i = 0; i < 15; i++) if (h2 >> i & 1) { ST32(q, r[i]); q += 4; }
                            r[13] = a;
                            break;
                        }
                        if (op == 0xe8bd && !(h2 & 0x2000)) {   // POP.W (not SP), all in one page
                            uint32_t k = 0;
                            for (uint32_t t = h2; t; t &= t - 1) k++;
                            a = r[13];
                            if (!k || a & 3 || !(q = ptr(a, 4 * k))) goto general;
                            if (h2 & 0x8000) {
                                x = LD32(q + 4 * (k - 1));
                                if ((x & 0xF0000000u) == 0xF0000000u || !(x & 1)) goto general;
                                npc = x & ~1u;
                            }
                            for (int i = 0; i < 15; i++) if (h2 >> i & 1) { r[i] = LD32(q); q += 4; }
                            r[13] = a + 4 * k;
                            break;
                        }
                        goto general;
                    }
                    if (op & 0x0400) goto general;
                    if (!(op & 0x0200)) {                       // loads and stores of one register
                        uint32_t size = (op >> 5) & 3, load = op & 0x10, wb = 16, wv = 0;
                        if (size == 3 || rt == 15 || (!load && (op & 0x100))) goto general;
                        if (rn == 15) {
                            if (!load) goto general;
                            a = (op & 0x80) ? ((pc + 4) & ~3u) + (h2 & 0xfff) : ((pc + 4) & ~3u) - (h2 & 0xfff);
                        } else if (op & 0x80) a = r[rn] + (h2 & 0xfff);
                        else if (h2 & 0x800) {
                            uint32_t o = (h2 & 0x200) ? r[rn] + (h2 & 0xff) : r[rn] - (h2 & 0xff);
                            a = (h2 & 0x400) ? o : r[rn];
                            if (h2 & 0x100) { wb = rn; wv = o; }
                        } else if (!(h2 & 0x7c0)) { if (rm == 15) goto general; a = r[rn] + (r[rm] << ((h2 >> 4) & 3)); }
                        else goto general;
                        if (a & ((1u << size) - 1)) goto general;
                        if (!load) {
                            if (!(q = wptr_fast(a, 1u << size))) goto general;
                            if (size == 0) *q = (uint8_t)r[rt]; else if (size == 1) ST16(q, r[rt]); else ST32(q, r[rt]);
                            if (wb < 16) r[wb] = wv;
                            break;
                        }
                        if (!(q = ptr(a, 1u << size))) goto general;
                        if (size == 0) x = (op & 0x100) ? (uint32_t)(int8_t)*q : *q;
                        else if (size == 1) x = (op & 0x100) ? (uint32_t)(int16_t)LD16(q) : LD16(q);
                        else x = LD32(q);
                        if (wb < 16) r[wb] = wv;
                        r[rt] = x;
                        break;
                    }
                    if (!(op & 0x0100)) {                       // extends (SXTH, UXTH, SXTB, UXTB and their add forms)
                        if ((op & 0x80) || (h2 & 0xf0c0) != 0xf080 || rm == 15 || rd == 15) goto general;
                        c = 8 * ((h2 >> 4) & 3);
                        a = c ? (r[rm] >> c) | (r[rm] << (32 - c)) : r[rm];
                        switch ((op >> 4) & 7) {
                        case 0: a = (uint32_t)(int16_t)a; break;
                        case 1: a &= 0xffff; break;
                        case 4: a = (uint32_t)(int8_t)a; break;
                        case 5: a &= 0xff; break;
                        default: goto general;
                        }
                        r[rd] = rn == 15 ? a : a + r[rn];
                        break;
                    }
                    if (!(op & 0x80) && !(op & 0x70) && !(h2 & 0xc0) && rd != 15) {     // MUL, MLA, MLS
                        a = r[rn] * r[rm];
                        if (h2 & 0x10) r[rd] = r[rt] - a;
                        else r[rd] = rt == 15 ? a : a + r[rt];
                        break;
                    }
        goto general;                               // a form not done here
    } while (0);
    return npc;
general:
    return 1;
}

// 1 = the pc fast_run gave back was reached in order (the instruction before it went on to the next one), so the filter of
// special pcs need not be asked about it (arm_run asks only where control arrives otherwise).
static uint32_t fast_seq;

// The fast loop, threaded: each form ends in the dispatch of the next instruction. Its values (the instruction's host
// address p, the page's end, the countdown, the page's guest base and host base) stay in registers; pc is worked out from p
// where a form needs it. Going on in order tests only the countdown and the page end; a taken branch also asks the filter.
// IT blocks go the general way to their end. Returns the next pc, plus 1 when arm_run should go round its loop (budget,
// attention, a special pc) rather than take the instruction there the general way; the countdown comes back in left.
__attribute__((noinline)) static uint32_t fast_run(uint32_t pc, uint32_t n, uint32_t itg, const uint8_t *ipp) {
    static const void *const T[32] = {
        &&f_lsl, &&f_lsr, &&f_asr, &&f_addsub, &&f_movs, &&f_cmp, &&f_adds, &&f_subs,
        &&f_alu, &&f_ldrlit, &&f_gen, &&f_gen, &&f_str, &&f_ldr, &&f_strb, &&f_ldrb,
        &&f_strh, &&f_ldrh, &&f_strsp, &&f_ldrsp, &&f_adr, &&f_addsp, &&f_misc, &&f_misc,
        &&f_gen, &&f_gen, &&f_bcc, &&f_bcc, &&f_b, &&f_32, &&f_32, &&f_32 };
    uint32_t *r = cpu.r, back = 1, seq = 0, n0 = n, gen = 0, nk = 0, op, a, b, x, d;
    const uint8_t *p, *pend;
    uintptr_t delta;                    // guest address = host address + delta, in the page being run
    uint8_t *q;
#define PC_NOW ((uint32_t)((uintptr_t)p + delta))
#define HOST(a) ((const uint8_t *)((uintptr_t)(a) - delta))
#define DISPATCH() do { op = LD16(p); goto *T[op >> 11]; } while (0)
#define SEQ(sz) do { p += (sz); if (!--n || p > pend) goto step_end; DISPATCH(); } while (0)
#define JUMP(t, sz) do { x = (t); goto jump_##sz; } while (0)
    d = pc - itg;
    if (cpu.itstate || d > 4092) { back = 0; goto out; }
    pend = ipp + 4092;
    p = ipp + d;
    delta = (uintptr_t)itg - (uintptr_t)ipp;
    DISPATCH();

f_lsl:                                                  // LSL imm (imm 0: MOVS, carry unchanged)
    a = r[(op >> 3) & 7]; x = (op >> 6) & 31;
    if (x) { cpu.c = (a >> (32 - x)) & 1; a <<= x; }
    r[op & 7] = a; NZ(a); SEQ(2);
f_lsr:                                                  // LSR imm (0 = 32)
    a = r[(op >> 3) & 7]; x = (op >> 6) & 31;
    if (x) { cpu.c = (a >> (x - 1)) & 1; a >>= x; } else { cpu.c = a >> 31; a = 0; }
    r[op & 7] = a; NZ(a); SEQ(2);
f_asr:                                                  // ASR imm (0 = 32)
    a = r[(op >> 3) & 7]; x = (op >> 6) & 31;
    if (x) { cpu.c = (a >> (x - 1)) & 1; a = (uint32_t)((int32_t)a >> x); }
    else { cpu.c = a >> 31; a = (uint32_t)((int32_t)a >> 31); }
    r[op & 7] = a; NZ(a); SEQ(2);
f_addsub:
    a = r[(op >> 3) & 7]; b = (op >> 6) & 7;
    if (!(op & 0x400)) b = r[b];
    r[op & 7] = (op & 0x200) ? add_c(a, ~b, 1, 1) : add_c(a, b, 0, 1);
    SEQ(2);
f_movs: a = op & 0xff; r[(op >> 8) & 7] = a; NZ(a); SEQ(2);
f_cmp: add_c(r[(op >> 8) & 7], ~(op & 0xff), 1, 1); SEQ(2);
f_adds: x = (op >> 8) & 7; r[x] = add_c(r[x], op & 0xff, 0, 1); SEQ(2);
f_subs: x = (op >> 8) & 7; r[x] = add_c(r[x], ~(op & 0xff), 1, 1); SEQ(2);
f_alu:
    if (!(op & 0x400)) {
        x = op & 7; a = r[x]; b = r[(op >> 3) & 7];
        switch ((op >> 6) & 15) {
        case 0: a &= b; break;
        case 1: a ^= b; break;
        case 5: r[x] = add_c(a, b, cpu.c, 1); SEQ(2);
        case 6: r[x] = add_c(a, ~b, cpu.c, 1); SEQ(2);
        case 8: NZ(a & b); SEQ(2);
        case 9: r[x] = add_c(~b, 0, 1, 1); SEQ(2);
        case 10: add_c(a, ~b, 1, 1); SEQ(2);
        case 11: add_c(a, b, 0, 1); SEQ(2);
        case 12: a |= b; break;
        case 13: a *= b; break;
        case 14: a &= ~b; break;
        case 15: a = ~b; break;
        default: goto f_gen;                            // shifts by a register
        }
        r[x] = a; NZ(a); SEQ(2);
    }
    x = (op & 7) | ((op >> 4) & 8); b = (op >> 3) & 15;
    if (b == 15) goto f_gen;
    switch ((op >> 8) & 3) {
    case 0: if (x == 15) goto f_gen; r[x] += r[b]; SEQ(2);
    case 1: if (x == 15) goto f_gen; add_c(r[x], ~r[b], 1, 1); SEQ(2);
    case 2: if (x == 15) goto f_gen; r[x] = r[b]; SEQ(2);
    default:                                            // BX, BLX
        a = r[b];
        if ((a & 0xF0000000u) == 0xF0000000u || !(a & 1)) goto f_gen;
        if (op & 0x80) r[14] = (PC_NOW + 2) | 1;
        JUMP(a & ~1u, 2);
    }
f_ldrlit:
    q = ptr(((PC_NOW + 4) & ~3u) + ((op & 0xff) << 2), 4);
    if (!q) goto f_gen;
    r[(op >> 8) & 7] = LD32(q); SEQ(2);
f_str: a = r[(op >> 3) & 7] + ((op >> 6) & 31) * 4; if (a & 3 || !(q = wptr_fast(a, 4))) goto f_gen; ST32(q, r[op & 7]); SEQ(2);
f_ldr: a = r[(op >> 3) & 7] + ((op >> 6) & 31) * 4; if (a & 3 || !(q = ptr(a, 4))) goto f_gen; r[op & 7] = LD32(q); SEQ(2);
f_strb: a = r[(op >> 3) & 7] + ((op >> 6) & 31); if (!(q = wptr_fast(a, 1))) goto f_gen; *q = (uint8_t)r[op & 7]; SEQ(2);
f_ldrb: a = r[(op >> 3) & 7] + ((op >> 6) & 31); if (!(q = ptr(a, 1))) goto f_gen; r[op & 7] = *q; SEQ(2);
f_strh: a = r[(op >> 3) & 7] + ((op >> 6) & 31) * 2; if (a & 1 || !(q = wptr_fast(a, 2))) goto f_gen; ST16(q, r[op & 7]); SEQ(2);
f_ldrh: a = r[(op >> 3) & 7] + ((op >> 6) & 31) * 2; if (a & 1 || !(q = ptr(a, 2))) goto f_gen; r[op & 7] = LD16(q); SEQ(2);
f_strsp: a = r[13] + (op & 0xff) * 4; if (a & 3 || !(q = wptr_fast(a, 4))) goto f_gen; ST32(q, r[(op >> 8) & 7]); SEQ(2);
f_ldrsp: a = r[13] + (op & 0xff) * 4; if (a & 3 || !(q = ptr(a, 4))) goto f_gen; r[(op >> 8) & 7] = LD32(q); SEQ(2);
f_adr: r[(op >> 8) & 7] = ((PC_NOW + 4) & ~3u) + (op & 0xff) * 4; SEQ(2);
f_addsp: r[(op >> 8) & 7] = r[13] + (op & 0xff) * 4; SEQ(2);
f_misc:
    switch ((op >> 8) & 15) {
    case 0: if (op & 0x80) r[13] -= (op & 0x7f) * 4; else r[13] += (op & 0x7f) * 4; SEQ(2);
    case 1: case 3: case 9: case 11:                    // CBZ, CBNZ
        if ((r[op & 7] == 0) != ((op >> 11) & 1)) JUMP(PC_NOW + 4 + (((op >> 3) & 0x1f) << 1 | ((op >> 9) & 1) << 6), 2);
        SEQ(2);
    case 2:
        a = r[(op >> 3) & 7];
        switch ((op >> 6) & 3) {
        case 0: a = (uint32_t)(int16_t)a; break;
        case 1: a = (uint32_t)(int8_t)a; break;
        case 2: a &= 0xffff; break;
        default: a &= 0xff; break;
        }
        r[op & 7] = a; SEQ(2);
    case 4: case 5: {                                   // PUSH, all in one page of plain RAM
        uint32_t list = (op & 0xff) | ((op & 0x100) << 6), k = 0;
        for (uint32_t t = list; t; t &= t - 1) k++;
        a = r[13] - 4 * k;
        if (a & 3 || !(q = wptr_fast(a, 4 * k))) goto f_gen;
        for (int i = 0; i < 15; i++) if (list >> i & 1) { ST32(q, r[i]); q += 4; }
        r[13] = a;
        SEQ(2); }
    case 12: case 13: {                                 // POP, all in one page
        uint32_t k = 0;
        for (uint32_t t = op & 0x1ff; t; t &= t - 1) k++;
        a = r[13];
        if (a & 3 || !(q = ptr(a, 4 * k))) goto f_gen;
        if (op & 0x100) {
            x = LD32(q + 4 * (k - 1));
            if ((x & 0xF0000000u) == 0xF0000000u || !(x & 1)) goto f_gen;
        }
        for (int i = 0; i < 8; i++) if (op >> i & 1) { r[i] = LD32(q); q += 4; }
        r[13] = a + 4 * k;
        if (op & 0x100) JUMP(x & ~1u, 2);
        SEQ(2); }
    default: goto f_gen;
    }
f_bcc:
    x = (op >> 8) & 15;
    if (x >= 14) goto f_gen;
    if (cond_ok(x)) JUMP(PC_NOW + 4 + (uint32_t)((int32_t)(int8_t)op * 2), 2);
    SEQ(2);
f_b: JUMP(PC_NOW + 4 + (uint32_t)(((int32_t)(op << 21)) >> 20), 2);
f_32:
    pc = PC_NOW;
    x = fast32(pc, op, LD16(p + 2));
    if (x == 1) goto general;
    JUMP(x, 4);

jump_2: d = 2; goto jump;
jump_4: d = 4;
jump:                                                   // x: where the instruction went, d: its length
    if (x == PC_NOW + d) { p += d; if (!--n || p > pend) goto step_end; DISPATCH(); }   // to the next one after all
    pc = x; seq = 0;
    if (!--n) goto out;
special:                                                // arrived otherwise than in order: a native is done from here
    if (FILT(pc)) {
        int h = spec_at(pc);
        if (h >= 0) {
            if (spec[h].kind != SPEC_NATIVE) goto out;  // the idle loop or a guarded point: arm_run
            r[15] = pc;
            uint32_t k = native_run(&natives[spec[h].idx], n, 0);
            if (k) { n -= k; nk += k; pc = r[15]; if (!n) goto out; goto special; }
        }
    }
    p = HOST(pc);
    if ((uintptr_t)(pend - p) > 4092) goto newpage;
    DISPATCH();

step_end:                                               // went on in order: the countdown ran out, or the page ends
    pc = PC_NOW; seq = 1;
    if (!n) goto out;
newpage: {                                              // another instruction page: from the instruction-page cache
        Ic *c = &icache[IC_IX(pc)];
        COUNT(ARM_COUNT_IPAGE);
        if (cpu.itstate || c->tag != (pc & ~0xfffu) || (pc & 0xfff) > 4092) { back = 0; goto out; }
        COUNT(ARM_COUNT_IPAGE_HIT);
        itag = pc & ~0xfffu; ip = c->p; pend = c->p + 4092;
        delta = (uintptr_t)itag - (uintptr_t)c->p;
        p = c->p + (pc & 0xfff);
        DISPATCH(); }

f_gen:
    pc = PC_NOW;
general: {                                              // one instruction the general way, as arm_run does it
        uint32_t op2 = 0, pass = 1, wide = (op >> 11) >= 0x1d, it = cpu.itstate, size = wide ? 4 : 2;
        if (wide) op2 = LD16(p + 2);
        cur = pc; left = --n; gen++;
        if (it) { pass = (uint32_t)cond_ok(it >> 4); cpu.itstate = (it & 7) ? (it & 0xe0) | ((it << 1) & 0x1f) : 0; }
        r[15] = pc + size;
        if (pass) { if (wide) exec32(op, op2); else exec16(op, !it); }
        x = r[15];
        seq = x == pc + size;
        pc = x;
        if (attn | !n) goto out;
        if (!seq && !cpu.itstate) goto special;
        if (!seq && FILT(pc)) goto out;
        seq = 0;
        p = HOST(pc);
        if ((uintptr_t)(pend - p) > 4092) goto newpage;
        if (cpu.itstate) { op = LD16(p); goto general; }     // the rest of an IT block the general way
        DISPATCH(); }

out:
#undef PC_NOW
#undef HOST
#undef DISPATCH
#undef SEQ
#undef JUMP
    left = n; fast_seq = seq;
    counts[ARM_COUNT_GENERAL] += gen; counts[ARM_COUNT_FAST] += n0 - n - gen - nk;
    return pc | back;
}
#endif

int arm_run(uint64_t cycles) {
    uint64_t end = cpu.cycles + cycles;
    cpu.stop = 0;
    cpu.epoch++;
    break_skip = 1;
    // kept in locals while nothing calls for attention: the countdown, the fetch page, the idle filter
    uint32_t n = 0, expect = 1;          // expect: where the last instruction went on to in order (1 = none)
#ifdef ARM_PAGED_MEM
    uint32_t itg = itag;
    uint8_t *ipp = ip;
#endif
    in_run = 1; ev_at = cpu.cycles; left = 0; attn |= ATTN_START;
    for (;;) {
        if (attn | !n) {                        // the events: what the plain loop checked before every instruction
            COUNT(ARM_COUNT_SLOW);
            if (!n) COUNT(ARM_COUNT_SLOW_BUDGET);
            if (attn & ATTN_IRQ) COUNT(ARM_COUNT_ATTN_IRQ);
            if (attn & ATTN_STOP) COUNT(ARM_COUNT_ATTN_STOP);
            if (attn & ATTN_HW) COUNT(ARM_COUNT_ATTN_HW);
            if (attn & ATTN_PAGE) COUNT(ARM_COUNT_ATTN_PAGE);
            if (attn & ATTN_START) COUNT(ARM_COUNT_ATTN_START);
            cpu.cycles = ev_at - n;
            attn = 0;
#ifdef ARM_PAGED_MEM
            itg = itag; ipp = ip;
#endif
            if (cpu.stop || cpu.cycles >= end) break;
            if (cpu.cycles >= cpu.st_zero_at) systick_fire();
            if (cpu.irq_check) check_irqs();
            if (cpu.stop) break;
            if (cpu.sleeping) { cpu.cycles = cpu.st_zero_at < end ? cpu.st_zero_at : end; ev_at = cpu.cycles; n = 0; continue; }
            ev_at = cpu.st_zero_at < end ? cpu.st_zero_at : end;
            if (ev_at - cpu.cycles > 0x40000000u) ev_at = cpu.cycles + 0x40000000u;
            n = (uint32_t)(ev_at - cpu.cycles);
        }
        uint32_t pc = cpu.r[15];
        if (pc != expect && FILT(pc)) {         // arrived otherwise than in order: perhaps a native, or a loop that only waits
            int h = spec_at(pc);
            COUNT(ARM_COUNT_FILTER_HIT);
            if (h < 0) COUNT(ARM_COUNT_FILTER_FALSE);
            else if (spec[h].kind == SPEC_NATIVE) {     // a routine done natively (exactly, see above)
                uint32_t k = native_run(&natives[spec[h].idx], n, ev_at - n);
                if (k) { left = n -= k; continue; }
            } else if (spec[h].kind == SPEC_IDLE ? !idle_busy() : idle_guard(spec[h].idx)) {
                COUNT(ARM_COUNT_IDLE);
                uint64_t now = ev_at - n, to = cpu.st_zero_at < end ? cpu.st_zero_at : end;
                idle_cycles += to - now;
                cpu.cycles = to; ev_at = to; n = 0;
                if (to == end) break;
                continue;
            }
        }
#ifdef ARM_FAST
        {                                       // the fast path (fast_run)
            uint32_t back;
            pc = fast_run(pc, n, itg, ipp);
            n = left; back = pc & 1; pc &= ~1u;
            itg = itag; ipp = ip;               // fast_run may have moved to another instruction page
            cpu.r[15] = pc;
            expect = fast_seq ? pc : 1;
            if (back) continue;
        }
#endif
#ifndef ARM_NO_DEBUG
        if (nbreaks && !break_skip) {
            int hit = 0;
            for (int i = 0; i < nbreaks; i++) if (breaks[i] == pc) hit = 1;
            if (hit) { cur = pc; stop(ARM_STOP_BREAK, pc); break; }
        }
        break_skip = 0;
        trace[trace_i++ & (TRACE_N - 1)] = pc;
#endif
#ifdef ARM_PROFILE
        prof_pc(pc);
#endif
#ifdef ARM_NATIVE_VERIFY
        native_verify_at(pc, ev_at - n);
#endif
        cur = pc;
#ifdef ARM_PAGED_MEM
        uint32_t op, op2, d = pc - itg;
        uint8_t *p;
        if (d <= 4092) p = ipp + d;
        else {                                  // another instruction page: its own cache first
            uint32_t pg = pc & ~0xfffu, o = pc & 0xfff;
            Ic *c = &icache[IC_IX(pc)];
            COUNT(ARM_COUNT_IPAGE);
#ifndef ARM_NO_ICACHE                       // (measuring only: without the instruction-page cache)
            if (c->tag == pg && o <= 4092) { p = c->p + o; COUNT(ARM_COUNT_IPAGE_HIT); }
#else
            if (0) {}
#endif
            else {
                COUNT(ARM_COUNT_IPAGE_MISS);
                p = ptr(pc, 4);
                if (!p) { int k, ar; page_of(pc, &k, &ar); p = ptr(pc, 4); }
                if (p) { c->tag = pg; c->p = p - o; }
            }
            if (p) { itag = itg = pg; ip = ipp = p - o; }
        }
        if (p) { op = LD16(p); op2 = (op >> 11) >= 0x1d ? LD16(p + 2) : 0; }
        else if (!fetch_slow(pc, &op, &op2)) { stop(ARM_STOP_BUS, pc); break; }
        uint32_t it = cpu.itstate, pass = 1;
#else
        uint8_t *p = ptr(pc, 4);
        if (!p) { stop(ARM_STOP_BUS, pc); break; }
        uint32_t op = p[0] | p[1] << 8, it = cpu.itstate, pass = 1;
#endif
        left = --n;                             // the global copy: arm_cycles() during the instruction
        if (it) {
            pass = (uint32_t)cond_ok(it >> 4);
            cpu.itstate = (it & 7) ? (it & 0xe0) | ((it << 1) & 0x1f) : 0;
        }
        expect = pc + ((op >> 11) >= 0x1d ? 4 : 2);
        if ((op >> 11) >= 0x1d) {
            cpu.r[15] = pc + 4;
#ifdef ARM_PAGED_MEM
            if (pass) exec32(op, op2);
#else
            if (pass) exec32(op, p[2] | p[3] << 8);
#endif
        } else {
            cpu.r[15] = pc + 2;
            if (pass) exec16(op, !it);
        }
    }
    cpu.cycles = ev_at - n;
    left = n;
    in_run = 0;
    return cpu.stop;
}

uint32_t arm_reg(int n) {
    if (n < 16) return cpu.r[n];
    switch (n) {
    case 16: return get_xpsr();
    case 17: return get_msp();
    case 18: return get_psp();
    case 19: return cpu.primask;
    case 20: return cpu.basepri;
    case 21: return cpu.control;
    case 22: return (uint32_t)cpu.sleeping;
    }
    return 0;
}

void arm_set_reg(int n, uint32_t v) {
    if (n < 16) { cpu.r[n] = n == 15 ? v & ~1u : v; return; }
    switch (n) {
    case 16: set_flags(v); cpu.itstate = ((v >> 25) & 3) | ((v >> 10) & 0x3f) << 2; break;
    case 17: set_msp(v); break;
    case 18: set_psp(v); break;
    case 19: cpu.primask = v & 1; break;
    case 20: cpu.basepri = v & 0xff; break;
    }
    cpu.irq_check = 1, attn |= ATTN_IRQ;
}

uint64_t arm_cycles(void) { return in_run ? ev_at - left : cpu.cycles; }
uint32_t arm_fault_addr(void) { return cpu.fault_addr; }
uint32_t arm_fault_pc(void) { return cpu.fault_pc; }

#ifdef ARM_PAGED_MEM
// The host's view of memory, a page at a time: a read gives zeros from a page that does not exist, a write of zeros
// does not create one. A write goes into flash and read-only pages as it is (the host is not the program).
int arm_read(uint32_t addr, uint8_t *out, uint32_t n) {
    while (n) {
        uint32_t k = 4096 - (addr & 0xfff);
        if (k > n) k = n;
        int kind, area;
        uint8_t *p = armmem_lookup(addr & ~0xfffu, &kind, &area);
        if (p) memcpy(out, p + (addr & 0xfff), k);
        else if (kind == ARMMEM_ZERO) memset(out, 0, k);
        else return 1;
        addr += k; out += k; n -= k;
    }
    return 0;
}

int arm_write(uint32_t addr, const uint8_t *in, uint32_t n) {
    while (n) {
        uint32_t k = 4096 - (addr & 0xfff);
        if (k > n) k = n;
        int kind, area;
        uint8_t *p = armmem_lookup(addr & ~0xfffu, &kind, &area);
        if (!p && kind == ARMMEM_ZERO) {
            uint32_t i = 0;
            while (i < k && !in[i]) i++;
            if (i < k) { zero_pg = 1; armmem_alloc(addr & ~0xfffu); tlb_drop(addr); p = armmem_lookup(addr & ~0xfffu, &kind, &area); }
            else { addr += k; in += k; n -= k; continue; }
        }
        if (!p) return 1;
        if (kind == ARMMEM_RO) { addr += k; in += k; n -= k; continue; }
        if (kind == ARMMEM_RAM_NOTE) { armmem_noted(addr & ~0xfffu); tlb_drop(addr); }
        memcpy(p + (addr & 0xfff), in, k);
        if (kind == ARMMEM_FLASH) armmem_flash_written(addr);
        addr += k; in += k; n -= k;
    }
    return 0;
}
#else
int arm_read(uint32_t addr, uint8_t *out, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) { uint8_t *p = ptr(addr + i, 1); if (!p) return 1; out[i] = *p; }
    return 0;
}

int arm_write(uint32_t addr, const uint8_t *in, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) { uint8_t *p = ptr(addr + i, 1); if (!p) return 1; *p = in[i]; }
    return 0;
}
#endif

void arm_irq(int n, int level) {
    if (n < 0 || 16 + n >= NEXC) return;
    cpu.pending[16 + n] = level ? 1 : 0;
    cpu.irq_check = 1, attn |= ATTN_IRQ;
}

void arm_line(int n, int level) {
    if (n < 0 || 16 + n >= NEXC) return;
    level = level ? 1 : 0;
    if (cpu.line[16 + n] != level) { cpu.nlines += level ? 1 : -1; cpu.line[16 + n] = (uint8_t)level; }
    cpu.irq_check = 1, attn |= ATTN_IRQ;
}

int arm_break_add(uint32_t addr) {
#ifdef ARM_NO_DEBUG
    (void)addr;
    return -1;
#else
    if (nbreaks == 16) return -1;
    breaks[nbreaks++] = addr & ~1u;
    return 0;
#endif
}
void arm_break_clear(void) { nbreaks = 0; }
#ifdef ARM_PAGED_MEM
void arm_watch(uint32_t lo, uint32_t hi) { watch_lo = lo; watch_hi = hi; arm_tlb_flush(); }
#else
void arm_watch(uint32_t lo, uint32_t hi) { watch_lo = lo; watch_hi = hi; }
#endif

int arm_trace(uint32_t *out, int n) {
#ifdef ARM_NO_DEBUG
    (void)out; (void)n;
    return 0;
#else
    if (n > TRACE_N) n = TRACE_N;
    if ((uint32_t)n > trace_i) n = (int)trace_i;
    for (int i = 0; i < n; i++) out[i] = trace[(trace_i - (uint32_t)n + (uint32_t)i) & (TRACE_N - 1)];
    return n;
#endif
}

// The core's state between two arm_run() calls, as one block (the machine's state save). No pointers in it.
typedef struct { uint8_t cpu[sizeof cpu]; uint32_t idle_pc; uint64_t idle_cycles, flash_writes; } ArmState;
uint32_t arm_state_size(void) { return (uint32_t)sizeof(ArmState); }
void arm_state_get(void *out) {
    ArmState s;
    memset(&s, 0, sizeof s);
    memcpy(s.cpu, &cpu, sizeof cpu);
    s.idle_pc = idle_pc; s.idle_cycles = idle_cycles; s.flash_writes = flash_writes;
    memcpy(out, &s, sizeof s);
}
void arm_state_set(const void *in) {
    ArmState s;
    memcpy(&s, in, sizeof s);
    memcpy(&cpu, s.cpu, sizeof cpu);
    idle_pc = s.idle_pc; idle_cycles = s.idle_cycles; flash_writes = s.flash_writes; spec_rebuild();
#ifdef ARM_NATIVE_VERIFY
    vp.on = 0;                                  // a prediction made before a state load is not compared after it
#endif
#ifdef ARM_PAGED_MEM
    arm_tlb_flush();
#endif
}

uint32_t arm_systick_rvr(void) { return cpu.st_rvr; }
void arm_idle_at(uint32_t addr) { idle_pc = addr & ~1u; spec_rebuild(); }
void arm_idle_unless(uint32_t addr) { idle_unless = addr & ~3u; }
// 1 = deleted tasks wait for the idle task: the idle loop runs as code instead of being skipped (a plain read, no effects)
static int idle_busy(void) {
    if (!idle_unless) return 0;
    const uint8_t *q = ptr(idle_unless, 4);
    return q && (q[0] | q[1] | q[2] | q[3]);
}

int arm_idle_add(uint32_t addr) {
    if (nidle == IDLE_N) return -1;
    idle_tab[nidle++] = addr & ~1u;
    spec_rebuild();
    return 0;
}
uint64_t arm_count(int which) { return which >= 0 && which < ARM_COUNT_N ? counts[which] : 0; }

void arm_idle_clear(void) { nidle = 0; nnat = 0; spec_rebuild(); }
uint64_t arm_flash_writes(void) { return flash_writes; }
uint64_t arm_idle_cycles(void) { return idle_cycles; }
uint32_t arm_scs(uint32_t addr) { return scs_read(addr & ~3u); }
