#include "../flavor.h"
#if TAMA_HAS_MEETS   /* the whole file: see flavor.h */
/* See meets_core.h */
#include "meets_core.h"
#include <string.h>
#include <stdlib.h>

#if defined(ARDUINO) || defined(ESP_PLATFORM)
#include "esp_attr.h"
#include "esp_heap_caps.h"
#define MEETS_IRAM IRAM_ATTR   /* in flash instead (2026-11-22 test): the same speed in a tight loop, half the speed in play */
#define MEETS_CALLOC(n) heap_caps_calloc(1, (n), MALLOC_CAP_SPIRAM)
#pragma GCC optimize ("O2", "jump-tables", "tree-switch-conversion")   /* Arduino builds with -fno-jump-tables: every switch in the decoder became a compare chain */
#endif
#ifndef MEETS_IRAM
#define MEETS_IRAM
#endif
#define MEETS_COLD   /* the instruction functions the On hardly ever runs (under 0.05% of what it runs, 2026-11-22): in flash, to leave internal RAM to the Bluetooth radio */
#ifndef MEETS_CALLOC
#define MEETS_CALLOC(n) calloc(1, (n))
#endif
#define MEETS_FREE(p) free(p)

#define F_N 0x80000000u
#define F_Z 0x40000000u
#define F_C 0x20000000u
#define F_V 0x10000000u
#define F_I 0x80u
#define F_T 0x20u
#define SPIN_WINDOW 256u                                                      /* jumps back by at most this many bytes are checked for a wait loop */

/* ---------------------------------------------------------------------------------------------------- banks */
static inline int bank_of(uint32_t mode)
{
    switch (mode & 0x1F) { case 0x11: return 1; case 0x12: return 2; case 0x13: return 3; case 0x17: return 4; case 0x1B: return 5; default: return 0; }
}
static void switch_mode(MeetsCore *c, uint32_t newcpsr)
{
    int ob = bank_of(c->cpsr), nb = bank_of(newcpsr);
    if (ob != nb) {
        c->r13b[ob] = c->r[13]; c->r14b[ob] = c->r[14];
        if (ob == 1) { memcpy(c->r8_12_fiq, &c->r[8], 20); memcpy(&c->r[8], c->r8_12_usr, 20); }
        if (nb == 1) { memcpy(c->r8_12_usr, &c->r[8], 20); memcpy(&c->r[8], c->r8_12_fiq, 20); }
        c->r[13] = c->r13b[nb]; c->r[14] = c->r14b[nb];
    }
    c->cpsr = newcpsr;
    c->win_len = 0;                                                       /* meets_run's small loops are for one mode and no change of mode or bank */
}
static inline void set_cpsr(MeetsCore *c, uint32_t v) { switch_mode(c, v); }

/* ---------------------------------------------------------------------------------------------------- flash image */
uint8_t *meets_rom_wptr(MeetsCore *c, uint32_t off, int *oom)
{
    uint32_t g = (off >> MEETS_GRAN_SHIFT) & (MEETS_NGRAN - 1);
    if (c->rom[g] && c->rom_ro_hi && (const uint8_t *)c->rom[g] >= c->rom_ro_lo && (const uint8_t *)c->rom[g] < c->rom_ro_hi) {
        uint8_t *b = (uint8_t *)MEETS_CALLOC(MEETS_GRAN_SIZE);              /* read in place from where it cannot be written: its own memory first */
        if (!b) { if (oom) *oom = 1; c->oom_n++; return NULL; }
        memcpy(b, c->rom[g], MEETS_GRAN_SIZE);
        c->rom[g] = b; c->inval = 1; c->win_len = 0; c->rom_ro_copied++;
    }
    const int whole = c->rom[g] && !(c->rom_ff && c->rom[g] == c->rom_ff);
    if (!whole && (c->rom_sub[g] || (c->rom_paged_from && g >= c->rom_paged_from))) {   /* held page by page (meets_core.h): memory for this page only */
        uint8_t **s = c->rom_sub[g];
        const uint32_t pg = (off >> 12) & 15;
        if (!s) {
            s = (uint8_t **)MEETS_CALLOC(16 * sizeof(uint8_t *));
            if (!s) { if (oom) *oom = 1; c->oom_n++; return NULL; }
            c->rom_sub[g] = s; c->rom[g] = NULL; c->inval = 1; c->win_len = 0;
        }
        if (!s[pg]) {
            uint8_t *b = (uint8_t *)MEETS_CALLOC(0x1000);
            if (!b) { if (oom) *oom = 1; c->oom_n++; return NULL; }
            memset(b, 0xFF, 0x1000);
            s[pg] = b; c->rom_pages_held++;
        }
        c->rom_dirty[g] |= (uint16_t)(1u << pg);
        return s[pg] + (off & 0xFFFu);
    }
    if (!whole) {
        uint8_t *b = (uint8_t *)MEETS_CALLOC(MEETS_GRAN_SIZE);
        if (!b) { if (oom) *oom = 1; c->oom_n++; return NULL; }
        memset(b, 0xFF, MEETS_GRAN_SIZE);
        c->rom[g] = b; c->inval = 1; c->win_len = 0;                       /* (win_len: the small loop in meets_run sees it too) */
    }
    c->rom_dirty[g] |= (uint16_t)(1u << ((off >> 12) & 15));
    return c->rom[g] + (off & (MEETS_GRAN_SIZE - 1));
}
/* A read where there is no whole granule: 0xFF.., or the bytes of a granule held page by page (meets_core.h). Out of line and not in
 * internal RAM: rd_ is inlined into every instruction that reads memory, and the save area is read seldom. */
__attribute__((noinline)) uint32_t meets_rom_rd_pages(const MeetsCore *c, uint32_t off, int size)
{
    uint32_t v = 0;
    for (int i = size - 1; i >= 0; i--) { const uint32_t o = (off + (uint32_t)i) & (MEETS_ROM_SIZE - 1); const uint8_t *p = meets_rom_page(c, o); v = (v << 8) | (p ? p[o & 0xFFFu] : 0xFFu); }
    return v;
}
static inline uint8_t rom_rd8(const MeetsCore *c, uint32_t off)
{
    const uint8_t *p = c->rom[(off >> MEETS_GRAN_SHIFT) & (MEETS_NGRAN - 1)];
    return p ? p[off & (MEETS_GRAN_SIZE - 1)] : (uint8_t)meets_rom_rd_pages(c, off, 1);
}
static inline int rom_blank(const MeetsCore *c, uint32_t off)             /* nothing was written there since it was erased: no memory of its own, reads 0xFF */
{
    const uint8_t *g = c->rom[(off >> MEETS_GRAN_SHIFT) & (MEETS_NGRAN - 1)];
    return (!g || (c->rom_ff && g == c->rom_ff)) && !meets_rom_page(c, off);
}

/* ---------------------------------------------------------------------------------------------------- SPI NOR (25Q64: JEDEC C8 40 17) */
static void spi_begin(MeetsCore *c) { c->spi_cmd = -1; c->spi_n = 0; c->spi_addr = 0; c->spi_pending = 0; }
MEETS_IRAM static void spi_erase_do(MeetsCore *c)
{
    uint32_t a = c->spi_pend_addr, size = c->spi_pend_size; a = (a % MEETS_ROM_SIZE) & ~(size - 1);
    for (uint32_t o = a; o < a + size; o += 0x1000) {
        const uint32_t gi = (o >> MEETS_GRAN_SHIFT) & (MEETS_NGRAN - 1);
        if (c->rom_sub[gi]) {                                        /* held page by page: an erased page gives its memory back */
            uint8_t **const s = c->rom_sub[gi]; const uint32_t pg = (o >> 12) & 15;
            if (s[pg]) { MEETS_FREE(s[pg]); s[pg] = NULL; c->rom_pages_held--; c->rom_dirty[gi] |= (uint16_t)(1u << pg); }
            continue;
        }
        if (rom_blank(c, o)) continue;          /* never written since it was erased: already all 0xFF. The On erases its whole blank save area at every start; giving each of those 41 granules memory ran PSRAM out, and the failed erases kept its flash driver retrying */
        int oom = 0; uint8_t *p = meets_rom_wptr(c, o, &oom);
        if (p) memset(p, 0xFF, 0x1000);
    }
    c->spi_wel = 0;
}
MEETS_IRAM static void spi_end(MeetsCore *c)
{
    if (c->spi_pending) spi_erase_do(c);
    else if (c->spi_cmd == 0x02) c->spi_wel = 0;                  /* a page program finishes: write enable clears */
    c->spi_pending = 0;
}
MEETS_IRAM static uint8_t spi_xfer(MeetsCore *c, uint8_t b)
{
    if (c->spi_cmd < 0) {
        c->spi_cmd = b; c->spi_n = 0; c->spi_addr = 0;
        if (b == 0x06) c->spi_wel = 1; else if (b == 0x04) c->spi_wel = 0;
        return 0xFF;
    }
    int cmd = c->spi_cmd; c->spi_n++;
    if (cmd == 0x9F) { static const uint8_t id[3] = { 0xC8, 0x40, 0x17 }; return id[(c->spi_n - 1) % 3]; }
    if (cmd == 0x05 || cmd == 0x35 || cmd == 0x15) return (c->spi_wel && cmd == 0x05) ? 0x02 : 0x00;
    if (cmd == 0xC5) { c->spi_ext = b; return 0xFF; }
    if (cmd == 0x03 || cmd == 0x0B || cmd == 0x02 || cmd == 0x20 || cmd == 0xD8 || cmd == 0x52) {
        if (c->spi_n <= 3) {
            c->spi_addr = (c->spi_addr << 8) | b; if (c->spi_n == 3) c->spi_addr |= (uint32_t)c->spi_ext << 24;
            if (c->spi_n == 3 && (cmd == 0x20 || cmd == 0xD8 || cmd == 0x52) && c->spi_wel) {
                c->spi_pend_addr = c->spi_addr; c->spi_pend_size = cmd == 0x20 ? 0x1000 : cmd == 0x52 ? 0x8000 : 0x10000; c->spi_pending = 1;
            }
            return 0xFF;
        }
        if (cmd == 0x0B && c->spi_n == 4) return 0xFF;           /* dummy byte */
        if (cmd == 0x03 || cmd == 0x0B) { uint8_t v = rom_rd8(c, c->spi_addr % MEETS_ROM_SIZE); c->spi_addr++; return v; }
        if (cmd == 0x02) {
            if (c->spi_wel) {
                uint32_t a = c->spi_addr % MEETS_ROM_SIZE;
                if (b != 0xFF || !rom_blank(c, a)) { int oom = 0; uint8_t *p = meets_rom_wptr(c, a, &oom); if (p) *p &= b; }   /* 0xFF onto an untouched erased granule changes nothing */
                c->spi_addr = (c->spi_addr & ~0xFFu) | ((c->spi_addr + 1) & 0xFF);
            }
            return 0xFF;
        }
    }
    return 0xFF;
}

/* ---------------------------------------------------------------------------------------------------- peripheral register pages */
MEETS_IRAM static uint8_t *mm_page(MeetsCore *c, uint32_t a)
{
    uint32_t key = a >> 12;
    if (c->mm_last && c->mm_last_key == key) return c->mm_last;            /* the flash driver polls the same register page in a loop */
    for (int i = 0; i < c->mm_n; i++) if (c->mm_key[i] == key) { c->mm_last_key = key; return c->mm_last = c->mm[i]; }
    if (c->mm_n >= MEETS_PAGES) return NULL;
    uint8_t *p = (uint8_t *)MEETS_CALLOC(4096); if (!p) return NULL;
    c->mm[c->mm_n] = p; c->mm_key[c->mm_n] = key; return c->mm[c->mm_n++] ;
}
static inline uint32_t mm_w(MeetsCore *c, uint32_t a) { uint8_t *p = mm_page(c, a); uint32_t v = 0; if (p) memcpy(&v, p + (a & 0xFFC), 4); return v; }
static inline void mm_set(MeetsCore *c, uint32_t a, uint32_t v) { uint8_t *p = mm_page(c, a); if (p) memcpy(p + (a & 0xFFC), &v, 4); }

MEETS_IRAM static uint32_t tmr_read(MeetsCore *c, uint32_t off)
{
    off &= ~3u;
    if (off == 0x70) { c->tmr_ctr += 40; return c->tmr_ctr; }
    return off < 0x100 ? c->tmr[off >> 2] : 0;
}
/* The buzzer's pitch: its timer counts half the CPU clock, 12 MHz at the usual 24. For the hatching, an evolution and its Bluetooth the
 * firmware runs at 96 MHz (cpu_mhz, mmio_write) and writes periods four times as long for the same notes: worked out at 12 MHz those
 * came out two octaves low (the egg's sparkle 699 / 880 / 784 / 1046 Hz in the user's recording of 25 November for 2794 / 3520 / 3136 /
 * 4186, the notes the game plays at the usual clock too; and the connection chime, 262 / 330 / 392 for the menu sound's 1047 / 1319 / 1568). */
#define TONE_HZ(c, per) ((per) ? ((c)->cpu_mhz ? 0.5e6 * (c)->cpu_mhz : 12e6) / (per) : 0.0)
MEETS_IRAM static void tmr_write(MeetsCore *c, uint32_t off, uint32_t v)
{
    off &= ~3u; if (off >= 0x100) return;
    uint32_t old = c->tmr[off >> 2];
    if (off % 0x20 == 0) {                                        /* control/status: bit15 = expired (write 1 to clear), bit14 = interrupt enable */
        uint32_t nw = (old & 0x7FFF) | (v & 0x7FFF);
        if (!(v & 0x8000)) nw |= (old & 0x8000);
        c->tmr[off >> 2] = nw;
    } else c->tmr[off >> 2] = v;
    if (off == 0x88) {                                            /* buzzer = channel 4 PWM: period register */
        c->tone_per = v & 0xFFFF;
        if (c->tone_on && c->on_tone) { uint32_t per = 65536u - c->tone_per; c->on_tone(c, c->user, 2, TONE_HZ(c, per), (uint32_t)c->tick_n); }   /* a new pitch while the note sounds */
    }
    if (off == 0x80) {                                            /* ... and its enable bit */
        if ((v & 0x2000) && !c->tone_on) {
            uint32_t per = 65536u - c->tone_per; c->tone_on = 1; c->tone_start_tick = (uint32_t)c->tick_n;
            if (c->on_tone) c->on_tone(c, c->user, 1, TONE_HZ(c, per), 0);
        } else if (!(v & 0x2000) && c->tone_on) {
            uint32_t per = 65536u - c->tone_per; c->tone_on = 0;
            if (c->on_tone) c->on_tone(c, c->user, 0, TONE_HZ(c, per), (uint32_t)c->tick_n - c->tone_start_tick);
        }
    }
}
/* ---------------------------------------------------------------------------------------------------- clock (C0040000)
 * +0 seconds, +4 minutes, +8 hours (set by writing them; the firmware writes +4, +8, then +0), +10/14/18 an alarm time,
 * +50 control, +54 event bits (write 1 to clear), +58 event enables, +5C busy bits (the firmware waits for them to clear).
 * The firmware's handler (interrupt source 1) calls what it installed for each event: on the On only bit 1, the seconds that
 * move its clock and timers (eggs hatching, ageing). Without this the On's time never moved. */
static uint32_t rtc_read(MeetsCore *c, uint32_t off)
{
    switch (off) {
    case 0x00: return c->rtc_sec % 60;
    case 0x04: return c->rtc_sec / 60 % 60;
    case 0x08: return c->rtc_sec / 3600;
    case 0x54: return c->rtc_pend;
    case 0x5C: return 0;
    default: return mm_w(c, 0xC0040000u + off);
    }
}
static void rtc_write(MeetsCore *c, uint32_t off, uint32_t v)
{
    uint32_t s = c->rtc_sec % 60, m = c->rtc_sec / 60 % 60, h = c->rtc_sec / 3600;
    if (off == 0x00) { s = v % 60; c->rtc_ms = 0; }
    else if (off == 0x04) m = v % 60;
    else if (off == 0x08) h = v % 24;
    else if (off == 0x54) { c->rtc_pend &= ~v; return; }
    else return;
    c->rtc_sec = h * 3600 + m * 60 + s;
}
/* ---------------------------------------------------------------------------------------------------- analog converter (C00C0000)
 * Before Family, Connection, Go outside... (and once at start-up) the firmware measures the battery: it starts a conversion (+4 bits 4-5 with
 * bit 14 on) until it has 8 readings, each delivered by interrupt source 29 (+4 bit 15 done, bit 7 valid, the reading at +8), averages
 * them and refuses the feature below 0x592F. Without this it waited forever; it used to be patched build by build. */
static void adc_finish(MeetsCore *c)
{
    const uint32_t ctl = mm_w(c, 0xC00C0004u);
    c->adc_due = 0;
    mm_set(c, 0xC00C0004u, (ctl & ~0x30u) | 0x8080u);
    mm_set(c, 0xC00C0008u, c->adc_value ? c->adc_value & 0xFFFFu : 0xFFFFu);
    if (c->pend_n < 15) c->pending[c->pend_n++] = 29;
}
/* ---------------------------------------------------------------------------------------------------- clock chip on I2C (C0090000)
 * The controller: +4 register number, +8 data to write, +C bit 0 = write, bit 1 = read, +10 bit 0 = ready, +14 the byte read.
 * The chip keeps a seconds count across sleep and power-off. The firmware packs it as t << 15 into four bytes plus t >> 17 into
 * two (set: registers 0x11-0x15; read back: 0x31-0x35, alarm: 0x21-0x25). Before the On sleeps it writes an alarm, enables its
 * interrupt (0x50 bit 2) and cuts its own power; the alarm (or a key) powers it up again and it resumes from its saved state. */
