/* Tamagotchi Meets (GeneralPlus GPEL3101A, ARM7TDMI-class core) emulation core.
 * Platform independent: used by the PC test harness (meets_pc.c) and by the ESP32 firmware (tama216.ino).
 * The firmware image is an 8 MB SPI flash dump: it runs in place at 0x20000000 (XIP), internal SRAM is 256 KB at 0xF8000000.
 * Peripherals are modelled only as far as the firmware needs (see docs/research-notes.md): timers (OS tick = ch0, sound tick = ch2, buzzer PWM = ch4),
 * interrupt controller, GPIO keys, SPI NOR (saves), and the LCD "flush" strobe. The 128x128 picture is read straight from the firmware's frame buffer. */
#ifndef MEETS_CORE_H
#define MEETS_CORE_H
#include <stdint.h>
#include <stddef.h>

#define MEETS_ROM_BASE   0x20000000u
#define MEETS_ROM_SIZE   0x800000u
#define MEETS_GRAN_SHIFT 16
#define MEETS_GRAN_SIZE  (1u << MEETS_GRAN_SHIFT)
#define MEETS_NGRAN      128
#define MEETS_SRAM_BASE  0xF8000000u
#define MEETS_SRAM_SIZE  0x40000u
#define MEETS_PAGES      64

