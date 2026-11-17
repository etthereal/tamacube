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

/* Where one firmware build keeps the things the emulator hooks into and reads (see tools/findhooks.py, which finds them again in a new build). */
typedef struct MeetsFw {
    uint32_t id;                                     /* FNV-1a of the first 1 MB of the flash image: which build this is */
    const char *name;
    uint32_t fill_g, fill_pal;                       /* SRAM: the two entry points of the firmware's rectangle compositor (replaced by the native renderer) */
    uint32_t companion, companion_var;               /* flash: where it waits for the companion chip's answer; the variable that answer arrives in */
    uint32_t gate_main, gate_wait, gate_tick;        /* flash: the idle gates (main-loop pass, key-combo wait, get_tick) */
    uint32_t fbptr, objt;                            /* SRAM: the pointer to the 128x128 frame buffer; the object table */
    uint32_t pal_r, pal_g, pal_b, pal_lo;            /* SRAM: the colour tables (+8) and the range bytes (pal_lo, pal_lo + 1) the palette fill reads */
    int layout;                                      /* object record layout: 0 = 2018-early 2019 builds, 1 = the later ones */
} MeetsFw;
const MeetsFw *meets_fw_find(MeetsCore *c);          /* the table row for the firmware loaded in c->rom, or NULL */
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
    uint8_t  hookmask[256];       /* low byte of the program counters that need a closer look (native renderer entries, idle gates) */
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
    int      tick_n;              /* ticks offered */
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
    int      in_busy; uint32_t lost_ticks[2];   /* ticks lost to masked interrupts (normal / busy) */
    int      at_gate;             /* the last run ended at an idle gate */
    int      hook_paid;           /* a redraw call was done natively and is waiting (CPU parked at its entry) for its time to be paid */
    uint64_t debt;                /* instructions' worth of real CPU time still owed for work the native renderer did instantly */
    uint64_t hle_iter;            /* object-table entries the firmware's compositor would have tested (cost model) */
    uint64_t hle_px[2];           /* pixels the native renderer drew (G fill, palette fill) */
    uint64_t gate_n[3];           /* passes seen at the three idle gates (statistics) */
    uint32_t fix_done;
    const MeetsFw *fw;            /* NULL: a build the emulator knows nothing about */
    int      fw_supported;        /* set by meets_reset(): the firmware is the version the native renderer, idle gates and hooks were made for (else they are all off) */
    uint32_t pcs[16];             /* PC samples (every 256 instructions) for profiling */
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
    uint32_t wait_stops;          /* ticks ended early because the firmware was waiting for a timer */
    uint32_t verify_ok, verify_bad, verify_ret, verify_sp, verify_r0, verify_out[2], verify_val[2], verify_last[4];
    int      verify_kind, verify_writes;
};

/* setup: the caller provides the SRAM (256 KB, zeroed) and loads rom[] granules; then meets_reset() */
void meets_reset(MeetsCore *c);
uint64_t meets_run(MeetsCore *c, uint32_t count);          /* run up to count instructions; returns instructions executed */
void meets_tick(MeetsCore *c);
uint32_t meets_budget(MeetsCore *c);                       /* instructions the CPU may run this tick after the owed redraw time is paid (0 = busy all tick) */
void meets_tick_busy(MeetsCore *c);                        /* a tick while the CPU is busy with owed work: only the interrupt handler runs */                             /* 1 ms OS tick: timers expire, IRQ entered (if enabled) */
uint32_t meets_rd32(MeetsCore *c, uint32_t a);             /* debugger style reads (no device side effects for ROM/SRAM) */
uint8_t  meets_rd8(MeetsCore *c, uint32_t a);
void     meets_wr32(MeetsCore *c, uint32_t a, uint32_t v);
uint8_t *meets_rom_wptr(MeetsCore *c, uint32_t off, int *oom);     /* writable byte of the flash image (copy on write), marks the page dirty */
/* native renderer entry points (meets_hle.c) */
void meets_hle_fill_g(MeetsCore *c, uint32_t y0, uint32_t y1, uint32_t x0, uint32_t x1);
void meets_hle_fill_pal(MeetsCore *c, uint32_t y0, uint32_t y1, uint32_t x0, uint32_t x1);
#ifdef __cplusplus
}
#endif
#endif