static uint32_t ext_unpack(const uint8_t *r)     /* r[1..5] */
{
    const uint32_t lo = ((uint32_t)r[3] << 24 | (uint32_t)r[2] << 16 | (uint32_t)r[1] << 8) >> 15;
    return ((uint32_t)r[5] << 8 | r[4]) << 17 | lo;
}
static uint8_t ext_read(MeetsCore *c, uint8_t reg)
{
    if (reg >= 0x30 && reg <= 0x35) {
        const uint32_t t = c->ext_time, s = t << 15;
        switch (reg) {
        case 0x30: return 0;
        case 0x31: return (uint8_t)((s >> 8) & 0x80);
        case 0x32: return (uint8_t)(s >> 16);
        case 0x33: return (uint8_t)(s >> 24);
        case 0x34: return (uint8_t)(t >> 17);
        default:   return (uint8_t)(t >> 25);
        }
    }
    if (reg == 0x00) return c->ext[0] & (uint8_t)~0x10;                     /* bit 4 = busy: writes finish at once */
    return c->ext[reg];
}
static void ext_write(MeetsCore *c, uint8_t reg, uint8_t v)
{
    c->ext[reg] = v;
    if (reg == 0x15) { c->ext_time = ext_unpack(&c->ext[0x10]); c->ext_ms = 0; c->ext_sets++; }   /* set: its second starts now */
    if (reg == 0x25) { c->ext_alarm = ext_unpack(&c->ext[0x20]); c->ext_alarm_set = 1; }
}

static inline void rtc_tick(MeetsCore *c)        /* every ms, interrupts masked or not: the clocks are their own circuits */
{
    /* The clock chip counts its own seconds (ext_ms). It used to step with the SoC clock's second, and that one starts afresh whenever the
     * firmware sets it and at every cold start: each key that woke the toy cost the chip, which is the time the game keeps, the part of a
     * second that had passed (13 s in an hour with 14 such wake-ups, 2026-11-23). */
    if (++c->ext_ms >= 1000) {
        c->ext_ms = 0;
        c->ext_time++;
        if (c->ext_alarm_set && c->ext_time >= c->ext_alarm && (c->ext[0x50] & 4)) {
            c->ext_alarm_set = 0;
            c->ext[0x40] |= 4;
            c->ext_irq = 1;
        }
    }
    if (++c->rtc_ms < 1000) return;
    c->rtc_ms = 0;
    c->rtc_sec = (c->rtc_sec + 1) % 86400;
    c->rtc_pend |= 2;
    if (c->rtc_sec % 60 == 0) c->rtc_pend |= 4;
    c->rtc_irq = 1;
}

static void tmr_expire(MeetsCore *c, int ch) { uint32_t o = ch * 0x20; if (c->tmr[o >> 2] & 0x4000) c->tmr[o >> 2] |= 0x8000; }

/* ---------------------------------------------------------------------------------------------------- bus */
#ifdef MEETS_MMIO_LOG  /* PC builds only: which registers the firmware reads (finding unmodelled hardware) */
uint32_t meets_mmio_log_addr[512], meets_mmio_log_count[512], meets_mmio_log_pc[512]; int meets_mmio_log_n;
static void mmio_log(MeetsCore *c, uint32_t w)
{
    for (int i = 0; i < meets_mmio_log_n; i++) if (meets_mmio_log_addr[i] == w) { meets_mmio_log_count[i]++; return; }
    if (meets_mmio_log_n < 512) { meets_mmio_log_addr[meets_mmio_log_n] = w; meets_mmio_log_pc[meets_mmio_log_n] = c->r[15]; meets_mmio_log_count[meets_mmio_log_n++] = 1; }
}
#endif
#ifdef MEETS_IO_TRACE
void meets_io_trace(MeetsCore *c, int write, uint32_t a, uint32_t v, int size);   /* PC test: every register access (the test provides it) */
#endif
MEETS_IRAM static uint32_t mmio_read(MeetsCore *c, uint32_t a, int size)
{
    uint32_t w = a & ~3u, v;
#ifdef MEETS_MMIO_LOG
    mmio_log(c, w);
#endif
    if (a - 0xC0020000u < 0x1000u) { v = tmr_read(c, a - 0xC0020000u); }
    else if (a - 0xC0040000u < 0x100u) { v = rtc_read(c, w - 0xC0040000u); }
    else {
        switch (w) {
        case 0xC0000020u: mm_set(c, w, c->keys); c->key_reads++; break;
        case 0xD000003Cu: mm_set(c, w, (mm_w(c, 0xD000001Cu) & 0x8000) ? 2 : 1); break;
        case 0xD0000064u: mm_set(c, w, 0); break;
        case 0xC0150004u: mm_set(c, w, 0); break;
        case 0xC0090010u: mm_set(c, w, 1); break;
        case 0xC008000Cu: mm_set(c, w, (mm_w(c, w) & ~7u) | (c->mod_rx ? 1u : 0u)); break;   /* the module's port: bits 0-2 = received bytes waiting */
        case 0xC0080010u: c->mod_rx = 0; break;                                              /* ... and reading the byte takes it */
        case 0xC0060010u: mm_set(c, w, mm_w(c, w) | 0x10u); break;   /* the C0060000 port (DOWNLOAD in the connection list): bit 4 = nothing
                                                                       * received. Nothing is wired to it here; the firmware empties it in a loop
                                                                       * that ends on this bit, and froze there without it (22 November) */
        default: break;
        }
        v = mm_w(c, w);
    }
#ifdef MEETS_IO_TRACE
    meets_io_trace(c, 0, a, size == 4 ? v : (v >> ((a & 3) * 8)) & (size == 2 ? 0xFFFFu : 0xFFu), size);
#endif
    if (size == 4) return v;
    return (v >> ((a & 3) * 8)) & (size == 2 ? 0xFFFFu : 0xFFu);
}
/* the real D0100028 handler: pops the oldest pending source (FIFO) */
MEETS_IRAM static uint32_t irq_src(MeetsCore *c)
{
    if (!c->pend_n) return 0;
    uint32_t v = c->pending[0]; for (int i = 1; i < c->pend_n; i++) c->pending[i - 1] = c->pending[i]; c->pend_n--; return v;
}
MEETS_IRAM static uint32_t mmio_read_full(MeetsCore *c, uint32_t a, int size)
{
    if ((a & ~3u) == 0xD0100028u) { uint32_t v = irq_src(c); mm_set(c, a & ~3u, v); return size == 4 ? v : (v >> ((a & 3) * 8)) & (size == 2 ? 0xFFFFu : 0xFFu); }
    return mmio_read(c, a, size);
}
#ifdef MEETS_MMIO_LOG
uint32_t meets_mmio_wlog_addr[4096], meets_mmio_wlog_val[4096], meets_mmio_wlog_pc[4096]; int meets_mmio_wlog_n;
#endif
MEETS_IRAM static void mmio_write(MeetsCore *c, uint32_t a, uint32_t v, int size)
{
#ifdef MEETS_MMIO_LOG
    if (meets_mmio_wlog_n < 4096 && ((a >> 12) == 0xC0040 || (a & ~3u) == 0xD0000078u || (a >> 12) == 0xC0090)) { meets_mmio_wlog_addr[meets_mmio_wlog_n] = a; meets_mmio_wlog_val[meets_mmio_wlog_n] = v; meets_mmio_wlog_pc[meets_mmio_wlog_n++] = c->r[15]; }
#endif
#ifdef MEETS_IO_TRACE
    meets_io_trace(c, 1, a, v, size);
#endif
    const uint32_t gpio_before = (a & ~3u) == 0xC0000044u ? mm_w(c, 0xC0000044u) : 0;   /* the Bluetooth module's reset line (below) */
    if (a - 0xC0020000u < 0x1000u) { tmr_write(c, a - 0xC0020000u, v); return; }
    if (a - 0xC0040000u < 0x100u) rtc_write(c, a - 0xC0040000u, v);    /* and kept below, so the enables at +58 read back */
    else if (a == 0xC009000Cu) {                                          /* I2C: a transfer to or from the clock chip */
        const uint8_t reg = (uint8_t)mm_w(c, 0xC0090004u);
        if (v & 1) ext_write(c, reg, (uint8_t)mm_w(c, 0xC0090008u));
        else if (v & 2) mm_set(c, 0xC0090014u, ext_read(c, reg));
    }
    else if (a == 0xD0000078u && !(v & 1) && (mm_w(c, 0xD0000078u) & 1)) { c->powered_off = 1; c->stop = 1; c->win_len = 0; }   /* the power latch let go: asleep (stop now: the firmware only spins in a b . after this) */
    else if (a == 0xC00C0004u && size == 4) {                             /* the analog converter's control: bit 15 = done (write 1 to clear), 14 = on, 4-5 = start */
        v = (v & ~0x8000u) | (mm_w(c, a) & ~v & 0x8000u);
        if ((v & 0x4000u) && (v & 0x30u)) c->adc_due = 1;
    }
    if (a == 0xC0150000u) { int cs = (v >> 6) & 1; if (cs && !c->spi_cs) spi_begin(c); if (!cs && c->spi_cs) spi_end(c); c->spi_cs = (uint8_t)cs; }
    else if (a == 0xC0150008u) { uint8_t rx = spi_xfer(c, (uint8_t)v); mm_set(c, 0xC015000Cu, rx); }
    else if (a == 0xC0080008u) {                                          /* the Bluetooth module's port (SPI): a byte out, the byte that came back */
        const uint8_t rx = c->on_module ? c->on_module(c, c->user, (uint8_t)v) : 0;   /* nothing there: the line reads 0 */
        mm_set(c, 0xC0080010u, rx); c->mod_rx = 1;
    }
    else if (a == 0xD0500140u && (v & 0xFFF1u) == 0x20D1u && (v & 0xEu)) { if (c->on_flush) c->on_flush(c, c->user); }
    /* 0x20D3 = start of the LCD frame transfer (the 0x2083 / 0x20A3 strobes are the byte-wise command/data writes of the LCD init). Bits 1-3
     * are the panel bus's clock divider (v063 200099a0: the bus clock / the panel's clock, minus 1), set before a transfer with that bit 0
     * already on: 1 at the normal clock. The hatching's egg shake and the evolution's whole animation run with the CPU clock four times
     * faster (D00000AC divider 4 -> 1, v063 20013fec) and divider 7: their frames are started with 0x20DF, and were never shown here
     * (2026-11-25, PC, Wonder Garden: the hatching's egg shake, 20 pictures in its first 6 s, and 45 of an evolution's 29 s: the board
     * showed the last picture with the scene's notes over it; the two Japanese builds of 2018 keep divider 1 and were not affected). So any
     * divider counts; 0 (the write that clears it before setting the new one) does not, as before. */
    uint8_t *p = mm_page(c, a); if (!p) return;
    if (size == 4) memcpy(p + (a & 0xFFF), &v, 4); else if (size == 2) memcpy(p + (a & 0xFFF), &v, 2); else p[a & 0xFFF] = (uint8_t)v;
    /* The CPU clock: PLL = 6 MHz x the low byte of D000005C (0x10: 96 MHz), the CPU at PLL / (1 + the low 7 bits of D00000AC). The
     * firmware keeps it at 24 MHz (divider 3) and in what it stores at f80090a4 (v063); the hatching's egg shake and the save after it,
     * and an evolution's whole scene with its save, run at 96 MHz (divider 0, v063 20013fec). */
    if ((a & ~3u) == 0xD000005Cu || (a & ~3u) == 0xD00000ACu) {
        const uint32_t pll = (mm_w(c, 0xD000005Cu) & 0xFFu) * 6u, div = (mm_w(c, 0xD00000ACu) & 0x7Fu) + 1u;
        c->cpu_mhz = pll ? pll / div : 0;
    }
    /* GPIO 0x2C (port C0000044 bit 12) is the Bluetooth module's reset, low = held (routines 20003ed4 / 20003fa8 in v058): let go, the
     * module starts afresh and the firmware waits for it to say so (status 0x8040), else it resets it again every 110 ms */
    if ((a & ~3u) == 0xC0000044u && !(gpio_before & 0x1000u) && (mm_w(c, 0xC0000044u) & 0x1000u) && c->on_module_reset) c->on_module_reset(c, c->user);
}