#ifdef __cplusplus
extern "C" {
#endif
typedef struct MeetsCore MeetsCore;

/* Where the loaded firmware build keeps the things the emulator hooks into and reads: found in its code when it is loaded (meets_fw.c), 0 = not found
 * (that shortcut stays off and the firmware runs its own code). */
#define MEETS_HOOK_BITS 12
#define MEETS_HOOK_IX(pc) (((pc) >> 1) & ((1u << MEETS_HOOK_BITS) - 1u))

typedef struct MeetsFw {
    uint32_t fill_g, fill_pal;                       /* SRAM: the two entry points of the firmware's rectangle compositor (replaced by the native renderer) */
    uint32_t gate_main, gate_wait, gate_tick;        /* flash: the idle gates (main-loop pass, key-combo wait, get_tick) */
    uint32_t fbptr, objt;                            /* SRAM: the pointer to the 128x128 frame buffer; the object table */
    uint32_t pal_r, pal_g, pal_b, pal_lo;            /* SRAM: the colour tables (+8) and the range bytes (pal_lo, pal_lo + 1) the palette fill reads */
    int layout;                                      /* object record layout: 0 = 2018-early 2019 builds, 1 = the later ones */
    uint32_t flash_write;                            /* SRAM: the flash driver's write(address, buffer, length) (done natively) */
    uint32_t time_edit;                              /* SRAM: the time-setting screen's month word; day, hour (0-23) and minute follow at +4, +8, +12 (found on the stack the first time the screen is open) */
    uint32_t time_sig[3];                            /* flash: the return addresses the frames above it hold at time_edit + 44, + 52 and + 144: they say the screen is open */
    uint32_t nat_scan, nat_same_id, nat_bit;         /* flash: three hot functions done natively (meets_core.c native_*), 0 where not found */
    uint32_t nat_id;                                 /* SRAM: the 4-byte ID and bit table the last two read */
    uint8_t nat_jp;                                  /* the last two are compiled the Japanese way (one instruction longer each) */
    uint32_t countdown;                              /* flash: the first instruction (mov r8,r8) inside the 16.7-million countdown the English builds
                                                      * run on choosing DOWNLOAD in the connection list: about a minute on the board, so it is
                                                      * finished at once (meets_core.c); 0 = not in this build */
    uint8_t countdown_reg;                           /* the register it counts in */
    uint32_t lp_save_ff, lp_save_copy, lp_save_hw, lp_save_hw_ret, lp_cmp[2], lp_blank;   /* SRAM: the save code's loops (chunk writer's fill and copy, the halfword loop
                                                      * and where the flash write returns to under it); flash: the compare loop (twice) and the erased-check's loop */
    uint32_t lp_lcd, lp_lcd_fn, lp_fill, lp_delay, lp_wait;   /* flash: four plain loops done at the toy's pace (meets_fw.c find_loops): the LCD clear's head and the
                                                      * function it calls, the halfword fill's store, the delay function's entry, the 65535-pass wait's head */
    uint32_t lp_settle[4];                           /* flash: the clock change's settling waits (ldr r3,=5000; subs r3,#1; bne): their subs (meets_fw.c find_loops) */
    uint32_t idle_secs;                              /* SRAM: the byte that counts the seconds since the last key; above idle_limit the toy goes to sleep
                                                      * (its timer interrupt sets the sleep state). 0 = not found (meets_fw.c find_idle_timer) */
    uint8_t idle_limit;                              /* 30 in every build seen: asleep about 31 s after the last key */
    uint8_t nat_scanned;                             /* the timer waits and the slow timer have been searched for (meets_core.c native_find) */
    uint8_t flash_scanned, sram_scanned;             /* the two searches have run (the flash one at load, the SRAM one once the firmware has copied its routines there) */
    uint32_t fill_b, fill_b_dst;                     /* SRAM: the compositor's third entry point (a rectangle captured as bytes, meets_hle_fill_b) and where
                                                      * its pixels go (its buffer plus the offset the routine adds); 0 = not found */
} MeetsFw;
void meets_fw_scan_flash(MeetsCore *c);
void meets_fw_scan_sram(MeetsCore *c);
struct MeetsCore {
    /* ---- CPU ---- */
    uint32_t r[16];               /* current mode's view */
    uint32_t cpsr;                /* full CPSR */
    uint32_t spsr[6];             /* indexed by bank (see bank_of) */
    uint32_t r13b[6], r14b[6];    /* banked sp/lr per bank: 0 usr/sys, 1 fiq, 2 irq, 3 svc, 4 abt, 5 und */
    uint32_t r8_12_fiq[5], r8_12_usr[5];
    uint64_t instr;               /* instructions executed (a Thumb BL pair counts as two) */
    int      stop;                /* set by hooks to end meets_run early */
    int      inval;               /* a flash granule was replaced: drop the cached instruction window */
    uint8_t  hookmask[1 << MEETS_HOOK_BITS];   /* program counters that need a closer look (native renderer entries, idle gates), by MEETS_HOOK_IX: 12 bits of
                                   * the address (it was the low byte: with 20 sites one instruction in ten left the fast loop for nothing) */
    /* ---- memory ---- */
    uint8_t *rom[MEETS_NGRAN];    /* 64 KB granules of the flash image (NULL = erased) ; shared 0xFF page for untouched erased granules */
    uint8_t *rom_ff;              /* the shared erased page (may be NULL: then NULL entries read as 0xFF) */
    uint16_t rom_dirty[MEETS_NGRAN]; /* bit per 4 KB page written since the last save */
    uint8_t *sram;                /* 256 KB */
    uint8_t  low[0x1000];         /* 0x00000000: vector table copy */
    uint8_t *mm[MEETS_PAGES];     /* sparse register pages (4 KB each) for the 0xC0.. / 0xD0.. / 0xFF.. peripheral windows */
    uint32_t mm_key[MEETS_PAGES];
    int      mm_n;
    /* ---- devices ---- */
    uint32_t tmr[0x40];           /* timer block registers (C0020000 + 4*i) */
    uint32_t tmr_ctr;
    uint8_t  pending[16]; int pend_n;   /* interrupt sources waiting for the ISR's D0100028 reads */
    uint8_t  keys;                /* value read at C0000020 (bit5 A, bit6 B, bit7 C: high = pressed) */
    int      tick_n;              /* ticks offered (not reset when the toy wakes: the host's timings count in it) */
    uint32_t ext_ms;              /* the clock chip's own milliseconds within its second (not the SoC clock's: that one restarts when it is set) */
    uint32_t key_reads;           /* reads of the key register (the host's key buffer: has the firmware looked at the keys yet?) */
    int      irq_n;               /* ticks that really entered the IRQ (every third also raises the display source) */
    int      disp_div;            /* the display (frame sync) source is raised every disp_div-th tick (0 = 3) */
    int      ch2_div, ch2_cnt;    /* ch2 (sound tick) expires every ch2_div ticks */
    uint8_t  spi_cs, spi_cmd_set, spi_wel; uint32_t spi_n, spi_addr; int spi_cmd, spi_pending; uint32_t spi_pend_addr, spi_pend_size; uint8_t spi_ext;
    /* buzzer */
    int      tone_on; uint32_t tone_per, tone_start_tick;
    /* ---- hooks into the host ---- */
    void   (*on_flush)(MeetsCore *c, void *user);                       /* the firmware started an LCD transfer: the picture is complete */
    void   (*on_tone)(MeetsCore *c, void *user, int on, double hz, uint32_t ticks);   /* buzzer note finished (on=0: ticks = length) or started (on=1) */
    void    *user;
    /* ---- options ---- */
    int      hle;                 /* native renderer on */
    int      idle_passes;         /* 0 = off: end a run after this many passes through the main-loop gate */
    int      idle_count;
    uint32_t ipt;                 /* real-CPU speed model: instructions the toy's CPU executes per ms (0 = off) */
    uint8_t  clock_model;         /* 1: ipt is the toy's pace at its normal 24 MHz, and the core follows the CPU clock the firmware sets (its PLL
                                   * and divider, D000005C / D00000AC): the hatching and an evolution run at 96 MHz (meets_core.c ipt_now).
                                   * 0 (as before 2026-11-25): ipt whatever the clock */
    uint32_t cpu_mhz;             /* the CPU clock the firmware has set (0 = not set since the last reset: 24 MHz) */
    int      in_busy; uint32_t lost_ticks[2];   /* ticks lost to masked interrupts (normal / busy) */
    int      at_gate;             /* the last run ended at an idle gate */
    int      spin_off;            /* 1 = don't end a tick at a wait loop (see meets_run; for comparing runs) */
    uint32_t wr_n;                /* memory writes so far (the wait-loop check: a loop that writes is doing work) */
    uint32_t spin_pc, spin_wr, spin_cpsr, spin_r[15]; int spin_ok;   /* the wait-loop check: where a loop jumped back to and the state it had there */
    uint64_t spins;               /* ticks ended early at a wait loop (statistics) */
    int      hook_paid;           /* a redraw call was done natively and is waiting (CPU parked at its entry) for its time to be paid */
    uint64_t debt;                /* instructions' worth of real CPU time still owed for work the native renderer did instantly */
    uint64_t hle_iter;            /* object-table entries the firmware's compositor would have tested (cost model) */
    uint64_t hle_px[2];           /* pixels the native renderer drew (G fill, palette fill) */
    uint64_t gate_n[3];           /* passes seen at the three idle gates (statistics) */
    uint32_t fix_done;
    MeetsFw  fw_found;            /* what meets_fw.c found in the loaded build (kept across meets_reset; clear it when another build is loaded) */
    const MeetsFw *fw;            /* = &fw_found once meets_reset() has run */
    int      fw_supported;        /* every shortcut was found: native renderer, idle gates, flash writes (set once the SRAM search has run) */
    uint32_t adc_value;           /* what the analog converter (C00C0000) reads: the battery voltage, 16 bits (0 = 0xFFFF; the firmware checks it is above 0x592F) */
    int      adc_due;             /* a conversion was started: it completes, with its interrupt, at the next tick */
    uint32_t pcs[16];             /* PC samples (every 256 instructions) for profiling */
    uint32_t oom_n;               /* flash writes lost because a granule could not get memory */
    uint8_t *mm_last; uint32_t mm_last_key;   /* the register page found last (mm_page) */
    uint32_t rtc_sec, rtc_ms;     /* the SoC's clock (C0040000): seconds of the day, and the ms towards the next second */
    uint32_t rtc_pend;            /* its event bits (C0040054): bit 1 = a second, bit 2 = a minute */
    int      rtc_irq;             /* an event is waiting to be delivered as interrupt source 1 */
    uint8_t  ext[256];            /* the battery-backed clock chip on the I2C bus (C0090000): its registers */
    uint32_t ext_time, ext_alarm; /* its seconds count (registers 0x10-0x15 set it, 0x30-0x35 read it) and alarm (0x21-0x25) */
    int      ext_alarm_set;       /* an alarm was written and has not fired yet */
    uint32_t ext_sets;            /* times the firmware has set the chip's count (meets_clockkeep.h tells the firmware's own sets from the player's) */
    int      ext_irq;             /* its alarm fired while the CPU was running: interrupt source 3 is waiting */
    int      powered_off;         /* the firmware cut its own power (D0000078 bit 0 = 0) to sleep; a key or the alarm restarts it */
    uint32_t wakes;               /* statistics: restarts out of sleep */
    uint32_t hle_cost;            /* instructions a natively done routine stands for (counted against the tick) */
    uint32_t flash_writes;        /* statistics: flash driver writes done natively */
    uint32_t countdowns;          /* statistics: DOWNLOAD countdowns finished at once (fw.countdown) */
    uint32_t loop_passes[10];     /* statistics: passes of the plain loops done at once (LCD clear, fill, delay, wait, save fill, save copy,
                                   * save halfwords, compare, erased check, clock settling) */
    uint8_t  loops_off;           /* 1: the plain loops are interpreted (tests); 2: only what 2026-11-25 added (the clock settling waits, the
                                   * save's halfword pass across a tick's end) */
    uintptr_t win_base; uint32_t win_lo, win_len;   /* meets_run's fetch window for its small loop: host address = win_base + pc, valid while pc - win_lo < win_len */
    uint8_t  time_st, time_step, time_keys;   /* the time-setting screen's prefill (meets_time_prefill): state, step, keys it presses (pin bits, OR them into keys) */
    uint32_t time_next, time_w[4];            /* the tick of its next step; the month, day, hour and minute it wrote */
    /* ---- native versions of hot firmware functions (only when the ROM's code is the one they were written from) ---- */
    int      native;              /* 0 off, 1 on, 2 verify: the real code runs and is compared with what the native version says */
    int      native_found;        /* the ROM has them */
    uint32_t native_calls[3];
    int      flash_found;         /* the ROM has the save routines */
    int      flash_mode;          /* 0 off, 1 on, 2 verify: the real code runs and the flash is compared with what the native version would have written */
    uint32_t flash_calls[2], flash_bytes, flash_ok, flash_bad;
    uint32_t fv_ret, fv_sp, fv_off, fv_n, fv_hash, fv_src, fv_dst, fv_count;
    int      fv_kind;
    int      wait_found;          /* the ROM has the three timer waits */
    uint32_t wait_pc[3], wait_flags;   /* where their loops are, and the byte whose bits 01, 04 and 20 they wait for */
    uint32_t wait_stops;          /* ticks ended early because the firmware was waiting for a timer */
    int      slow_timer_found;    /* the ROM has the third timer's interrupt code (the 0.1 s countdown that paces the room's animation) */
    uint32_t slow_timer_count, slow_timer_sub;   /* SRAM: its count (16 bits, ticks left, 0 = stopped) and the 0..99 tick counter that steps it */
    uint32_t verify_ok, verify_bad, verify_ret, verify_sp, verify_r0, verify_out[2], verify_val[2], verify_last[4];
    int      verify_kind, verify_writes;
    uint64_t verify_t0;           /* instructions run when the verified call started (what the real code cost) */
    uint32_t nat_cost[3];         /* debug: the last verified call's real cost, and its native estimate */
    uint32_t nat_feat[3];         /* debug: the scan's palette steps and bytes looked at */
    uint64_t charged;             /* instructions counted for work done natively (included in instr) */
    uint32_t carry;               /* counted native work that ran past the end of a tick: the next ticks give it their time, as the real code would have taken it */
    uint32_t run_cap;             /* the instructions the host gives a tick (the last meets_run of a tick's size): what native work is measured against */
    /* ---- the Bluetooth module's port (C0080000, SPI): the firmware sends a byte (+8), waits for bits 0-2 of +C and reads the byte that came back (+10) ---- */
    uint8_t (*on_module)(MeetsCore *c, void *user, uint8_t out);   /* the module's answer to a byte; NULL = no module: every byte comes back 0, at once */
    int      mod_rx;              /* a received byte is waiting */
    void   (*on_module_reset)(MeetsCore *c, void *user);   /* the firmware let the module's reset line go (GPIO 0x2C, C0000044 bit 12, 0 -> 1): it starts afresh */
    /* ---- flash granules held page by page (see meets_rom_page below) ---- */
    uint8_t **rom_sub[MEETS_NGRAN];  /* such a granule's sixteen 4 KB pages (NULL = an erased page); rom[g] is NULL for it */
    uint32_t rom_paged_from;      /* granules from this one up get their memory a page at a time when they are first written (0 = never: a whole granule, as before) */
    uint32_t rom_pages_held;      /* pages held that way now */
    /* ---- granules that are not in memory of their own but read in place from somewhere that cannot be written (the board keeps a
     * big game's pictures in its own flash chip, mapped: app/romcard.cpp). A granule whose pointer lies in [rom_ro_lo, rom_ro_hi) is
     * read like any other; the first write to it copies it into memory first (meets_rom_wptr). ---- */
    const uint8_t *rom_ro_lo, *rom_ro_hi;
    uint32_t rom_ro_copied;       /* statistics: such granules copied into memory because the firmware wrote to them */
};

/* The toy's flash chip is 8 MB and all there; here it is held in memory, and only where it is not blank. Its top 2.3 MB are the game's
 * save area: records of a few 4 KB pages each at places 64 KB or more apart. Held in 64 KB granules, each record took a whole granule
 * for its few pages (the On Wonder Garden, 27 November 2026: 14 granules, 896 KB, for a few dozen pages, and the board's settings menu
 * no longer had room for its kept panel). So a granule may be held page by page instead: rom[g] is NULL (which every reader already
 * takes as "erased") and rom_sub[g] has its pages. The program and its pictures stay in whole granules: nothing changes for the
 * instruction fetch or the code searches, which only look at whole granules (rom_paged_from is never below their reach, 3 MB).
 * meets_rom_page: the page of a page-held granule that holds flash offset `off`, or NULL (erased, or not such a granule). */
uint32_t meets_rom_rd_pages(const MeetsCore *c, uint32_t off, int size);   /* `size` bytes (little-endian) where rom[g] is NULL: 0xFF for what is erased */
static inline const uint8_t *meets_rom_page(const MeetsCore *c, uint32_t off)
{
    uint8_t **const s = c->rom_sub[(off >> MEETS_GRAN_SHIFT) & (MEETS_NGRAN - 1)];
    return s ? s[(off >> 12) & 15] : (const uint8_t *)0;
}

/* setup: the caller provides the SRAM (256 KB, zeroed) and loads rom[] granules; then meets_reset() */
void meets_reset(MeetsCore *c);
uint64_t meets_run(MeetsCore *c, uint32_t count);          /* run up to count instructions; returns instructions executed */
void meets_tick(MeetsCore *c);
uint32_t meets_budget(MeetsCore *c);                       /* instructions the CPU may run this tick after the owed redraw time is paid (0 = busy all tick) */
void meets_tick_busy(MeetsCore *c);                        /* a tick while the CPU is busy with owed work: only the interrupt handler runs */                             /* 1 ms OS tick: timers expire, IRQ entered (if enabled) */
uint32_t meets_rd32(MeetsCore *c, uint32_t a);             /* debugger style reads (no device side effects for ROM/SRAM) */
void meets_bench_step(MeetsCore *c, uint32_t pc, uint32_t op, int thumb, uint32_t n);
int meets_time_screen_open(MeetsCore *c);   /* the time-setting screen (a new game's, the one meets_time_prefill fills in) is open now */   /* speed test: one instruction stepped n times, no run loop */
uint8_t  meets_rd8(MeetsCore *c, uint32_t a);
void     meets_wr32(MeetsCore *c, uint32_t a, uint32_t v);
/* The time-setting screen of a fresh save shows 1/1 12:00 AM. Call this every few ms with the real month, day, hour and minute: once the screen is
 * open with those defaults it writes the real time into the screen's fields and presses B three times (set c->time_keys into the key pins) so the
 * cursor walks to the minute and every field is drawn; it keeps hour and minute current until the player changes something. */
void meets_time_prefill(MeetsCore *c, int month, int day, int hour, int minute);
/* The firmware's third timer: a countdown in ticks that its interrupt code steps down by 100 every 100 ticks and that sets bit 20 of the
 * timer flags when it runs out (the room's animation is paced by it, 500 a frame). meets_slow_timer: the ticks left (0 = stopped, or the
 * build's code was not found). meets_slow_timer_expire: a running countdown runs out at the next tick. */
uint32_t meets_slow_timer(MeetsCore *c);
void     meets_slow_timer_expire(MeetsCore *c);
uint8_t *meets_rom_wptr(MeetsCore *c, uint32_t off, int *oom);     /* writable byte of the flash image (copy on write), marks the page dirty */
uint32_t meets_picture_addr(MeetsCore *c);                 /* in on_flush: where the LCD transfer reads the 128x128 picture from (the DMA source register), 0 = not a picture */
/* native renderer entry points (meets_hle.c) */
void meets_hle_fill_g(MeetsCore *c, uint32_t y0, uint32_t y1, uint32_t x0, uint32_t x1);
void meets_hle_fill_pal(MeetsCore *c, uint32_t y0, uint32_t y1, uint32_t x0, uint32_t x1);
void meets_hle_fill_b(MeetsCore *c, uint32_t y0, uint32_t y1, uint32_t x0, uint32_t x1, uint32_t base);
#ifdef __cplusplus
}
#endif
#endif