static inline __attribute__((always_inline)) uint32_t rd_(MeetsCore *c, uint32_t a, int size)
{
    uint32_t off;
    if ((off = a - MEETS_SRAM_BASE) < MEETS_SRAM_SIZE - 3u) {
        const uint8_t *p = c->sram + off;
        if (size == 4) { if (!(a & 3)) return *(const uint32_t *)p; uint32_t v; memcpy(&v, p, 4); return v; }
        if (size == 2) { if (!(a & 1)) return *(const uint16_t *)p; return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
        return *p;
    }
    if ((a >> 24) == 0x20 && (a & 0x00FFFFFFu) < MEETS_ROM_SIZE - 3u) {
        uint32_t o = a & 0x7FFFFFu; const uint8_t *g = c->rom[o >> MEETS_GRAN_SHIFT];
        if (((o & 0xFFFFu) + size) <= MEETS_GRAN_SIZE) {
            if (!g) return meets_rom_rd_pages(c, o, size);           /* erased, or held page by page (the save area) */
            const uint8_t *p = g + (o & 0xFFFFu);
            if (size == 4) { if (!(a & 3)) return *(const uint32_t *)p; uint32_t v; memcpy(&v, p, 4); return v; }
            if (size == 2) { if (!(a & 1)) return *(const uint16_t *)p; return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
            return *p;
        }
        uint32_t v = 0; for (int i = size - 1; i >= 0; i--) v = (v << 8) | rom_rd8(c, o + i); return v;
    }
    if (a < 0x1000u - 3u) { uint32_t v = 0; memcpy(&v, c->low + a, size); return v; }
    if ((a >> 28) == 0xC || (a >> 28) == 0xD || a >= 0xFF000000u) return mmio_read_full(c, a, size);
    if ((off = a - MEETS_SRAM_BASE) < MEETS_SRAM_SIZE) { uint32_t v = 0; for (int i = size - 1; i >= 0; i--) v = (v << 8) | (off + i < MEETS_SRAM_SIZE ? c->sram[off + i] : 0); return v; }
    return 0;
}
static inline __attribute__((always_inline)) void wr_(MeetsCore *c, uint32_t a, uint32_t v, int size)
{
    uint32_t off;
    c->wr_n++;                                                                  /* for the wait-loop check in meets_run */
    if ((off = a - MEETS_SRAM_BASE) < MEETS_SRAM_SIZE - 3u) {
        uint8_t *p = c->sram + off;
        if (size == 4) { if (!(a & 3)) *(uint32_t *)p = v; else memcpy(p, &v, 4); }
        else if (size == 2) { if (!(a & 1)) *(uint16_t *)p = (uint16_t)v; else { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); } }
        else *p = (uint8_t)v;
        return;
    }
    if (a < 0x1000u - 3u) { memcpy(c->low + a, &v, size); return; }
    if ((a >> 28) == 0xC || (a >> 28) == 0xD || a >= 0xFF000000u) { mmio_write(c, a, v, size); return; }
    if ((off = a - MEETS_SRAM_BASE) < MEETS_SRAM_SIZE) { for (int i = 0; i < size && off + i < MEETS_SRAM_SIZE; i++) c->sram[off + i] = (uint8_t)(v >> (8 * i)); return; }
    /* ROM (XIP) and everything else: writes are ignored (flash is written through the SPI controller) */
}
uint32_t meets_rd32(MeetsCore *c, uint32_t a) { uint32_t off; if ((off = a - MEETS_SRAM_BASE) < MEETS_SRAM_SIZE - 3u) { uint32_t v; memcpy(&v, c->sram + off, 4); return v; } return rd_(c, a, 4); }
uint8_t meets_rd8(MeetsCore *c, uint32_t a) { return (uint8_t)rd_(c, a, 1); }
void meets_wr32(MeetsCore *c, uint32_t a, uint32_t v) { wr_(c, a, v, 4); }
#define RD32(a) rd_(c, (a), 4)
#define RD16(a) rd_(c, (a), 2)
#define RD8(a)  rd_(c, (a), 1)
#define WR32(a, v) wr_(c, (a), (v), 4)
#define WR16(a, v) wr_(c, (a), (v), 2)
#define WR8(a, v)  wr_(c, (a), (v), 1)

/* ---------------------------------------------------------------------------------------------------- CPU helpers */
/* The condition codes as one table look-up: bit (NZCV) of COND_PASS[cond] says whether cond passes. A switch here was a jump table on
 * every conditional instruction, and on the board's Xtensa core every jump costs cycles (2026-11-22). */
static const uint16_t COND_PASS[16] = {0xf0f0, 0x0f0f, 0xcccc, 0x3333, 0xff00, 0x00ff, 0xaaaa, 0x5555, 0x0c0c, 0xf3f3, 0xaa55, 0x55aa, 0x0a05, 0xf5fa, 0xffff, 0x0000};
static inline int cond_ok(uint32_t cpsr, uint32_t cond) { return (COND_PASS[cond] >> (cpsr >> 28)) & 1u; }
static inline void set_nz(MeetsCore *c, uint32_t v) { c->cpsr = (c->cpsr & ~(F_N | F_Z)) | (v & F_N) | (v == 0 ? F_Z : 0); }
static inline void set_nzcv(MeetsCore *c, uint32_t res, int cf, int vf) { c->cpsr = (c->cpsr & ~(F_N | F_Z | F_C | F_V)) | (res & F_N) | (res == 0 ? F_Z : 0) | (cf ? F_C : 0) | (vf ? F_V : 0); }
/* 32-bit arithmetic for the carry (the 64-bit sum it replaced is several instructions more on the board's 32-bit core). */
static inline uint32_t add_flags(MeetsCore *c, uint32_t a, uint32_t b, uint32_t cin, int s)
{
    const uint32_t t = a + b, res = t + cin;
    if (s) set_nzcv(c, res, (t < a) | (res < t), (~(a ^ b) & (a ^ res)) >> 31);
    return res;
}
static inline uint32_t sub_flags(MeetsCore *c, uint32_t a, uint32_t b, uint32_t cin, int s)     /* a - b - !cin  (cin=1 for SUB): a + ~b + cin */
{
    return add_flags(c, a, ~b, cin, s);
}
MEETS_IRAM static void exception(MeetsCore *c, uint32_t mode, uint32_t vec, uint32_t lr, int irq_mask)
{
    uint32_t old = c->cpsr; int nb = bank_of(mode);
    switch_mode(c, (old & ~0x3Fu) | mode | F_I);
    c->spsr[nb] = old; c->r[14] = lr; c->r[15] = vec; (void)irq_mask;
}
static inline void branch_ex(MeetsCore *c, uint32_t target)                        /* BX / interworking load */
{
    if (((target & 1) ? F_T : 0) != (c->cpsr & F_T)) c->win_len = 0;     /* ARM <-> Thumb: meets_run's small loops are for one of them */
    if (target & 1) { c->cpsr |= F_T; c->r[15] = target & ~1u; } else { c->cpsr &= ~F_T; c->r[15] = target & ~3u; }
}

/* ---------------------------------------------------------------------------------------------------- ARM execution */
static inline uint32_t shift_imm(MeetsCore *c, uint32_t v, uint32_t type, uint32_t amt, uint32_t *cout)
{
    uint32_t cf = (c->cpsr & F_C) ? 1 : 0;
    switch (type) {
    case 0: if (amt == 0) { *cout = cf; return v; } if (amt < 32) { *cout = (v >> (32 - amt)) & 1; return v << amt; } if (amt == 32) { *cout = v & 1; return 0; } *cout = 0; return 0;
    case 1: if (amt == 0) amt = 32; if (amt < 32) { *cout = (v >> (amt - 1)) & 1; return v >> amt; } if (amt == 32) { *cout = v >> 31; return 0; } *cout = 0; return 0;
    case 2: if (amt == 0) amt = 32; if (amt < 32) { *cout = (v >> (amt - 1)) & 1; return (uint32_t)((int32_t)v >> amt); } *cout = v >> 31; return (uint32_t)((int32_t)v >> 31);
    default: if (amt == 0) { *cout = v & 1; return (v >> 1) | (cf << 31); } amt &= 31; if (amt == 0) { *cout = v >> 31; return v; } *cout = (v >> (amt - 1)) & 1; return (v >> amt) | (v << (32 - amt));
    }
}
static inline uint32_t shift_reg(MeetsCore *c, uint32_t v, uint32_t type, uint32_t amt, uint32_t *cout)    /* amount from a register (bottom byte) */
{
    uint32_t cf = (c->cpsr & F_C) ? 1 : 0; amt &= 0xFF;
    if (amt == 0) { *cout = cf; return v; }
    switch (type) {
    case 0: if (amt < 32) { *cout = (v >> (32 - amt)) & 1; return v << amt; } if (amt == 32) { *cout = v & 1; return 0; } *cout = 0; return 0;
    case 1: if (amt < 32) { *cout = (v >> (amt - 1)) & 1; return v >> amt; } if (amt == 32) { *cout = v >> 31; return 0; } *cout = 0; return 0;
    case 2: if (amt < 32) { *cout = (v >> (amt - 1)) & 1; return (uint32_t)((int32_t)v >> amt); } *cout = v >> 31; return (uint32_t)((int32_t)v >> 31);
    default: amt &= 31; if (amt == 0) { *cout = v >> 31; return v; } *cout = (v >> (amt - 1)) & 1; return (v >> amt) | (v << (32 - amt));
    }
}

MEETS_COLD static void arm_step(MeetsCore *c, uint32_t pc, uint32_t op)   /* in flash since the handler table (2026-11-22): it only does what the table does not, about 0.5% of what the On runs */
{
    c->r[15] = pc + 4;                                                     /* default: fall through (branches overwrite) */
    uint32_t cond = op >> 28;
    if (cond != 14 && !cond_ok(c->cpsr, cond)) return;
    uint32_t pc8 = pc + 8;
    uint32_t t = (op >> 25) & 7;
    if (t == 0 && (op & 0xF0) == 0x90) {                                   /* multiply family / swap */
        if ((op & 0x0FC000F0) == 0x00000090) {                             /* MUL / MLA */
            uint32_t rd = (op >> 16) & 15, rn = (op >> 12) & 15, rs = (op >> 8) & 15, rm = op & 15;
            uint32_t res = c->r[rm] * c->r[rs]; if (op & (1u << 21)) res += c->r[rn];
            c->r[rd] = res; if (op & (1u << 20)) set_nz(c, res);
        } else if ((op & 0x0F8000F0) == 0x00800090) {                      /* UMULL / UMLAL / SMULL / SMLAL */
            uint32_t rdhi = (op >> 16) & 15, rdlo = (op >> 12) & 15, rs = (op >> 8) & 15, rm = op & 15; uint64_t res;
            if (op & (1u << 22)) res = (uint64_t)((int64_t)(int32_t)c->r[rm] * (int32_t)c->r[rs]); else res = (uint64_t)c->r[rm] * c->r[rs];
            if (op & (1u << 21)) res += ((uint64_t)c->r[rdhi] << 32) | c->r[rdlo];
            c->r[rdlo] = (uint32_t)res; c->r[rdhi] = (uint32_t)(res >> 32);
            if (op & (1u << 20)) c->cpsr = (c->cpsr & ~(F_N | F_Z)) | ((res >> 63) ? F_N : 0) | (res == 0 ? F_Z : 0);
        } else if ((op & 0x0FB00FF0) == 0x01000090) {                      /* SWP / SWPB */
            uint32_t rn = (op >> 16) & 15, rd = (op >> 12) & 15, rm = op & 15; uint32_t addr = c->r[rn], tmp;
            if (op & (1u << 22)) { tmp = RD8(addr); WR8(addr, c->r[rm]); } else { tmp = RD32(addr); WR32(addr, c->r[rm]); }
            c->r[rd] = tmp;
        }
        return;
    }
    if (t == 0 && (op & 0x90) == 0x90 && (op & 0x60) != 0) {              /* halfword / signed transfers */
        uint32_t rn = (op >> 16) & 15, rd = (op >> 12) & 15, load = op & (1u << 20), P = op & (1u << 24), U = op & (1u << 23), W = op & (1u << 21);
        uint32_t off = (op & (1u << 22)) ? (((op >> 4) & 0xF0) | (op & 0xF)) : c->r[op & 15];
        uint32_t base = rn == 15 ? pc8 : c->r[rn], addr = P ? (U ? base + off : base - off) : base, sh = (op >> 5) & 3, val;
        if (load) {
            if (sh == 1) val = RD16(addr); else if (sh == 2) val = (uint32_t)(int32_t)(int8_t)RD8(addr); else val = (uint32_t)(int32_t)(int16_t)RD16(addr);
        } else val = (rd == 15 ? pc + 12 : c->r[rd]);
        if (!P) addr = U ? base + off : base - off;
        if (!load) WR16(P ? addr : base, val);
        if (!P || W) { if (rn != rd || !load) c->r[rn] = P ? addr : addr; }
        if (load) c->r[rd] = val;
        if (load && rd == 15) c->r[15] = val & ~1u;
        return;
    }
    switch (t) {
    case 0: case 1: {                                                      /* data processing / MRS / MSR / BX */
        uint32_t opc = (op >> 21) & 15, S = (op >> 20) & 1, rn = (op >> 16) & 15, rd = (op >> 12) & 15;
        if (!S && opc >= 8 && opc <= 11) {                                 /* miscellaneous: MRS, MSR, BX */
            if ((op & 0x0FFFFFF0) == 0x012FFF10) { branch_ex(c, c->r[op & 15]); return; }              /* BX */
            if ((op & 0x0FBF0FFF) == 0x010F0000) { uint32_t sp = (op & (1u << 22)) ? c->spsr[bank_of(c->cpsr)] : c->cpsr; c->r[rd] = sp; return; }   /* MRS */
            if ((op & 0x0DB0F000) == 0x0120F000) {                         /* MSR */
                uint32_t val; if (op & (1u << 25)) { uint32_t imm = op & 0xFF, rot = ((op >> 8) & 15) * 2; val = rot ? (imm >> rot) | (imm << (32 - rot)) : imm; } else val = c->r[op & 15];
                uint32_t mask = 0; if (op & (1u << 19)) mask |= 0xFF000000u; if (op & (1u << 18)) mask |= 0x00FF0000u; if (op & (1u << 17)) mask |= 0x0000FF00u; if (op & (1u << 16)) mask |= 0xFF;
                if (op & (1u << 22)) { int b = bank_of(c->cpsr); c->spsr[b] = (c->spsr[b] & ~mask) | (val & mask); }
                else { if ((c->cpsr & 0x1F) == 0x10) mask &= 0xFF000000u; set_cpsr(c, (c->cpsr & ~mask) | (val & mask)); }
                return;
            }
            return;                                                         /* anything else here is undefined: ignore */
        }
        uint32_t op2, sc;
        if (op & (1u << 25)) { uint32_t imm = op & 0xFF, rot = ((op >> 8) & 15) * 2; op2 = rot ? (imm >> rot) | (imm << (32 - rot)) : imm; sc = rot ? (op2 >> 31) : ((c->cpsr & F_C) ? 1 : 0); }
        else {
            uint32_t rm = op & 15, rmv = rm == 15 ? pc8 : c->r[rm];
            if (op & 0x10) { rmv = rm == 15 ? pc + 12 : c->r[rm]; op2 = shift_reg(c, rmv, (op >> 5) & 3, c->r[(op >> 8) & 15], &sc); }
            else op2 = shift_imm(c, rmv, (op >> 5) & 3, (op >> 7) & 31, &sc);
        }
        uint32_t a = rn == 15 ? ((op & (1u << 25)) || !(op & 0x10) ? pc8 : pc + 12) : c->r[rn], res = 0; int wr = 1, logical = 0;
        uint32_t cf = (c->cpsr & F_C) ? 1 : 0;
        switch (opc) {
        case 0: res = a & op2; logical = 1; break;                          /* AND */
        case 1: res = a ^ op2; logical = 1; break;                          /* EOR */
        case 2: res = sub_flags(c, a, op2, 1, S && rd != 15); break;        /* SUB */
        case 3: res = sub_flags(c, op2, a, 1, S && rd != 15); break;        /* RSB */
        case 4: res = add_flags(c, a, op2, 0, S && rd != 15); break;        /* ADD */
        case 5: res = add_flags(c, a, op2, cf, S && rd != 15); break;       /* ADC */
        case 6: res = sub_flags(c, a, op2, cf, S && rd != 15); break;       /* SBC */
        case 7: res = sub_flags(c, op2, a, cf, S && rd != 15); break;       /* RSC */
        case 8: res = a & op2; logical = 1; wr = 0; break;                  /* TST */
        case 9: res = a ^ op2; logical = 1; wr = 0; break;                  /* TEQ */
        case 10: sub_flags(c, a, op2, 1, 1); wr = 0; break;                 /* CMP */
        case 11: add_flags(c, a, op2, 0, 1); wr = 0; break;                 /* CMN */
        case 12: res = a | op2; logical = 1; break;                         /* ORR */
        case 13: res = op2; logical = 1; break;                             /* MOV */
        case 14: res = a & ~op2; logical = 1; break;                        /* BIC */
        default: res = ~op2; logical = 1; break;                            /* MVN */
        }
        if (S && logical && !(wr && rd == 15)) { set_nz(c, res); c->cpsr = (c->cpsr & ~F_C) | (sc ? F_C : 0); }
        if (wr) {
            if (rd == 15) {
                if (S) { int b = bank_of(c->cpsr); uint32_t sp = c->spsr[b]; set_cpsr(c, sp); c->r[15] = res & ((c->cpsr & F_T) ? ~1u : ~3u); }
                else c->r[15] = res & ~3u;
            } else c->r[rd] = res;
        }
        return;
    }
    case 2: case 3: {                                                      /* LDR / STR */
        if (t == 3 && (op & 0x10)) { exception(c, 0x1B, 0x04, pc + 4, 0); return; }     /* undefined */
        uint32_t rn = (op >> 16) & 15, rd = (op >> 12) & 15, P = op & (1u << 24), U = op & (1u << 23), B = op & (1u << 22), W = op & (1u << 21), L = op & (1u << 20), off;
        if (t == 2) off = op & 0xFFF; else { uint32_t sc, rmv = (op & 15) == 15 ? pc8 : c->r[op & 15]; off = shift_imm(c, rmv, (op >> 5) & 3, (op >> 7) & 31, &sc); }
        uint32_t base = rn == 15 ? pc8 : c->r[rn], addr = P ? (U ? base + off : base - off) : base;
        if (L) {
            uint32_t val = B ? RD8(addr) : RD32(addr);
            if (!P || W) c->r[rn] = P ? addr : (U ? base + off : base - off);
            if (rd == 15) branch_ex(c, val); else c->r[rd] = val;
        } else {
            uint32_t val = rd == 15 ? pc + 12 : c->r[rd];
            if (B) WR8(addr, val); else WR32(addr, val);
            if (!P || W) c->r[rn] = P ? addr : (U ? base + off : base - off);
        }
        return;
    }
    case 4: {                                                              /* LDM / STM */
        uint32_t rn = (op >> 16) & 15, list = op & 0xFFFF, P = op & (1u << 24), U = op & (1u << 23), S = op & (1u << 22), W = op & (1u << 21), L = op & (1u << 20);
        uint32_t n = 0; for (uint32_t i = 0; i < 16; i++) if (list & (1u << i)) n++;
        uint32_t base = c->r[rn], addr = U ? (P ? base + 4 : base) : (P ? base - 4 * n : base - 4 * n + 4), newbase = U ? base + 4 * n : base - 4 * n;
        int user_bank = S && (!L || !(list & 0x8000)) && ((c->cpsr & 0x1F) != 0x10 && (c->cpsr & 0x1F) != 0x1F);
        uint32_t savecpsr = c->cpsr;
        if (user_bank) { uint32_t m = (c->cpsr & ~0x1Fu) | 0x10; /* read/write the user bank registers */ int ob = bank_of(c->cpsr); (void)m;
            /* swap in the user bank for the duration of the transfer */
            c->r13b[ob] = c->r[13]; c->r14b[ob] = c->r[14]; if (ob == 1) { memcpy(c->r8_12_fiq, &c->r[8], 20); memcpy(&c->r[8], c->r8_12_usr, 20); }
            c->r[13] = c->r13b[0]; c->r[14] = c->r14b[0]; }
        int first = 1, ldpc = 0; uint32_t pcval = 0;
        for (uint32_t i = 0; i < 16; i++) {
            if (!(list & (1u << i))) continue;
            if (L) { uint32_t v = RD32(addr); if (i == 15) { ldpc = 1; pcval = v; } else c->r[i] = v; }
            else { uint32_t v = c->r[i]; if (i == 15) v = pc + 12; if (i == rn && !first && W) v = newbase; WR32(addr, v); }
            addr += 4; first = 0;
        }
        if (user_bank) { int ob = bank_of(savecpsr); c->r13b[0] = c->r[13]; c->r14b[0] = c->r[14]; if (ob == 1) { memcpy(c->r8_12_usr, &c->r[8], 20); memcpy(&c->r[8], c->r8_12_fiq, 20); }
            c->r[13] = c->r13b[ob]; c->r[14] = c->r14b[ob]; }
        if (W && !(L && (list & (1u << rn)))) c->r[rn] = newbase;
        if (ldpc) { if (S) { int b = bank_of(c->cpsr); set_cpsr(c, c->spsr[b]); c->r[15] = pcval & ((c->cpsr & F_T) ? ~1u : ~3u); } else branch_ex(c, pcval); }
        return;
    }
    case 5: {                                                              /* B / BL */
        int32_t off = (int32_t)(op << 8) >> 6;
        if (op & (1u << 24)) c->r[14] = pc + 4;
        c->r[15] = pc8 + (uint32_t)off;
        return;
    }
    case 6: return;                                                         /* coprocessor transfers: ignored */
    default:
        if ((op & 0x0F000000) == 0x0F000000) { exception(c, 0x13, 0x08, pc + 4, 0); return; }          /* SWI */
        return;                                                             /* coprocessor operations: ignored */
    }
}

/* ---------------------------------------------------------------------------------------------------- Thumb execution */
static inline void alu_thumb(MeetsCore *c, uint32_t opc, uint32_t rd, uint32_t rs)
{
    uint32_t a = c->r[rd], b = c->r[rs], res; uint32_t cf = (c->cpsr & F_C) ? 1 : 0, sc;
    switch (opc) {
    case 0: res = a & b; set_nz(c, res); c->r[rd] = res; break;
    case 1: res = a ^ b; set_nz(c, res); c->r[rd] = res; break;
    case 2: res = shift_reg(c, a, 0, b, &sc); set_nz(c, res); c->cpsr = (c->cpsr & ~F_C) | (sc ? F_C : 0); c->r[rd] = res; break;
    case 3: res = shift_reg(c, a, 1, b, &sc); set_nz(c, res); c->cpsr = (c->cpsr & ~F_C) | (sc ? F_C : 0); c->r[rd] = res; break;
    case 4: res = shift_reg(c, a, 2, b, &sc); set_nz(c, res); c->cpsr = (c->cpsr & ~F_C) | (sc ? F_C : 0); c->r[rd] = res; break;
    case 5: c->r[rd] = add_flags(c, a, b, cf, 1); break;
    case 6: c->r[rd] = sub_flags(c, a, b, cf, 1); break;
    case 7: res = shift_reg(c, a, 3, b, &sc); set_nz(c, res); c->cpsr = (c->cpsr & ~F_C) | (sc ? F_C : 0); c->r[rd] = res; break;
    case 8: set_nz(c, a & b); break;
    case 9: c->r[rd] = sub_flags(c, 0, b, 1, 1); break;
    case 10: sub_flags(c, a, b, 1, 1); break;
    case 11: add_flags(c, a, b, 0, 1); break;
    case 12: res = a | b; set_nz(c, res); c->r[rd] = res; break;
    case 13: res = a * b; set_nz(c, res); c->r[rd] = res; break;
    case 14: res = a & ~b; set_nz(c, res); c->r[rd] = res; break;
    default: res = ~b; set_nz(c, res); c->r[rd] = res; break;
    }
}
/* One Thumb instruction: a small function for each group of the top five bits, chosen from a table (2026-11-22). The chip's own counters
 * showed the one big switch inlined into the run loop costing 57 machine instructions and 7.5 taken jumps per instruction: the loop had
 * too few registers left and its tests became branches around jumps. Each group's statements are the ones the switch had. */
typedef void (*ThumbFn)(MeetsCore *c, uint32_t pc, uint32_t op);
MEETS_IRAM static void th_shift(MeetsCore *c, uint32_t pc, uint32_t op)                 /* shift by immediate */
{
    c->r[15] = pc + 2;
    uint32_t rd = op & 7, rs = (op >> 3) & 7, amt = (op >> 6) & 31, sc, res = shift_imm(c, c->r[rs], op >> 11, amt, &sc);
    c->r[rd] = res; set_nz(c, res); c->cpsr = (c->cpsr & ~F_C) | (sc ? F_C : 0);
}
MEETS_IRAM static void th_addsub(MeetsCore *c, uint32_t pc, uint32_t op)                /* add / sub */
{
    c->r[15] = pc + 2;
    uint32_t rd = op & 7, a = c->r[(op >> 3) & 7], b = (op & (1u << 10)) ? ((op >> 6) & 7) : c->r[(op >> 6) & 7];
    c->r[rd] = (op & (1u << 9)) ? sub_flags(c, a, b, 1, 1) : add_flags(c, a, b, 0, 1);
}
MEETS_IRAM static void th_movi(MeetsCore *c, uint32_t pc, uint32_t op) { c->r[15] = pc + 2; c->r[(op >> 8) & 7] = op & 0xFF; set_nz(c, op & 0xFF); }    /* MOV imm */
MEETS_IRAM static void th_cmpi(MeetsCore *c, uint32_t pc, uint32_t op) { c->r[15] = pc + 2; sub_flags(c, c->r[(op >> 8) & 7], op & 0xFF, 1, 1); }       /* CMP imm */
MEETS_IRAM static void th_addi(MeetsCore *c, uint32_t pc, uint32_t op) { c->r[15] = pc + 2; uint32_t rd = (op >> 8) & 7; c->r[rd] = add_flags(c, c->r[rd], op & 0xFF, 0, 1); }
MEETS_IRAM static void th_subi(MeetsCore *c, uint32_t pc, uint32_t op) { c->r[15] = pc + 2; uint32_t rd = (op >> 8) & 7; c->r[rd] = sub_flags(c, c->r[rd], op & 0xFF, 1, 1); }
MEETS_IRAM static void th_hi_alu(MeetsCore *c, uint32_t pc, uint32_t op)
{
    uint32_t pc4 = pc + 4;
    c->r[15] = pc + 2;
    if (op & (1u << 10)) {                                             /* hi register ops / BX */
        uint32_t opc = (op >> 8) & 3, rd = (op & 7) | ((op >> 4) & 8), rs = (op >> 3) & 15, b = rs == 15 ? pc4 : c->r[rs];
        if (opc == 3) { branch_ex(c, b); return; }                     /* BX (BLX ignored) */
        uint32_t a = rd == 15 ? pc4 : c->r[rd];
        if (opc == 0) { a += b; } else if (opc == 1) { sub_flags(c, a, b, 1, 1); return; } else a = b;
        if (rd == 15) c->r[15] = a & ~1u; else c->r[rd] = a;
        return;
    }
    alu_thumb(c, (op >> 6) & 15, op & 7, (op >> 3) & 7);
}
MEETS_IRAM static void th_ldrlit(MeetsCore *c, uint32_t pc, uint32_t op) { c->r[15] = pc + 2; c->r[(op >> 8) & 7] = RD32((((pc + 4) & ~3u)) + ((op & 0xFF) << 2)); }   /* LDR literal */
MEETS_IRAM static void th_regoff(MeetsCore *c, uint32_t pc, uint32_t op)               /* load/store register offset */
{
    c->r[15] = pc + 2;
    uint32_t rd = op & 7, addr = c->r[(op >> 3) & 7] + c->r[(op >> 6) & 7];
    if (!(op & (1u << 9))) {
        switch ((op >> 10) & 3) { case 0: WR32(addr, c->r[rd]); break; case 1: WR8(addr, c->r[rd]); break; case 2: c->r[rd] = RD32(addr); break; default: c->r[rd] = RD8(addr); break; }
    } else {
        switch ((op >> 10) & 3) { case 0: WR16(addr, c->r[rd]); break; case 1: c->r[rd] = (uint32_t)(int32_t)(int8_t)RD8(addr); break; case 2: c->r[rd] = RD16(addr); break; default: c->r[rd] = (uint32_t)(int32_t)(int16_t)RD16(addr); break; }
    }
}
MEETS_IRAM static void th_str(MeetsCore *c, uint32_t pc, uint32_t op) { c->r[15] = pc + 2; uint32_t rd = op & 7, addr = c->r[(op >> 3) & 7] + (((op >> 6) & 31) << 2); WR32(addr, c->r[rd]); }
MEETS_IRAM static void th_ldr(MeetsCore *c, uint32_t pc, uint32_t op) { c->r[15] = pc + 2; uint32_t rd = op & 7, addr = c->r[(op >> 3) & 7] + (((op >> 6) & 31) << 2); c->r[rd] = RD32(addr); }
MEETS_IRAM static void th_strb(MeetsCore *c, uint32_t pc, uint32_t op) { c->r[15] = pc + 2; uint32_t rd = op & 7, addr = c->r[(op >> 3) & 7] + ((op >> 6) & 31); WR8(addr, c->r[rd]); }
MEETS_IRAM static void th_ldrb(MeetsCore *c, uint32_t pc, uint32_t op) { c->r[15] = pc + 2; uint32_t rd = op & 7, addr = c->r[(op >> 3) & 7] + ((op >> 6) & 31); c->r[rd] = RD8(addr); }
MEETS_IRAM static void th_strh(MeetsCore *c, uint32_t pc, uint32_t op) { c->r[15] = pc + 2; uint32_t rd = op & 7, addr = c->r[(op >> 3) & 7] + (((op >> 6) & 31) << 1); WR16(addr, c->r[rd]); }
MEETS_IRAM static void th_ldrh(MeetsCore *c, uint32_t pc, uint32_t op) { c->r[15] = pc + 2; uint32_t rd = op & 7, addr = c->r[(op >> 3) & 7] + (((op >> 6) & 31) << 1); c->r[rd] = RD16(addr); }
MEETS_IRAM static void th_strsp(MeetsCore *c, uint32_t pc, uint32_t op) { c->r[15] = pc + 2; WR32(c->r[13] + ((op & 0xFF) << 2), c->r[(op >> 8) & 7]); }
MEETS_IRAM static void th_ldrsp(MeetsCore *c, uint32_t pc, uint32_t op) { c->r[15] = pc + 2; c->r[(op >> 8) & 7] = RD32(c->r[13] + ((op & 0xFF) << 2)); }
MEETS_IRAM static void th_addpc(MeetsCore *c, uint32_t pc, uint32_t op) { c->r[15] = pc + 2; c->r[(op >> 8) & 7] = ((pc + 4) & ~3u) + ((op & 0xFF) << 2); }   /* ADD rd, PC, imm */
MEETS_IRAM static void th_addsp(MeetsCore *c, uint32_t pc, uint32_t op) { c->r[15] = pc + 2; c->r[(op >> 8) & 7] = c->r[13] + ((op & 0xFF) << 2); }           /* ADD rd, SP, imm */
MEETS_IRAM static void th_misc(MeetsCore *c, uint32_t pc, uint32_t op)
{
    c->r[15] = pc + 2;
    if ((op & 0xFF00) == 0xB000) { if (op & 0x80) c->r[13] -= (op & 0x7F) << 2; else c->r[13] += (op & 0x7F) << 2; return; }
    if ((op & 0x0600) == 0x0400) {                                     /* PUSH / POP */
        uint32_t list = op & 0xFF, n = 0; for (uint32_t i = 0; i < 8; i++) if (list & (1u << i)) n++;
        if (op & 0x100) n++;
        if (!(op & (1u << 11))) {                                      /* PUSH */
            uint32_t sp = c->r[13] - 4 * n, a = sp;
            for (uint32_t i = 0; i < 8; i++) if (list & (1u << i)) { WR32(a, c->r[i]); a += 4; }
            if (op & 0x100) WR32(a, c->r[14]);
            c->r[13] = sp;
        } else {
            uint32_t a = c->r[13];
            for (uint32_t i = 0; i < 8; i++) if (list & (1u << i)) { c->r[i] = RD32(a); a += 4; }
            if (op & 0x100) { uint32_t v = RD32(a); a += 4; c->r[13] = a; branch_ex(c, v); return; }
            c->r[13] = a;
        }
    }
}
MEETS_IRAM static void th_ldmstm(MeetsCore *c, uint32_t pc, uint32_t op)               /* STMIA / LDMIA */
{
    c->r[15] = pc + 2;
    uint32_t rb = (op >> 8) & 7, list = op & 0xFF, a = c->r[rb];
    if (!(op & (1u << 11))) { for (uint32_t i = 0; i < 8; i++) if (list & (1u << i)) { WR32(a, c->r[i]); a += 4; } c->r[rb] = a; }
    else { for (uint32_t i = 0; i < 8; i++) if (list & (1u << i)) { c->r[i] = RD32(a); a += 4; } if (!(list & (1u << rb))) c->r[rb] = a; }
}
MEETS_IRAM static void th_bcond(MeetsCore *c, uint32_t pc, uint32_t op)                /* conditional branch / SWI */
{
    c->r[15] = pc + 2;
    uint32_t cnd = (op >> 8) & 15;
    if (cnd == 15) { exception(c, 0x13, 0x08, pc + 2, 0); c->cpsr &= ~F_T; return; }
    if (cnd != 14 && cond_ok(c->cpsr, cnd)) c->r[15] = pc + 4 + (uint32_t)((int32_t)(int8_t)(op & 0xFF) << 1);
}
MEETS_IRAM static void th_b(MeetsCore *c, uint32_t pc, uint32_t op) { c->r[15] = pc + 4 + (uint32_t)((int32_t)(op << 21) >> 20); }                        /* B */
MEETS_IRAM static void th_none(MeetsCore *c, uint32_t pc, uint32_t op) { (void)op; c->r[15] = pc + 2; }                                                    /* BLX suffix (v5): undefined here */
MEETS_IRAM static void th_blpre(MeetsCore *c, uint32_t pc, uint32_t op)                /* BL prefix: with its suffix it is one 32-bit instruction (as QEMU/Unicorn execute it, so a slice or an IRQ never splits it) */
{
    c->r[15] = pc + 2;
    uint32_t base = pc + 4 + (uint32_t)((int32_t)(op << 21) >> 9), op2 = RD16(pc + 2);
    if ((op2 >> 11) == 31) { c->r[14] = (pc + 4) | 1; c->r[15] = base + ((op2 & 0x7FF) << 1); } else c->r[14] = base;
}
MEETS_IRAM static void th_blsuf(MeetsCore *c, uint32_t pc, uint32_t op) { uint32_t target = c->r[14] + ((op & 0x7FF) << 1); c->r[14] = (pc + 2) | 1; c->r[15] = target; }   /* BL suffix */
static const ThumbFn THUMB_FN[32] = {
    th_shift, th_shift, th_shift, th_addsub, th_movi, th_cmpi, th_addi, th_subi,
    th_hi_alu, th_ldrlit, th_regoff, th_regoff, th_str, th_ldr, th_strb, th_ldrb,
    th_strh, th_ldrh, th_strsp, th_ldrsp, th_addpc, th_addsp, th_misc, th_misc,
    th_ldmstm, th_ldmstm, th_bcond, th_bcond, th_b, th_none, th_blpre, th_blsuf,
};
MEETS_IRAM static void thumb_step(MeetsCore *c, uint32_t pc, uint32_t op) { THUMB_FN[op >> 11](c, pc, op); }

/* ---------------------------------------------------------------------------------------------------- ARM fast path (2026-11-22)
 * On the board one arm_step costs about 100 cycles even for an ADD: its decoding goes through two jump tables and several jumps. The forms
 * the On runs most (a count over a minute of On Magic play: loads and stores with an immediate offset, B / BL, data processing with an
 * immediate or an immediately shifted register, LDM / STM, BX; together about 85% of its ARM instructions) are done below by the same
 * statements as arm_step (the table below). */
static const uint8_t POP4[16] = {0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4};
/* ARM: the run loop sets r15 = pc + 4 and checks the condition (as arm_step does first), then calls the function for bits 27-20 (2026-11-22:
 * with bits 27-25 alone the data-processing function still went through the opcode one test at a time; the chip's counters showed 63 machine
 * instructions per ARM instruction). Data processing has a function for each opcode and S bit, made from arm_dp_k with both fixed, so the
 * compiler leaves only that opcode's statements (arm_step's). Anything these do not do goes to arm_step, which repeats the first two steps. */
typedef void (*ArmFn)(MeetsCore *c, uint32_t pc, uint32_t op);
static inline __attribute__((always_inline)) void arm_dp_k(MeetsCore *c, uint32_t pc, uint32_t op, const uint32_t opc, const uint32_t S, uint32_t a, uint32_t op2, uint32_t sc)
{
    const uint32_t rd = (op >> 12) & 15;
    if (opc >= 8 && opc <= 11) {                                           /* TST / TEQ / CMP / CMN (S is set: without it these are the misc forms) */
        if (opc == 10) sub_flags(c, a, op2, 1, 1);
        else if (opc == 11) add_flags(c, a, op2, 0, 1);
        else { const uint32_t res = opc == 8 ? (a & op2) : (a ^ op2); set_nz(c, res); c->cpsr = (c->cpsr & ~F_C) | (sc ? F_C : 0); }
        return;
    }
    if (rd == 15) {
        if (!S && opc == 13) { c->r[15] = op2 & ~3u; return; }            /* MOV pc, ... */
        arm_step(c, pc, op); return;
    }
    const uint32_t cf = (c->cpsr & F_C) ? 1 : 0;
    uint32_t res; int logical = 0;
    switch (opc) {
    case 0: res = a & op2; logical = 1; break;
    case 1: res = a ^ op2; logical = 1; break;
    case 2: res = sub_flags(c, a, op2, 1, S); break;
    case 3: res = sub_flags(c, op2, a, 1, S); break;
    case 4: res = add_flags(c, a, op2, 0, S); break;
    case 5: res = add_flags(c, a, op2, cf, S); break;
    case 6: res = sub_flags(c, a, op2, cf, S); break;
    case 7: res = sub_flags(c, op2, a, cf, S); break;
    case 12: res = a | op2; logical = 1; break;
    case 13: res = op2; logical = 1; break;
    case 14: res = a & ~op2; logical = 1; break;
    default: res = ~op2; logical = 1; break;
    }
    if (S && logical) { set_nz(c, res); c->cpsr = (c->cpsr & ~F_C) | (sc ? F_C : 0); }
    c->r[rd] = res;
}
#define ARM_DPI(opc, S, PLACE) PLACE static void arm_dpi_##opc##_##S(MeetsCore *c, uint32_t pc, uint32_t op) {                         \
    const uint32_t imm = op & 0xFF, rot = ((op >> 8) & 15) * 2, op2 = rot ? (imm >> rot) | (imm << (32 - rot)) : imm;               \
    const uint32_t sc = rot ? (op2 >> 31) : ((c->cpsr & F_C) ? 1 : 0), rn = (op >> 16) & 15;                                          \
    arm_dp_k(c, pc, op, opc, S, rn == 15 ? pc + 8 : c->r[rn], op2, sc); }
#define ARM_DPR(opc, S, PLACE) PLACE static void arm_dpr_##opc##_##S(MeetsCore *c, uint32_t pc, uint32_t op) {                         \
    if (op & 0x10) { arm_step(c, pc, op); return; }                     /* shift by a register, multiply, halfword transfers */         \
    const uint32_t pc8 = pc + 8, rm = op & 15, rn = (op >> 16) & 15; uint32_t sc;                                                     \
    const uint32_t op2 = shift_imm(c, rm == 15 ? pc8 : c->r[rm], (op >> 5) & 3, (op >> 7) & 31, &sc);                                 \
    arm_dp_k(c, pc, op, opc, S, rn == 15 ? pc8 : c->r[rn], op2, sc); }
ARM_DPR(0, 0, MEETS_IRAM) ARM_DPR(0, 1, MEETS_COLD) ARM_DPR(1, 0, MEETS_COLD) ARM_DPR(1, 1, MEETS_COLD) ARM_DPR(2, 0, MEETS_COLD) ARM_DPR(2, 1, MEETS_COLD) ARM_DPR(3, 0, MEETS_COLD) ARM_DPR(3, 1, MEETS_COLD) ARM_DPR(4, 0, MEETS_IRAM) ARM_DPR(4, 1, MEETS_COLD) ARM_DPR(5, 0, MEETS_COLD) ARM_DPR(5, 1, MEETS_COLD) ARM_DPR(6, 0, MEETS_IRAM) ARM_DPR(6, 1, MEETS_COLD) ARM_DPR(7, 0, MEETS_COLD) ARM_DPR(7, 1, MEETS_COLD)
ARM_DPR(8, 1, MEETS_COLD) ARM_DPR(9, 1, MEETS_COLD) ARM_DPR(10, 1, MEETS_COLD) ARM_DPR(11, 1, MEETS_COLD) ARM_DPR(12, 0, MEETS_COLD) ARM_DPR(12, 1, MEETS_COLD) ARM_DPR(13, 0, MEETS_IRAM) ARM_DPR(13, 1, MEETS_COLD) ARM_DPR(14, 0, MEETS_COLD) ARM_DPR(14, 1, MEETS_COLD) ARM_DPR(15, 0, MEETS_COLD) ARM_DPR(15, 1, MEETS_COLD)
ARM_DPI(0, 0, MEETS_IRAM) ARM_DPI(0, 1, MEETS_COLD) ARM_DPI(1, 0, MEETS_COLD) ARM_DPI(1, 1, MEETS_COLD) ARM_DPI(2, 0, MEETS_IRAM) ARM_DPI(2, 1, MEETS_IRAM) ARM_DPI(3, 0, MEETS_COLD) ARM_DPI(3, 1, MEETS_COLD) ARM_DPI(4, 0, MEETS_IRAM) ARM_DPI(4, 1, MEETS_COLD) ARM_DPI(5, 0, MEETS_COLD) ARM_DPI(5, 1, MEETS_COLD) ARM_DPI(6, 0, MEETS_COLD) ARM_DPI(6, 1, MEETS_COLD) ARM_DPI(7, 0, MEETS_COLD) ARM_DPI(7, 1, MEETS_COLD)
ARM_DPI(8, 1, MEETS_IRAM) ARM_DPI(9, 1, MEETS_COLD) ARM_DPI(10, 1, MEETS_IRAM) ARM_DPI(11, 1, MEETS_COLD) ARM_DPI(12, 0, MEETS_IRAM) ARM_DPI(12, 1, MEETS_COLD) ARM_DPI(13, 0, MEETS_IRAM) ARM_DPI(13, 1, MEETS_COLD) ARM_DPI(14, 0, MEETS_IRAM) ARM_DPI(14, 1, MEETS_COLD) ARM_DPI(15, 0, MEETS_COLD) ARM_DPI(15, 1, MEETS_COLD)
MEETS_IRAM static void arm_x12(MeetsCore *c, uint32_t pc, uint32_t op)                /* BX, else what arm_step does with it */
{
    if ((op & 0x0FFFFFF0) == 0x012FFF10) { branch_ex(c, c->r[op & 15]); return; }
    arm_step(c, pc, op);
}
/* LDR / STR with an immediate offset: one function for each of bits 24-20 (P U B W L), made from arm_ls_k with them fixed. */
static inline __attribute__((always_inline)) void arm_ls_k(MeetsCore *c, uint32_t pc, uint32_t op, const uint32_t P, const uint32_t U, const uint32_t B, const uint32_t W, const uint32_t L)
{
    const uint32_t pc8 = pc + 8;
    uint32_t rn = (op >> 16) & 15, rd = (op >> 12) & 15, off = op & 0xFFF;
    uint32_t base = rn == 15 ? pc8 : c->r[rn], addr = P ? (U ? base + off : base - off) : base;
    if (L) {
        uint32_t val = B ? RD8(addr) : RD32(addr);
        if (!P || W) c->r[rn] = P ? addr : (U ? base + off : base - off);
        if (rd == 15) branch_ex(c, val); else c->r[rd] = val;
    } else {
        uint32_t val = rd == 15 ? pc + 12 : c->r[rd];
        if (B) WR8(addr, val); else WR32(addr, val);
        if (!P || W) c->r[rn] = P ? addr : (U ? base + off : base - off);
    }
}
#define ARM_LS(P, U, B, W, L, PLACE) PLACE static void arm_ls_##P##U##B##W##L(MeetsCore *c, uint32_t pc, uint32_t op) { arm_ls_k(c, pc, op, P, U, B, W, L); }
ARM_LS(0, 0, 0, 0, 0, MEETS_COLD) ARM_LS(0, 0, 0, 0, 1, MEETS_COLD) ARM_LS(0, 0, 0, 1, 0, MEETS_COLD) ARM_LS(0, 0, 0, 1, 1, MEETS_COLD) ARM_LS(0, 0, 1, 0, 0, MEETS_COLD) ARM_LS(0, 0, 1, 0, 1, MEETS_COLD) ARM_LS(0, 0, 1, 1, 0, MEETS_COLD) ARM_LS(0, 0, 1, 1, 1, MEETS_COLD) ARM_LS(0, 1, 0, 0, 0, MEETS_COLD) ARM_LS(0, 1, 0, 0, 1, MEETS_COLD) ARM_LS(0, 1, 0, 1, 0, MEETS_COLD) ARM_LS(0, 1, 0, 1, 1, MEETS_COLD) ARM_LS(0, 1, 1, 0, 0, MEETS_COLD) ARM_LS(0, 1, 1, 0, 1, MEETS_COLD) ARM_LS(0, 1, 1, 1, 0, MEETS_COLD) ARM_LS(0, 1, 1, 1, 1, MEETS_COLD)
ARM_LS(1, 0, 0, 0, 0, MEETS_COLD) ARM_LS(1, 0, 0, 0, 1, MEETS_COLD) ARM_LS(1, 0, 0, 1, 0, MEETS_COLD) ARM_LS(1, 0, 0, 1, 1, MEETS_COLD) ARM_LS(1, 0, 1, 0, 0, MEETS_COLD) ARM_LS(1, 0, 1, 0, 1, MEETS_COLD) ARM_LS(1, 0, 1, 1, 0, MEETS_COLD) ARM_LS(1, 0, 1, 1, 1, MEETS_COLD) ARM_LS(1, 1, 0, 0, 0, MEETS_IRAM) ARM_LS(1, 1, 0, 0, 1, MEETS_IRAM) ARM_LS(1, 1, 0, 1, 0, MEETS_COLD) ARM_LS(1, 1, 0, 1, 1, MEETS_COLD) ARM_LS(1, 1, 1, 0, 0, MEETS_IRAM) ARM_LS(1, 1, 1, 0, 1, MEETS_IRAM) ARM_LS(1, 1, 1, 1, 0, MEETS_COLD) ARM_LS(1, 1, 1, 1, 1, MEETS_COLD)
MEETS_IRAM static void arm_c4(MeetsCore *c, uint32_t pc, uint32_t op)                  /* LDM / STM without the user-bank (S) form */
{
    if (op & (1u << 22)) { arm_step(c, pc, op); return; }
    uint32_t rn = (op >> 16) & 15, list = op & 0xFFFF, P = op & (1u << 24), U = op & (1u << 23), W = op & (1u << 21), L = op & (1u << 20);
    uint32_t n = POP4[list & 15] + POP4[(list >> 4) & 15] + POP4[(list >> 8) & 15] + POP4[list >> 12];
    uint32_t base = c->r[rn], addr = U ? (P ? base + 4 : base) : (P ? base - 4 * n : base - 4 * n + 4), newbase = U ? base + 4 * n : base - 4 * n;
    int first = 1, ldpc = 0; uint32_t pcval = 0;
    for (uint32_t bits = list; bits; bits &= bits - 1) {
        const uint32_t i = (uint32_t)__builtin_ctz(bits);
        if (L) { uint32_t v = RD32(addr); if (i == 15) { ldpc = 1; pcval = v; } else c->r[i] = v; }
        else { uint32_t v = c->r[i]; if (i == 15) v = pc + 12; if (i == rn && !first && W) v = newbase; WR32(addr, v); }
        addr += 4; first = 0;
    }
    if (W && !(L && (list & (1u << rn)))) c->r[rn] = newbase;
    if (ldpc) branch_ex(c, pcval);
}
MEETS_IRAM static void arm_c5(MeetsCore *c, uint32_t pc, uint32_t op)                  /* B / BL */
{
    int32_t off = (int32_t)(op << 8) >> 6;
    if (op & (1u << 24)) c->r[14] = pc + 4;
    c->r[15] = pc + 8 + (uint32_t)off;
}
static const ArmFn ARM_FN[256] = {                                    /* by bits 27-20 */
    arm_dpr_0_0, arm_dpr_0_1, arm_dpr_1_0, arm_dpr_1_1, arm_dpr_2_0, arm_dpr_2_1, arm_dpr_3_0, arm_dpr_3_1,
    arm_dpr_4_0, arm_dpr_4_1, arm_dpr_5_0, arm_dpr_5_1, arm_dpr_6_0, arm_dpr_6_1, arm_dpr_7_0, arm_dpr_7_1,
    arm_step, arm_dpr_8_1, arm_x12, arm_dpr_9_1, arm_step, arm_dpr_10_1, arm_step, arm_dpr_11_1,
    arm_dpr_12_0, arm_dpr_12_1, arm_dpr_13_0, arm_dpr_13_1, arm_dpr_14_0, arm_dpr_14_1, arm_dpr_15_0, arm_dpr_15_1,
    arm_dpi_0_0, arm_dpi_0_1, arm_dpi_1_0, arm_dpi_1_1, arm_dpi_2_0, arm_dpi_2_1, arm_dpi_3_0, arm_dpi_3_1,
    arm_dpi_4_0, arm_dpi_4_1, arm_dpi_5_0, arm_dpi_5_1, arm_dpi_6_0, arm_dpi_6_1, arm_dpi_7_0, arm_dpi_7_1,
    arm_step, arm_dpi_8_1, arm_step, arm_dpi_9_1, arm_step, arm_dpi_10_1, arm_step, arm_dpi_11_1,
    arm_dpi_12_0, arm_dpi_12_1, arm_dpi_13_0, arm_dpi_13_1, arm_dpi_14_0, arm_dpi_14_1, arm_dpi_15_0, arm_dpi_15_1,
    arm_ls_00000, arm_ls_00001, arm_ls_00010, arm_ls_00011, arm_ls_00100, arm_ls_00101, arm_ls_00110, arm_ls_00111,
    arm_ls_01000, arm_ls_01001, arm_ls_01010, arm_ls_01011, arm_ls_01100, arm_ls_01101, arm_ls_01110, arm_ls_01111,
    arm_ls_10000, arm_ls_10001, arm_ls_10010, arm_ls_10011, arm_ls_10100, arm_ls_10101, arm_ls_10110, arm_ls_10111,
    arm_ls_11000, arm_ls_11001, arm_ls_11010, arm_ls_11011, arm_ls_11100, arm_ls_11101, arm_ls_11110, arm_ls_11111,
    arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step,
    arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step,
    arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step,
    arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step,
    arm_c4, arm_c4, arm_c4, arm_c4, arm_c4, arm_c4, arm_c4, arm_c4,
    arm_c4, arm_c4, arm_c4, arm_c4, arm_c4, arm_c4, arm_c4, arm_c4,
    arm_c4, arm_c4, arm_c4, arm_c4, arm_c4, arm_c4, arm_c4, arm_c4,
    arm_c4, arm_c4, arm_c4, arm_c4, arm_c4, arm_c4, arm_c4, arm_c4,
    arm_c5, arm_c5, arm_c5, arm_c5, arm_c5, arm_c5, arm_c5, arm_c5,
    arm_c5, arm_c5, arm_c5, arm_c5, arm_c5, arm_c5, arm_c5, arm_c5,
    arm_c5, arm_c5, arm_c5, arm_c5, arm_c5, arm_c5, arm_c5, arm_c5,
    arm_c5, arm_c5, arm_c5, arm_c5, arm_c5, arm_c5, arm_c5, arm_c5,
    arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step,
    arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step,
    arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step,
    arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step,
    arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step,
    arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step,
    arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step,
    arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step, arm_step,
};
/* One ARM instruction as the run loops do it. */
static inline __attribute__((always_inline)) void arm_exec(MeetsCore *c, uint32_t pc, uint32_t op)
{
    c->r[15] = pc + 4;
    const uint32_t cond = op >> 28;
    if (cond == 14 || cond_ok(c->cpsr, cond)) ARM_FN[(op >> 20) & 0xFF](c, pc, op);
}

/* ---------------------------------------------------------------------------------------------------- native versions of hot firmware functions */
/* Between them about 97% of where a busy tick ran out of instructions. Each is a leaf function: only r0 (and, for the scan, its two results) matters to the caller. */
/* Where they are, and the ID table the last two read, come from the code search (meets_fw.c): any build whose code is the same. */
enum { NATIVE_SCAN, NATIVE_SAME_ID, NATIVE_BIT };
#ifdef MEETS_NAT_LOG
uint32_t meets_nat_log[8192][5];                                               /* PC test: kind, real cost, palette steps, bytes looked at, rows */
uint32_t meets_nat_log_n;
uint32_t meets_nat_log_kinds = 7;                                               /* which kinds are logged (a bit each) */
#endif

/* The firmware's three timer waits: each spins until the tick's interrupt handler sets its bit in a flags byte. Interrupts only arrive at
 * the start of a tick, so with the bit clear nothing can change before the next one, and the rest of the tick is not run.
 * They are the same code in every build, at another address and with the flags byte elsewhere in SRAM (the On Magic's were the only
 * ones known until 2026-11-19, so every other build span through them at full cost):
 *     ldr r1,=flags ; movs r2,#bit ; mov r8,r8 ; ldrb r3,[r1] ; tst r2,r3 ; beq (the mov)
 * three times, 0x24 bytes apart, for the bits 01, 04 and 20. Found here by that code; a fourth loop like them elsewhere is left alone. */
static const uint8_t NATIVE_WAIT_BITS[3] = {0x01u, 0x04u, 0x20u};
#define NATIVE_WAIT_SPACING 0x24u
static void native_find_waits(MeetsCore *c)
{
    static const uint8_t body[8] = {0xc0, 0x46, 0x0b, 0x78, 0x1a, 0x42, 0xfb, 0xd0};   /* from the mov to the beq */
    c->wait_found = 0;
    for (uint32_t blk = 0; blk < 0x300000u && !c->wait_found; blk += MEETS_GRAN_SIZE) {
        const uint8_t *m = c->rom[blk >> MEETS_GRAN_SHIFT];
        if (!m || m == c->rom_ff) continue;
        for (uint32_t o = 4; o + 2 * NATIVE_WAIT_SPACING + 8 <= MEETS_GRAN_SIZE; o += 2) {
            if (m[o] != body[0] || m[o + 1] != body[1]) continue;
            uint32_t flags = 0; int k;
            for (k = 0; k < 3; k++) {
                const uint8_t *w = m + o + NATIVE_WAIT_SPACING * (uint32_t)k;
                if (memcmp(w, body, 8) || w[-1] != 0x22 || w[-2] != NATIVE_WAIT_BITS[k] || w[-3] != 0x49) break;
                const uint32_t at = blk + o + NATIVE_WAIT_SPACING * (uint32_t)k - 4, lit = ((at + 4) & ~3u) + 4u * w[-4];
                const uint32_t v = (uint32_t)rom_rd8(c, lit) | (uint32_t)rom_rd8(c, lit + 1) << 8 | (uint32_t)rom_rd8(c, lit + 2) << 16 | (uint32_t)rom_rd8(c, lit + 3) << 24;
                if (k && v != flags) break;
                flags = v;
            }
            if (k < 3 || flags - MEETS_SRAM_BASE >= MEETS_SRAM_SIZE) continue;
            for (k = 0; k < 3; k++) c->wait_pc[k] = MEETS_ROM_BASE + blk + o + NATIVE_WAIT_SPACING * (uint32_t)k;
            c->wait_flags = flags; c->wait_found = 1;
            break;
        }
    }
}

/* The third timer's part of the tick interrupt, the same code in every build:
 *     ldr r3,=count ; ldrh r3,[r3] ; cmp r3,#0 ; beq (stopped) ; ldr r2,=sub ; ldrh r2,[r2] ; cmp r2,#99 ; bls (not yet) ;
 *     cmp r3,#100 ; bls (runs out: count = 0, flags |= 20) ; subs r3,#100 ; ...        and sub = 0 again
 * `sub` counts ticks and is held at 0 while the timer is stopped. Found here by the code from the first cmp of the second line back. */
static void native_find_slow_timer(MeetsCore *c)
{
    c->slow_timer_found = 0;
    for (uint32_t blk = 0; blk < 0x300000u && !c->slow_timer_found; blk += MEETS_GRAN_SIZE) {
        const uint8_t *m = c->rom[blk >> MEETS_GRAN_SHIFT];
        if (!m || m == c->rom_ff) continue;
        for (uint32_t o = 12; o + 10 <= MEETS_GRAN_SIZE; o += 2) {
            const uint8_t *w = m + o;
            if (w[0] != 0x63 || w[1] != 0x2a || w[3] != 0xd9 || w[4] != 0x64 || w[5] != 0x2b || w[7] != 0xd9 || w[8] != 0x64 || w[9] != 0x3b) continue;
            if (w[-1] != 0x88 || w[-2] != 0x12 || w[-3] != 0x4a || w[-5] != 0xd0 || w[-7] != 0x2b || w[-8] != 0x00 || w[-9] != 0x88 || w[-10] != 0x1b || w[-11] != 0x4b) continue;
            uint32_t v[2];
            for (int k = 0; k < 2; k++) {
                const uint32_t at = blk + o - (k ? 4u : 12u), lit = ((at + 4) & ~3u) + 4u * w[k ? -4 : -12];
                v[k] = (uint32_t)rom_rd8(c, lit) | (uint32_t)rom_rd8(c, lit + 1) << 8 | (uint32_t)rom_rd8(c, lit + 2) << 16 | (uint32_t)rom_rd8(c, lit + 3) << 24;
            }
            if (v[0] - MEETS_SRAM_BASE >= MEETS_SRAM_SIZE - 1 || v[1] - MEETS_SRAM_BASE >= MEETS_SRAM_SIZE - 1) continue;
            c->slow_timer_count = v[0]; c->slow_timer_sub = v[1]; c->slow_timer_found = 1;
            break;
        }
    }
}
uint32_t meets_slow_timer(MeetsCore *c)
{
    if (!c->slow_timer_found) return 0;
    const uint8_t *p = c->sram + (c->slow_timer_count - MEETS_SRAM_BASE);
    return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}
void meets_slow_timer_expire(MeetsCore *c)
{
    if (!meets_slow_timer(c)) return;                                          /* stopped: nothing waits for it */
    uint8_t *p = c->sram + (c->slow_timer_count - MEETS_SRAM_BASE), *s = c->sram + (c->slow_timer_sub - MEETS_SRAM_BASE);
    p[0] = 1; p[1] = 0;                                                        /* the interrupt code's own way out: sub above 99 and count not above 100 */
    s[0] = 100; s[1] = 0;
}

/* Finds the palette entry (key0, key1) of an image, then the first pixel in it with that colour. x and y come back flipped if the flags say so. */
MEETS_IRAM static int native_scan(MeetsCore *c, uint32_t img, uint32_t key0, uint32_t key1, uint32_t flags, uint32_t *xo, uint32_t *yo)
{
    /* `cost` counts the instructions the firmware's own code takes on the same path (its disassembly: 17 to set up, 10 per palette entry
     * whose first byte differs and 13 where only the second does, 6 for the one that matches, 15 per byte of a row plus 12 per row, ...) */
    uint32_t n = RD8(img + 2), colour = 0, i, cost = 17 + (n ? 4 : 2);
    for (i = 0; i < n; i++) {
        if (RD8(img + 6 + 2 * i) == key0 && RD8(img + 7 + 2 * i) == key1) { cost += 6; break; }
        cost += RD8(img + 6 + 2 * i) == key0 ? 13 : 10;
        colour = (colour + 1) & 0xFF;
    }
    uint32_t h = RD8(img + 1), w = RD8(img) >> 1;
    cost += 5;
    if (!h) { c->nat_feat[0] = cost + 2 + 9; return 0; }
    cost += 10;
    for (uint32_t y = 0; y < h; y++) {
        uint32_t p = img + 6 + 2 * n + y * w;
        for (uint32_t k = 0; k < w; k++) {
            uint32_t b = RD8(p + k), x;
            if ((b & 15) == colour) { x = k * 2; cost += k ? 14 + 15 * (k - 1) + 12 + 3 : 10 + 4; }
            else if ((b >> 4) == colour) { x = k * 2 + 1; cost += k ? 14 + 15 * (k - 1) + 15 + 5 : 13 + 2 + 5; }
            else continue;
            *yo = (flags & 0x20) ? (h - 1 - y) & 0xFFFF : y;
            *xo = (flags & 0x10) ? (RD8(img) - x) & 0xFFFF : x;
            c->nat_feat[0] = cost + 3 + ((flags & 0x20) ? 6 : 4) + 3 + ((flags & 0x10) ? 6 : 4) + 9;
            return 1;
        }
        cost += w ? 15 * w + 12 : 10;
    }
    c->nat_feat[0] = cost + 1 + 9;
    return 0;
}
MEETS_IRAM static uint32_t native_same_id(MeetsCore *c, uint32_t p)
{
    for (uint32_t i = 0; i < 4; i++) if (RD8(p + i) != RD8(c->fw->nat_id + i)) { c->nat_feat[0] = i; return 1; }
    c->nat_feat[0] = 4;
    return 0;
}
MEETS_IRAM static uint32_t native_bit(MeetsCore *c, uint32_t i)
{
    c->nat_feat[0] = i > 0x1D;
    return i > 0x1D ? 0 : (RD8(c->fw->nat_id + i / 8) >> (i & 7)) & 1;
}
/* ---- saving: the driver takes dozens of register accesses per byte with interrupts off, about 1.9 s of frozen game per save here. Erasing stays emulated. ---- */
#define NATIVE_IMAGE_SRAM  0xF8000018u                                         /* the code copied to SRAM at boot, and where it comes from in the flash */
#define NATIVE_IMAGE_FLASH 0x001E41C4u
#define NATIVE_FLASH_WRITE 0xF8003180u
#define NATIVE_SAVE_LOOP   0xF80047E0u
#define NATIVE_SAVE_DONE   0xF8004800u
#define NATIVE_SAVE_FAIL   0xF8004818u
#define SAVE_ALLOWED(a) (((a) & 0xDFFFFFFFu) + 0xFFA90000u <= 0x0028FFFFu)     /* the firmware's own check, in write_halfword */
static const struct { uint32_t va, bytes, hash; } NATIVE_SAVE_CODE[2] = { {NATIVE_FLASH_WRITE, 348u, 0x727D08EBu}, {0xF8004742u, 226u, 0xFC8C98FEu} };
enum { FLASH_WRITE, FLASH_SAVE_LOOP };

MEETS_IRAM static int native_save_code_in_sram(MeetsCore *c)
{
    for (int k = 0; k < 2; k++)
        for (uint32_t i = 0; i < NATIVE_SAVE_CODE[k].bytes; i++)
            if (c->sram[NATIVE_SAVE_CODE[k].va - MEETS_SRAM_BASE + i] != rom_rd8(c, NATIVE_SAVE_CODE[k].va - NATIVE_IMAGE_SRAM + NATIVE_IMAGE_FLASH + i)) return 0;
    return 1;
}
MEETS_IRAM static uint32_t native_flash_hash(MeetsCore *c, uint32_t off, uint32_t src, uint32_t n, int with_src)
{
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) h = (h ^ (rom_rd8(c, off + i) & (with_src ? RD8(src + i) : 0xFFu))) * 16777619u;
    return h;
}
MEETS_IRAM static void native_flash_program(MeetsCore *c, uint32_t off, uint32_t src, uint32_t n)      /* NOR: bits only go from 1 to 0 */
{
    for (uint32_t i = 0; i < n; i++) { int oom = 0; uint8_t *p = meets_rom_wptr(c, off + i, &oom); if (p) *p &= RD8(src + i); }
    c->flash_bytes += n;
}
MEETS_IRAM static void native_verify_flash(MeetsCore *c, int good)
{
    if (good && native_flash_hash(c, c->fv_off, 0, c->fv_n, 0) == c->fv_hash) c->flash_ok++; else c->flash_bad++;
    c->fv_ret = 0;
}
/* 1 = the job is done and the program counter moved on */
MEETS_IRAM static int native_flash_hook(MeetsCore *c, uint32_t pc)
{
    if (c->fv_ret) {
        if (pc == c->fv_ret && c->r[13] == c->fv_sp) {
            if (c->fv_kind == FLASH_WRITE) native_verify_flash(c, c->r[0] == 0);
            else native_verify_flash(c, c->r[0] == 0 && c->r[4] == c->fv_dst + c->fv_n && c->r[5] == c->fv_count && c->r[6] == 0 && c->r[7] == c->fv_src - c->fv_dst);
        }
        else if (pc == NATIVE_SAVE_FAIL && c->fv_kind == FLASH_SAVE_LOOP) native_verify_flash(c, 0);   /* the firmware refused what the native version would have written */
    }
    if (!c->flash_mode || c->fv_ret) return 0;
    uint32_t dst, src, n; int kind;
    if (pc == NATIVE_FLASH_WRITE && !(c->cpsr & F_T)) { kind = FLASH_WRITE; dst = c->r[0]; src = c->r[1]; n = c->r[2]; }
    else if (pc == NATIVE_SAVE_LOOP && (c->cpsr & F_T)) {
        kind = FLASH_SAVE_LOOP; dst = c->r[8]; src = c->r[11]; n = 2 * c->r[9];
        if (!n || (dst & 1) || !SAVE_ALLOWED(dst) || !SAVE_ALLOWED(dst + n - 2)) return 0;     /* let the firmware do (and reject) it */
    }
    else return 0;
    uint32_t off = dst & 0xFFFFFFu;
    if (off >= MEETS_ROM_SIZE || n > MEETS_ROM_SIZE - off || !native_save_code_in_sram(c)) return 0;
    c->flash_calls[kind]++;
    if (c->flash_mode == 2) {                                                  /* verify: note what should be there afterwards, let the real code run */
        c->fv_kind = kind; c->fv_off = off; c->fv_n = n; c->fv_src = src; c->fv_dst = dst; c->fv_count = n / 2; c->fv_sp = c->r[13];
        c->fv_hash = native_flash_hash(c, off, src, n, 1);
        c->fv_ret = kind == FLASH_WRITE ? c->r[14] & ~1u : NATIVE_SAVE_DONE;
        c->hookmask[MEETS_HOOK_IX(c->fv_ret)] = 1;
        return 0;
    }
    if (n) native_flash_program(c, off, src, n);
    c->hle_cost = kind == FLASH_WRITE ? 1000u + 50u * n : (n / 2) * 1133u;    /* what flash_write_hle counts per write, and per halfword the loop's own 33 */
    c->r[0] = 0;
    if (kind == FLASH_WRITE) {
        uint32_t lr = c->r[14];
        if (lr & 1) { c->cpsr |= F_T; c->r[15] = lr & ~1u; } else { c->cpsr &= ~F_T; c->r[15] = lr & ~3u; }
    } else {
        c->r[4] = dst + n; c->r[5] = n / 2; c->r[6] = 0; c->r[7] = src - dst;
        c->r[15] = NATIVE_SAVE_DONE;
    }
    return 1;
}

/* The real function's instructions for the call native_answer just did (nat_feat): what the CPU would have spent on it. */
/* Counted from the firmware's code, path by path, and checked against the real code in verify mode on all 11 builds (the Japanese builds
 * build the ID table's offset with two instructions where the English ones load it: one more each). */
MEETS_IRAM static uint32_t native_cost(MeetsCore *c, int kind)
{
    const uint32_t jp = c->fw->nat_jp, f0 = c->nat_feat[0];
    if (kind == NATIVE_SAME_ID) return f0 == 0 ? 12 + jp : f0 >= 4 ? 43 + jp : 11 + 10 * f0 + jp;    /* f0: the first byte that differs */
    if (kind == NATIVE_BIT) return f0 ? 8 : 23 + jp;                                                  /* f0: past the table's 30 bits */
    return f0;                                                                                        /* the scan counted its own path */
}

/* What the function will return, and what it will write (*writes = 2: x to out[0], y to out[1]) */
MEETS_IRAM static uint32_t native_answer(MeetsCore *c, int kind, uint32_t *out, uint32_t *val, int *writes)
{
    uint32_t r;
    *writes = 0;
    if (kind == NATIVE_SCAN) {
        uint32_t sp = c->r[13];
        r = (uint32_t)native_scan(c, c->r[3], RD8(sp), RD8(sp + 4), c->r[2], &val[0], &val[1]);
        out[0] = c->r[0]; out[1] = c->r[1]; if (r) *writes = 2;
    } else r = kind == NATIVE_SAME_ID ? native_same_id(c, c->r[0]) : native_bit(c, c->r[0]);
    return r;
}
/* The hook bits of the native versions found (set_hooks clears the mask when the code search fills in more addresses) */
static void native_marks(MeetsCore *c)
{
    const uint32_t sites[3] = {c->fw->nat_scan, c->fw->nat_same_id, c->fw->nat_bit};
    if (c->native_found) for (int k = 0; k < 3; k++) if (sites[k]) c->hookmask[MEETS_HOOK_IX(sites[k])] = 1;
    if (c->wait_found) for (int k = 0; k < 3; k++) c->hookmask[MEETS_HOOK_IX(c->wait_pc[k])] = 1;
    if (c->flash_found) { c->hookmask[MEETS_HOOK_IX(NATIVE_FLASH_WRITE)] = 1; c->hookmask[MEETS_HOOK_IX(NATIVE_SAVE_LOOP)] = 1; c->hookmask[MEETS_HOOK_IX(NATIVE_SAVE_DONE)] = 1; c->hookmask[MEETS_HOOK_IX(NATIVE_SAVE_FAIL)] = 1; }
}
static void native_find(MeetsCore *c)
{
    c->native_found = c->fw->nat_scan || c->fw->nat_same_id;
    c->native = c->native_found;
    uint32_t h;
    if (!c->fw_found.nat_scanned) {                                            /* once per loaded build, as the other searches. They ran at every reset, so at
                                                                                * every wake-up: 0.3 s at the slow clock in which the first tick stood still,
                                                                                * before the toy had started (and from 23 November the loop dropped that time) */
        native_find_waits(c);
        native_find_slow_timer(c);
        c->fw_found.nat_scanned = 1;
    }
    c->flash_found = c->fw != NULL;
    for (int k = 0; k < 2; k++) {
        h = 2166136261u;
        for (uint32_t i = 0; i < NATIVE_SAVE_CODE[k].bytes; i++) h = (h ^ rom_rd8(c, NATIVE_SAVE_CODE[k].va - NATIVE_IMAGE_SRAM + NATIVE_IMAGE_FLASH + i)) * 16777619u;
        if (h != NATIVE_SAVE_CODE[k].hash) c->flash_found = 0;
    }
    c->flash_mode = 0; c->fv_ret = 0;                                          /* off unless asked for (serial E): flash_write_hle does every build's saves at the real pace */
    native_marks(c);
}

/* ---------------------------------------------------------------------------------------------------- driver */
static void set_hooks(MeetsCore *c)
{
    const MeetsFw *f = c->fw; const uint32_t sites[] = {f->fill_g, f->fill_pal, f->fill_b, f->gate_main, f->gate_wait, f->gate_tick, f->flash_write, f->countdown,
                                                        f->lp_lcd, f->lp_fill, f->lp_wait, f->lp_delay ? f->lp_delay + 0x1Cu : 0, f->lp_delay ? f->lp_delay + 0x40u : 0,
                                                        f->lp_save_ff, f->lp_save_copy, f->lp_save_hw, f->lp_cmp[0], f->lp_cmp[1], f->lp_blank,
                                                        f->lp_settle[0], f->lp_settle[1], f->lp_settle[2], f->lp_settle[3]};
    memset(c->hookmask, 0, sizeof c->hookmask);
    for (unsigned i = 0; i < sizeof sites / sizeof sites[0]; i++) if (sites[i]) c->hookmask[MEETS_HOOK_IX(sites[i])] = 1;
    native_marks(c);
    c->fw_supported = f->fill_g && f->gate_main && f->gate_wait && f->gate_tick && f->flash_write;
}
uint32_t meets_picture_addr(MeetsCore *c)
{
    const uint32_t a = mm_w(c, 0xD050033Cu);                                  /* the LCD transfer's source (0 during the panel's start-up writes) */
    return a - MEETS_SRAM_BASE <= MEETS_SRAM_SIZE - 128u * 128u * 2u ? a : 0;
}
void meets_reset(MeetsCore *c)
{
    memset(c->r, 0, sizeof c->r); memset(c->spsr, 0, sizeof c->spsr); memset(c->r13b, 0, sizeof c->r13b); memset(c->r14b, 0, sizeof c->r14b);
    memset(c->r8_12_fiq, 0, sizeof c->r8_12_fiq); memset(c->r8_12_usr, 0, sizeof c->r8_12_usr);
    c->cpsr = 0x400001D3u; c->r[15] = 0x20000048u; c->instr = 0; c->stop = 0;
    memset(c->tmr, 0, sizeof c->tmr); c->tmr_ctr = 0; c->pend_n = 0; c->keys = 0; c->irq_n = 0;   /* (tick_n runs on: the host's key and sound timings count in it across the toy's cold starts) */
    c->spi_cs = 0; c->spi_cmd = -1; c->spi_wel = 0; c->spi_ext = 0; c->spi_pending = 0;
    c->tone_on = 0; c->idle_count = 0; c->fix_done = 0; c->inval = 1; c->win_len = 0;
    c->time_st = 0; c->time_step = 0; c->time_keys = 0; c->time_next = 0;
    c->rtc_ms = 0; c->rtc_pend = 0; c->rtc_irq = 0;                             /* rtc_sec runs on, as the real clock does across a reset */
    c->adc_due = 0; c->cpu_mhz = 0;                                            /* (the register pages are cleared below: the clock is the reset's own) */
    c->fw = &c->fw_found;
    if (!c->fw_found.flash_scanned) meets_fw_scan_flash(c);                   /* once per loaded build (a wake from sleep resets too) */
    set_hooks(c);
    native_find(c);
    if (c->ch2_div < 1) c->ch2_div = 1; c->ch2_cnt = 0;
    for (int i = 0; i < c->mm_n; i++) memset(c->mm[i], 0, 4096);
    memset(c->low, 0, sizeof c->low);
    for (int i = 0; i < 0x100; i++) c->low[i] = rom_rd8(c, 0x0C + i);                  /* the vector table, as the harness copies it to address 0 */
}


/* The flash driver's write(address, buffer, length) (f8003180 in v058), done natively. Interpreted, every write is a chain of SPI
 * transactions (a 32-byte controller setup copied a byte at a time, the controller configured and polled per transaction), and the
 * On's saves call it two bytes at a time: a save took minutes on the ESP32. The result is the same as the chip's: bytes are ANDed
 * into the flash (a write can only clear bits), the function returns 0. Its first instructions are checked, so a build whose table
 * row points somewhere else runs the original code. */
static const uint32_t FLASH_WRITE_HEAD[4] = {0xE92D47F0u, 0xE1A07000u, 0xE1A08001u, 0xE20040FFu};   /* push {r4-sl,lr}; mov r7,r0; mov r8,r1; and r4,r0,#0xff */
static inline void flash_and_byte(MeetsCore *c, uint32_t addr, uint8_t b)      /* one byte into the flash image, as the chip takes it (bits only go to 0) */
{
    const uint32_t a = addr & (MEETS_ROM_SIZE - 1);
    if (b == 0xFF && rom_blank(c, a)) return;
    int oom = 0; uint8_t *p = meets_rom_wptr(c, a, &oom);
    if (p) *p &= b;
}
static int flash_hle_ready(MeetsCore *c)                                      /* flash_write_hle would take a call of the flash driver's write now */
{
#ifdef MEETS_NO_FLASH_HLE
    return 0;
#else
    const uint32_t a = c->fw->flash_write;
    return a && a - MEETS_SRAM_BASE < MEETS_SRAM_SIZE - 16 && !memcmp(c->sram + (a - MEETS_SRAM_BASE), FLASH_WRITE_HEAD, sizeof FLASH_WRITE_HEAD);
#endif
}
static int flash_write_hle(MeetsCore *c)
{
    const uint32_t pc = c->r[15];
#ifdef MEETS_NO_FLASH_HLE
    return 0;
#endif
    if (pc - MEETS_SRAM_BASE >= MEETS_SRAM_SIZE - 16 || memcmp(c->sram + (pc - MEETS_SRAM_BASE), FLASH_WRITE_HEAD, sizeof FLASH_WRITE_HEAD)) return 0;
    const uint32_t addr = c->r[0], buf = c->r[1], len = c->r[2];
    if (len > 0x10000) return 0;
    for (uint32_t i = 0; i < len; i++) flash_and_byte(c, addr + i, (uint8_t)rd_(c, buf + i, 1));
    c->flash_writes++;
    c->hle_cost = 1000u + 50u * len;                                          /* about what the real chip needed: emulated time keeps its pace */
    c->r[0] = 0;
    const uint32_t lr = c->r[14];
    if (lr & 1) { c->cpsr |= F_T; c->r[15] = lr & ~1u; } else { c->cpsr &= ~F_T; c->r[15] = lr & ~3u; }
    return 1;
}
/* Work done natively is counted in the instructions the toy would have run for it, and the toy runs c->ipt of them in a tick. A host
 * that only gives a tick `run_cap` instructions (the board: about 1,400 of the toy's 22,000) must not take that work out of them one for
 * one: a 256-byte flash write (13,800 instructions, 0.6 of a tick on the toy) took ten ticks, all with interrupts off, so every save
 * stood the game and its sound still about 16 times longer than on the toy (2026-11-19). It takes the same share of the tick as on the toy. */
/* The toy's instructions in a tick at the clock it runs at now (see MeetsCore.clock_model): ipt at 24 MHz, four times that at 96 */
/* What the native renderer's work costs the toy, in its instructions: per pixel and per pass of the compositor's loops. 350 and 18 came
 * from the toy's redraw times; a video of a real toy's surfing result (1 December 2026) shows its screens lasting longer than that
 * gave: 2581, 5321, 3374 and 2093 ticks between the result's sounds, against 1760, 4512, 3176 and 1512. These screens draw one
 * animation frame per 500-tick countdown and spend most of their ticks paying for it, so a frame with time to spare hides a cost
 * that is too low and a frame without it gets shorter. One factor of 1.55 brings all four within 200 ticks (2384, 5368, 3264,
 * 2072), and the win tune's first melody then ends before the next screen starts the second, as on the toy. */
#define MEETS_DRAW_PIXEL 543u
#define MEETS_DRAW_PASS  28u
static inline uint32_t ipt_now(const MeetsCore *c) { return c->clock_model && c->cpu_mhz && c->ipt ? (uint32_t)((uint64_t)c->ipt * c->cpu_mhz / 24u) : c->ipt; }
#define NAT_SHARE(cost) ((c->ipt && c->run_cap && c->run_cap < ipt_now(c)) ? (uint32_t)(((uint64_t)(cost) * c->run_cap + ipt_now(c) - 1) / ipt_now(c)) : (uint32_t)(cost))

/* ---- plain loops at the toy's pace (meets_fw.c find_loops) ----
 * The program counter is at the head of one of the plain loops, whose passes change nothing but a counter and the memory the loop is
 * there to fill, copy or write (the save's loops: the flash image, as flash_write_hle writes it). As many whole passes as the toy would run in what is left of this tick are done at once: the counter moves on, the toy's
 * instructions for them are counted (NAT_SHARE: the same share of the tick as on the toy), and the interpreter carries on from the same
 * place, always with the last pass left to it. Passes are only skipped from the state every pass leaves behind (checked each time), so the
 * registers, flags and memory afterwards are the ones the interpreter would have reached; at the toy's own speed (22,000 a tick) a run
 * with and without this is the same tick for tick. `room`: what is left of the tick. Returns what to count, 0 = nothing done. */
enum { LOOP_LCD, LOOP_FILL, LOOP_DELAY, LOOP_WAIT, LOOP_SAVE_FF, LOOP_SAVE_COPY, LOOP_SAVE_HW, LOOP_CMP, LOOP_BLANK, LOOP_SETTLE, LOOP_DELAY2 };
static inline int plain_memory(uint32_t a) { return !((a >> 28) == 0xC || (a >> 28) == 0xD || a >= 0xFF000000u); }   /* not a register: reading it does nothing */
MEETS_COLD static uint32_t native_loop(MeetsCore *c, uint32_t pc, uint32_t room)
{
    const MeetsFw *f = c->fw;
    const int thumb = (c->cpsr & F_T) != 0; const uint32_t nzcv = c->cpsr >> 28;
    const uint64_t fit = (c->ipt && c->run_cap && c->run_cap < ipt_now(c)) ? (uint64_t)room * ipt_now(c) / c->run_cap : room;   /* the toy's instructions that still fit */
    uint32_t left, per, k; int kind;
    if (pc == f->lp_lcd && f->lp_lcd && !thumb) {                             /* mov r0,r6; mov lr,pc; bx r5; (again); subs r4,#1; bne: 2 x (3 + 13) + 2 */
        const uint32_t ctl = mm_w(c, 0xD0500140u);
        if (c->r[6] || c->r[0] || c->r[5] != f->lp_lcd_fn || c->r[2] != 0xD0500000u || c->r[14] != pc + 0x18 || nzcv != 2
            || c->r[3] != ctl || ((ctl & ~0xF0u) | 0xA1u) != ctl || mm_w(c, 0xD050016Cu) || c->r[4] > 0x4000u) return 0;
        kind = LOOP_LCD; left = c->r[4]; per = 34;
    } else if (pc == f->lp_fill && f->lp_fill && !thumb) {                    /* strh r0,[r1],#2; subs r2,#2; bne */
        const uint32_t off = c->r[1] - MEETS_SRAM_BASE;
        if ((c->r[2] & 1) || c->r[2] > 0x40000u || nzcv != 2 || (c->r[1] & 1) || off >= MEETS_SRAM_SIZE || c->r[2] > MEETS_SRAM_SIZE - off) return 0;
        kind = LOOP_FILL; left = c->r[2] / 2; per = 3;
    } else if (f->lp_delay && pc == f->lp_delay + 0x1Cu && !thumb) {          /* 3 nops; sub r3,#1; ands r3,#0xff; bne */
        if (c->r[3] > 0xFFu || (nzcv & 0xC)) return 0;
        kind = LOOP_DELAY; left = c->r[3]; per = 6;
    } else if (f->lp_delay && pc == f->lp_delay + 0x40u && !thumb) {          /* 9 nops; add r0,#1; and r0,#0xff; cmp r2,r0; bne */
        if (c->r[2] > 0xFFu || c->r[0] >= c->r[2] || nzcv != 2) return 0;
        kind = LOOP_DELAY2; left = c->r[2] - c->r[0]; per = 13;
    } else if (pc == f->lp_wait && f->lp_wait && thumb) {                     /* subs r3,#1; cmp r3,#0; beq out; ldrh r2,[r1]; cmp r2,#1; bne head; nop; b head */
        const uint32_t a = c->r[1];
        if (!plain_memory(a) || c->r[3] > 0xFFFFu || c->r[3] < 3) return 0;
        const uint32_t v = RD16(a);
        if (c->r[2] != v || nzcv != (v == 1 ? 6u : v ? 2u : 8u)) return 0;      /* the flags cmp r2,#1 left */
        kind = LOOP_WAIT; left = c->r[3] - 1; per = v == 1 ? 8 : 6;             /* (the pass that counts to 0 leaves the loop: not one of these) */
    } else if ((pc == f->lp_save_ff || pc == f->lp_save_copy) && pc && !thumb) {
        /* the chunk writer's two byte loops, their counter a variable on the stack ([sp,#0x14] / [sp,#0x10]) and the length at [sp,#4]:
         *   ldr r3,[sp,#N]; strb r1,[r4,r3]; ldr r3,[sp,#N]; add r3,#1; str r3,[sp,#N]; ldr r2,[sp,#N]; ldr r3,[sp,#4]; cmp r2,r3; blo   (fill, r1 = -1)
         *   ldr r3,[sp,#N]; ldr r2,[sp,#N]; ldrb r2,[r1,r2]; strb r2,[r4,r3]; ldr r3,[sp,#N]; add ...                                    (copy from r1) */
        const int copy = pc == f->lp_save_copy; const uint32_t sp = c->r[13], var = sp + (copy ? 0x10u : 0x14u);
        if (sp - MEETS_SRAM_BASE >= MEETS_SRAM_SIZE - 0x20u || (sp & 3) || nzcv != 8) return 0;
        const uint32_t i = RD32(var), len = RD32(sp + 4), dst = c->r[4] - MEETS_SRAM_BASE;
        if (c->r[2] != i || c->r[3] != len || i >= len || len > 0x10000u || dst >= MEETS_SRAM_SIZE || len > MEETS_SRAM_SIZE - dst) return 0;
        if (copy && (!plain_memory(c->r[1]) || !plain_memory(c->r[1] + len))) return 0;
        if (!copy && c->r[1] != 0xFFFFFFFFu) return 0;
        kind = copy ? LOOP_SAVE_COPY : LOOP_SAVE_FF; left = len - i; per = copy ? 11 : 9;
    } else if (pc == f->lp_save_hw && f->lp_save_hw && thumb) {
        /* the save's halfword loop: ldrh r1,[r7,r4]; movs r2,#0x80; lsls r2,#0x16; movs r0,r4; bl write_halfword; subs r6,r0,#0; bne fail;
         * adds r4,#2; adds r5,#1; cmp sb,r5; bne (11), write_halfword up to its call (18) and back (3), the call's bx (1), and the flash
         * driver's write of two bytes as flash_write_hle counts it (1000 + 50 * 2) */
        if (c->r[0] || c->r[6] || c->r[2] != 2 || c->r[3] != f->flash_write || c->r[1] != ((pc + 0xCu) | 1u) || c->r[14] != f->lp_save_hw_ret
            || c->r[12] != 0xFFA90000u || nzcv != 2 || c->r[5] >= c->r[9] || (c->r[4] & 1) || c->flash_mode || !flash_hle_ready(c)) return 0;
        if (!plain_memory(c->r[7] + c->r[4]) || c->r[13] - MEETS_SRAM_BASE >= MEETS_SRAM_SIZE - 16u || c->r[13] - MEETS_SRAM_BASE < 16u) return 0;
        kind = LOOP_SAVE_HW; left = c->r[9] - c->r[5]; per = 1133;
    } else if ((pc == f->lp_cmp[0] || pc == f->lp_cmp[1]) && pc && !thumb) {  /* cmp r3,r0; beq out; ldrsb lr,[r3],#1; ldrsb ip,[r1,#1]!; cmp lr,ip; beq head */
        if (nzcv != 6 || c->r[14] != c->r[12] || c->r[3] >= c->r[0] || c->r[0] - c->r[3] > 0x100000u || !plain_memory(c->r[3]) || !plain_memory(c->r[0])
            || !plain_memory(c->r[1]) || !plain_memory(c->r[1] + (c->r[0] - c->r[3]) + 1)) return 0;
        kind = LOOP_CMP; left = c->r[0] - c->r[3]; per = 6;
    } else if (pc == f->lp_blank && f->lp_blank && !thumb) {                  /* cmp r3,r0; beq out; ldrb r2,[r3,#1]!; cmp r2,#0xff; beq head */
        if (nzcv != 6 || c->r[2] != 0xFFu || c->r[3] >= c->r[0] || c->r[0] - c->r[3] > 0x800000u || !plain_memory(c->r[3]) || !plain_memory(c->r[0] + 1)) return 0;
        kind = LOOP_BLANK; left = c->r[0] - c->r[3]; per = 5;
    } else if (pc && !thumb && !(c->loops_off & 2) && (pc == f->lp_settle[0] || pc == f->lp_settle[1] || pc == f->lp_settle[2] || pc == f->lp_settle[3])) {
        /* subs r3,r3,#1; bne (the clock change's settling wait): from the flags a pass leaves (r3 still above 0: N, Z and V clear, C set) */
        if (nzcv != 2 || c->r[3] > 0x7FFFFFFFu) return 0;
        kind = LOOP_SETTLE; left = c->r[3]; per = 2;                            /* (the pass that counts to 0 leaves the loop) */
    } else return 0;
    if (left < 2) return 0;
    k = left - 1;
    if (k > fit / per) {
        k = (uint32_t)(fit / per);
        /* The save's halfword pass is 1,133 of the toy's instructions, nearly all of them the flash driver's write counted natively (and
         * interrupts are off throughout): the pass that does not fit what is left of the tick was interpreted, its 33 instructions one for
         * one (a tick of 1,200 then did 19.3 passes where the toy does 19.4, and an hour's first evolution saved 0.2 s longer). On the board
         * it is done here as well and runs into the next tick (MeetsCore.carry), as the native write it ends in does anyway. Not at the toy's
         * own pace (run_cap = ipt: nothing is shared there), where the interpreter runs it as before. */
        if (kind == LOOP_SAVE_HW && !(c->loops_off & 2) && c->run_cap && c->run_cap < ipt_now(c) && fit % per) k++;
    }
    if (kind == LOOP_SAVE_HW && k) {                                            /* only where the firmware's own check lets the write through */
        const uint32_t a0 = c->r[4], a1 = c->r[4] + 2 * (k - 1);
        if (a1 < a0 || !SAVE_ALLOWED(a0) || !SAVE_ALLOWED(a1) || ((a0 ^ a1) & 0xE0000000u)) return 0;
    }
    if (kind == LOOP_CMP) {                                                     /* only the passes that find the two bytes the same */
        uint32_t same = 0; uint8_t last = 0;
        while (same < k) { const uint8_t a = (uint8_t)RD8(c->r[3] + same); if (a != (uint8_t)RD8(c->r[1] + 1 + same)) break; last = a; same++; }
        k = same;
        if (k) { c->r[3] += k; c->r[1] += k; c->r[14] = c->r[12] = (uint32_t)(int32_t)(int8_t)last; }
    }
    if (kind == LOOP_BLANK) {                                                   /* only the passes that find 0xFF */
        uint32_t ff = 0;
        while (ff < k && (uint8_t)RD8(c->r[3] + 1 + ff) == 0xFFu) ff++;
        k = ff; c->r[3] += k;
    }
    if (!k) return 0;
    switch (kind) {
    case LOOP_LCD: c->r[4] -= k; c->wr_n += 4 * k; break;
    case LOOP_FILL: {
        uint16_t *p = (uint16_t *)(void *)(c->sram + (c->r[1] - MEETS_SRAM_BASE)); const uint16_t v = (uint16_t)c->r[0];
        for (uint32_t i = 0; i < k; i++) p[i] = v;
        c->r[1] += 2 * k; c->r[2] -= 2 * k; c->wr_n += k; break;
    }
    case LOOP_DELAY: c->r[3] -= k; break;
    case LOOP_SETTLE: c->r[3] -= k; break;
    case LOOP_DELAY2: c->r[0] += k; kind = LOOP_DELAY; break;
    case LOOP_WAIT: c->r[3] -= k; break;
    case LOOP_SAVE_FF: case LOOP_SAVE_COPY: {
        const uint32_t var = c->r[13] + (kind == LOOP_SAVE_COPY ? 0x10u : 0x14u), i = c->r[2];
        uint8_t *d = c->sram + (c->r[4] - MEETS_SRAM_BASE) + i;
        if (kind == LOOP_SAVE_COPY) for (uint32_t t = 0; t < k; t++) d[t] = (uint8_t)RD8(c->r[1] + i + t);
        else memset(d, 0xFF, k);
        const uint32_t v = i + k; memcpy(c->sram + (var - MEETS_SRAM_BASE), &v, 4);
        c->r[2] = v; c->wr_n += 2 * k; break;
    }
    case LOOP_SAVE_HW:
        for (uint32_t t = 0; t < k; t++) {
            const uint32_t v = RD16(c->r[7] + c->r[4] + 2 * t), a = c->r[4] + 2 * t;
            flash_and_byte(c, a, (uint8_t)v); flash_and_byte(c, a + 1, (uint8_t)(v >> 8));
        }
        {   /* write_halfword's two bytes of the last of them, where it leaves them under the stack (dead, but as the interpreter leaves it) */
            const uint32_t v = RD16(c->r[7] + c->r[4] + 2 * (k - 1)); uint8_t *under = c->sram + (c->r[13] - MEETS_SRAM_BASE) - 0xC;
            under[0] = (uint8_t)v; under[1] = (uint8_t)(v >> 8);
        }
        c->flash_writes += k; c->r[4] += 2 * k; c->r[5] += k; c->wr_n += 3 * k; break;
    default: break;                                                             /* LOOP_CMP, LOOP_BLANK: done above */
    }
    c->loop_passes[kind] += k;
    return NAT_SHARE((uint64_t)k * per);
}

/* Speed test (serial M in app/meets.cpp): the step functions alone, n times on one instruction, to tell their cost from the run loop's. */
MEETS_IRAM void meets_bench_step(MeetsCore *c, uint32_t pc, uint32_t op, int thumb, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) { if (thumb) thumb_step(c, pc, op); else arm_step(c, pc, op); }
}

/* The hot loops (2026-11-22). The chip's own counters showed 57 machine instructions and 7.5 taken jumps for every Thumb instruction in
 * meets_run: everything inlined into it (native functions, renderer hooks, both decoders) left the compiler too few registers (the fetch
 * window was reloaded from the stack every time) and its branches too far apart (most tests became a branch around a jump). These small
 * loops, one for Thumb and one for ARM, run the common case, an instruction inside the current fetch window with no hook on it, in exactly
 * the order meets_run does (execute, count, stop, wait-loop check), and hand anything else back. They check less on each instruction than
 * meets_run: whatever changes what they assume empties the window (win_len = 0), so the next window check hands it back: a change between
 * ARM and Thumb (branch_ex), of mode or bank (switch_mode), a new flash granule, a reset, and the power latch's stop (checked on the way
 * out: nothing else in these loops sets stop). Few values live across the handler calls (on the board's core only six registers survive
 * a call): the window is read from c each time, and "meets_run must end" goes back in the top bit of the count (n < 2^31). */
#define RUN_SPIN_CHECK(pc, npc, n)                                                                                                           if (__builtin_expect((pc) - (npc) - 1u < SPIN_WINDOW, 0) && !(c->cpsr & F_I) && !c->spin_off) {      /* as in meets_run */                   if ((npc) != c->spin_pc || c->wr_n != c->spin_wr) { c->spin_pc = (npc); c->spin_wr = c->wr_n; c->spin_ok = 0; }                        else if (c->spin_ok && c->cpsr == c->spin_cpsr && !memcmp(c->r, c->spin_r, sizeof c->spin_r)) { c->at_gate = 1; c->spins++; return (n) | 0x80000000u; }         else { memcpy(c->spin_r, c->r, sizeof c->spin_r); c->spin_cpsr = c->cpsr; c->spin_ok = 1; }                                        }
MEETS_IRAM static __attribute__((noinline)) uint32_t run_thumb(MeetsCore *c, uint32_t n, uint32_t count)
{
    uint32_t pc = c->r[15];
    while (__builtin_expect(n < count, 1)) {
        if (__builtin_expect(pc - c->win_lo >= c->win_len, 0) || __builtin_expect(c->hookmask[MEETS_HOOK_IX(pc)], 0)) break;
        const uint32_t op = *(const uint16_t *)(c->win_base + pc);
        THUMB_FN[op >> 11](c, pc, op);
        n++;
        const uint32_t npc = c->r[15];
        RUN_SPIN_CHECK(pc, npc, n)
        pc = npc;
    }
    return c->stop ? n | 0x80000000u : n;
}
MEETS_IRAM static __attribute__((noinline)) uint32_t run_arm(MeetsCore *c, uint32_t n, uint32_t count)
{
    uint32_t pc = c->r[15];
    while (__builtin_expect(n < count, 1)) {
        if (__builtin_expect(pc - c->win_lo >= c->win_len, 0) || __builtin_expect(c->hookmask[MEETS_HOOK_IX(pc)], 0)) break;
        arm_exec(c, pc, *(const uint32_t *)(c->win_base + pc));
        n++;
        const uint32_t npc = c->r[15];
        RUN_SPIN_CHECK(pc, npc, n)
        pc = npc;
    }
    return c->stop ? n | 0x80000000u : n;
}

MEETS_IRAM uint64_t meets_run(MeetsCore *c, uint32_t count)
{
    if (count >= 256) c->run_cap = count;                                      /* a tick's worth (the single steps that finish an interrupt handler are not) */
    uint32_t n = 0, flo = 0, flen = 0; const uint8_t *fp = NULL;               /* the window of memory the program counter is in (a flash granule or the SRAM): instructions are fetched straight from it */
    if (c->powered_off) { c->at_gate = 1; return 0; }                          /* asleep: nothing runs (and it counts as idle) */
    c->stop = 0; c->idle_count = 0; c->inval = 0; c->at_gate = 0;
    if (c->carry && count > 1) { const uint32_t t = c->carry < count ? c->carry : count; c->carry -= t; count -= t; }
    while (n < count) {
        uint32_t pc = c->r[15], off = pc - flo;
        if (__builtin_expect(off >= flen || c->inval, 0)) {
            c->inval = 0; flen = 0;
            if (pc - MEETS_SRAM_BASE < MEETS_SRAM_SIZE) {
                if (__builtin_expect(!c->fw_found.sram_scanned, 0)) { meets_fw_scan_sram(c); set_hooks(c); }   /* the first jump into SRAM: the start-up code has copied the firmware's routines there */
                flo = MEETS_SRAM_BASE; flen = MEETS_SRAM_SIZE - 4; fp = c->sram;
            }
            else if ((pc >> 24) == 0x20 && (pc & 0xFFFFFFu) < MEETS_ROM_SIZE) { const uint8_t *g = c->rom[(pc >> MEETS_GRAN_SHIFT) & (MEETS_NGRAN - 1)]; if (g) { flo = pc & ~(MEETS_GRAN_SIZE - 1); flen = MEETS_GRAN_SIZE - 4; fp = g; } }
            off = pc - flo;
            if (off >= flen) {                                                  /* low RAM, an erased flash granule, a granule edge: the slow way */
                if (c->cpsr & F_T) thumb_step(c, pc, RD16(pc)); else arm_step(c, pc, RD32(pc));
                n++; continue;
            }
        }
        if (__builtin_expect(c->hookmask[MEETS_HOOK_IX(pc)], 0)) {
            if (c->fw->countdown && pc == c->fw->countdown && (c->cpsr & F_T) && c->r[c->fw->countdown_reg] > 1) {
                c->r[c->fw->countdown_reg] = 1;          /* the DOWNLOAD countdown (meets_fw.c): this pass is its last, so C works at once */
                c->countdowns++;
            }
            if (!c->loops_off) { const uint32_t cost = native_loop(c, pc, count - n); if (cost) { c->charged += cost; n += cost; continue; } }   /* a plain loop: its passes at the toy's pace */
            if (c->verify_ret && pc == c->verify_ret && c->r[13] == c->verify_sp) {     /* verify: the real code has just returned */
                int ok = c->r[0] == c->verify_r0;
                c->nat_cost[0] = (uint32_t)(c->instr + n - c->verify_t0);
#ifdef MEETS_NAT_LOG
                if (meets_nat_log_n < 8192 && (meets_nat_log_kinds >> c->verify_kind & 1)) { uint32_t *e = meets_nat_log[meets_nat_log_n++]; e[0] = (uint32_t)c->verify_kind; e[1] = c->nat_cost[0]; e[2] = c->nat_feat[0]; e[3] = c->nat_feat[1]; e[4] = c->nat_feat[2]; }
#endif
                for (int k = 0; k < c->verify_writes; k++) if (RD16(c->verify_out[k]) != c->verify_val[k]) ok = 0;
                if (ok) c->verify_ok++; else { c->verify_bad++; c->verify_last[0] = (uint32_t)c->verify_kind; c->verify_last[1] = c->r[0]; c->verify_last[2] = c->verify_r0; c->verify_last[3] = c->r[14]; }
                c->verify_ret = 0;
            }
            if (c->native && (c->cpsr & F_T)) {
                const MeetsFw *f = c->fw;
                int kind = !pc ? -1 : pc == f->nat_scan ? 0 : pc == f->nat_same_id ? 1 : pc == f->nat_bit ? 2 : -1;
                if (kind >= 0 && c->native == 1) {
                    uint32_t out[2] = {0, 0}, val[2] = {0, 0}, lr = c->r[14]; int writes;
                    c->r[0] = native_answer(c, kind, out, val, &writes);
                    for (int k = 0; k < writes; k++) WR16(out[k], val[k]);
                    c->native_calls[kind]++;
                    if (lr & 1) { c->cpsr |= F_T; c->r[15] = lr & ~1u; } else { c->cpsr &= ~F_T; c->r[15] = lr & ~3u; }
                    const uint32_t cost = NAT_SHARE(native_cost(c, kind));               /* the real code's instructions: emulated time keeps its pace */
                    c->charged += cost - 1; n += cost; continue;
                }
                if (kind >= 0 && !c->verify_ret) {                                       /* verify: note the answer, let the real code run */
                    c->verify_r0 = native_answer(c, kind, c->verify_out, c->verify_val, &c->verify_writes);
                    c->verify_kind = kind; c->native_calls[kind]++;
                    c->verify_ret = c->r[14] & ~1u; c->verify_sp = c->r[13]; c->hookmask[MEETS_HOOK_IX(c->verify_ret)] = 1;
                    c->verify_t0 = c->instr + n; c->nat_cost[1] = native_cost(c, kind);
                }
            }
            if (c->flash_found && native_flash_hook(c, pc)) { const uint32_t cost = NAT_SHARE(c->hle_cost); c->charged += cost - 1; n += cost; continue; }
            if (c->wait_found && c->native == 1 && c->idle_passes && (c->cpsr & F_T) && (c->cpsr & 0x1F) != 0x12)
                for (int k = 0; k < 3; k++)
                    if (pc == c->wait_pc[k] && !(RD8(c->wait_flags) & NATIVE_WAIT_BITS[k])) { c->stop = 1; c->wait_stops++; }   /* the rest of this tick would only spin */
            if (c->hle && (pc == c->fw->fill_g || pc == c->fw->fill_pal)) {
                uint32_t lr = c->r[14];
                uint64_t px0 = c->hle_px[0] + c->hle_px[1], it0 = c->hle_iter;
                if (pc == c->fw->fill_g) meets_hle_fill_g(c, c->r[0] & 0xFF, c->r[1] & 0xFF, c->r[2] & 0xFF, c->r[3] & 0xFF); else meets_hle_fill_pal(c, c->r[0] & 0xFF, c->r[1] & 0xFF, c->r[2] & 0xFF, c->r[3] & 0xFF);
                if (c->ipt) c->debt += MEETS_DRAW_PIXEL * (c->hle_px[0] + c->hle_px[1] - px0) + MEETS_DRAW_PASS * (c->hle_iter - it0);      /* the real chip needed time for this: paid at the next idle gate */
                if (lr & 1) { c->cpsr |= F_T; c->r[15] = lr & ~1u; } else { c->cpsr &= ~F_T; c->r[15] = lr & ~3u; }
                n++; continue;
            }
            if (c->hle && c->fw->fill_b && pc == c->fw->fill_b) {      /* the compositor's third caller: a rectangle captured as bytes; its fifth argument is on the stack */
                const uint32_t lr = c->r[14], base = (uint32_t)meets_rd8(c, c->r[13]) | (uint32_t)meets_rd8(c, c->r[13] + 1) << 8;
                const uint64_t px0 = c->hle_px[0], it0 = c->hle_iter;
                meets_hle_fill_b(c, c->r[0] & 0xFF, c->r[1] & 0xFF, c->r[2] & 0xFF, c->r[3] & 0xFF, base);
                if (c->ipt) c->debt += MEETS_DRAW_PIXEL * (c->hle_px[0] - px0) + MEETS_DRAW_PASS * (c->hle_iter - it0);
                if (lr & 1) { c->cpsr |= F_T; c->r[15] = lr & ~1u; } else { c->cpsr &= ~F_T; c->r[15] = lr & ~3u; }
                n++; continue;
            }
            if (pc == c->fw->flash_write && !c->flash_mode && flash_write_hle(c)) { const uint32_t cost = NAT_SHARE(c->hle_cost); c->charged += cost - 1; n += cost; continue; }
            if (pc == c->fw->gate_main) c->gate_n[0]++; else if (pc == c->fw->gate_wait) c->gate_n[1]++; else if (pc == c->fw->gate_tick) c->gate_n[2]++;
            if ((pc == c->fw->gate_main || pc == c->fw->gate_wait || pc == c->fw->gate_tick) && c->idle_passes && ++c->idle_count >= c->idle_passes) { c->stop = 1; c->at_gate = 1; }     /* main-loop pass / key-combo wait loop / get_tick (delays poll it): the firmware is idle */
        }
        if (c->cpsr & F_T) { const uint32_t op = *(const uint16_t *)(fp + off); THUMB_FN[op >> 11](c, pc, op); }
        else { const uint32_t op = *(const uint32_t *)(fp + off); arm_exec(c, pc, op); }
        n++;
        if (__builtin_expect(c->stop, 0)) break;
        /* A wait loop: a jump back to where it was last time round, nothing written since and every register and flag the same. It can only
         * be waiting for an interrupt, and those come between ticks: the rest of the tick would go round it identically, so the tick ends here,
         * as at an idle gate. Any firmware build, any game (Surfing's flag poll, Dolphin's frame waits spun a whole tick of instructions each). */
        const uint32_t npc = c->r[15];
        if (__builtin_expect(pc - npc - 1u < SPIN_WINDOW, 0) && !(c->cpsr & F_I) && !c->spin_off) {
            if (npc != c->spin_pc || c->wr_n != c->spin_wr) { c->spin_pc = npc; c->spin_wr = c->wr_n; c->spin_ok = 0; }
            else if (c->spin_ok && c->cpsr == c->spin_cpsr && !memcmp(c->r, c->spin_r, sizeof c->spin_r)) { c->at_gate = 1; c->spins++; break; }
            else { memcpy(c->spin_r, c->r, sizeof c->spin_r); c->spin_cpsr = c->cpsr; c->spin_ok = 1; }
        }
        if (n < count) {                                                       /* the common case, in the small loop above, until it needs this one */
            c->win_base = (uintptr_t)fp - flo; c->win_lo = flo; c->win_len = flen;
            const uint32_t r = (c->cpsr & F_T) ? run_thumb(c, n, count) : run_arm(c, n, count);
            n = r & 0x7FFFFFFFu;
            if (r & 0x80000000u) break;
        }
    }
    if (n > count) c->carry += n - count;                                     /* a native call counted past the tick's end */
    c->instr += n;
    return n;
}

MEETS_IRAM void meets_tick(MeetsCore *c)
{
    c->tick_n++;
    rtc_tick(c);
    if (c->powered_off) {                                                     /* asleep: only the clocks run; a key or the chip's alarm powers it up */
        if (c->keys || c->ext_irq) {
            const uint8_t keys = c->keys;
            c->ext_irq = 0; c->powered_off = 0; c->wakes++;
            meets_reset(c);                                                   /* a cold start: the firmware finds its sleep state in its saved data */
            c->keys = keys;
        }
        return;
    }
    if (c->cpsr & F_I) { c->lost_ticks[c->in_busy]++; return; }            /* interrupts are masked: this tick is lost, as in the harness */
    if (c->ext_irq && c->pend_n < 15) { c->pending[c->pend_n++] = 3; c->ext_irq = 0; }      /* the clock chip's alarm while awake */
    if (c->rtc_irq && (c->rtc_pend & mm_w(c, 0xC0040058u)) && c->pend_n < 15) { c->pending[c->pend_n++] = 1; c->rtc_irq = 0; }   /* the clock's event, when its enable bit is set */
    if (c->adc_due) adc_finish(c);                                          /* a conversion takes well under a tick */
    tmr_expire(c, 0);
    if (--c->ch2_cnt <= 0) { tmr_expire(c, 2); c->ch2_cnt = c->ch2_div; }
    if (c->pend_n < 15) c->pending[c->pend_n++] = 8;
    c->irq_n++;
    if (c->irq_n % (c->disp_div ? c->disp_div : 3) == 0) {                                              /* display interrupt: the frame sync bits the firmware enabled in D0500188 */
        uint32_t en = mm_w(c, 0xD0500188u); mm_set(c, 0xD050018Cu, en & 0xFFFF);
        if (c->pend_n < 15) c->pending[c->pend_n++] = 27;
    }
    uint32_t pcv = c->r[15], old = c->cpsr;
    switch_mode(c, (old & ~0x3Fu) | 0x92u);
    c->spsr[2] = old; c->r[14] = pcv + 4; c->r[15] = 0x18;
}

/* The toy's CPU is slow (a full-screen redraw takes it a few hundred ms), the native renderer is not: the redraw's cost is owed as ticks in which the interrupt handler runs and nothing else. */
void meets_tick_busy(MeetsCore *c)
{
    int gate = c->at_gate;
    for (int k = 0; k < 6000 && (c->cpsr & 0x1F) == 0x12; k++) { c->stop = 0; meets_run(c, 1); }     /* the previous tick's handler first (it was entered but not run yet) */
    c->in_busy = 1; meets_tick(c); c->in_busy = 0;
    for (int k = 0; k < 6000 && (c->cpsr & 0x1F) == 0x12; k++) { c->stop = 0; meets_run(c, 1); }
    c->at_gate = gate;                                                        /* still waiting at the gate: the rest of the debt is paid in the next ticks */
}
uint32_t meets_budget(MeetsCore *c)
{
    const uint32_t ipt = ipt_now(c);
    if (c->debt && c->at_gate) { uint64_t pay = c->debt < ipt ? c->debt : ipt; c->debt -= pay; return 0; }   /* whole ticks, only while the CPU waits at an idle gate (a known safe place) */
    return ipt ? ipt : 22000u;                                          /* without a speed model: the same number of instructions per tick */
}
#endif  /* TAMA_HAS_MEETS */
