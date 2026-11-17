/* See meets_core.h */
#include "meets_core.h"
#include <string.h>
#include <stdlib.h>

#if defined(ARDUINO) || defined(ESP_PLATFORM)
#include "esp_attr.h"
#include "esp_heap_caps.h"
#define MEETS_IRAM IRAM_ATTR
#define MEETS_CALLOC(n) heap_caps_calloc(1, (n), MALLOC_CAP_SPIRAM)
#pragma GCC optimize ("O2")
#endif
#ifndef MEETS_IRAM
#define MEETS_IRAM
#endif
#ifndef MEETS_CALLOC
#define MEETS_CALLOC(n) calloc(1, (n))
#endif

#define F_N 0x80000000u
#define F_Z 0x40000000u
#define F_C 0x20000000u
#define F_V 0x10000000u
#define F_I 0x80u
#define F_T 0x20u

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
}
static inline void set_cpsr(MeetsCore *c, uint32_t v) { switch_mode(c, v); }

/* ---------------------------------------------------------------------------------------------------- flash image */
uint8_t *meets_rom_wptr(MeetsCore *c, uint32_t off, int *oom)
{
    uint32_t g = (off >> MEETS_GRAN_SHIFT) & (MEETS_NGRAN - 1);
    if (!c->rom[g] || (c->rom_ff && c->rom[g] == c->rom_ff)) {
        uint8_t *b = (uint8_t *)MEETS_CALLOC(MEETS_GRAN_SIZE);
        if (!b) { if (oom) *oom = 1; return NULL; }
        memset(b, 0xFF, MEETS_GRAN_SIZE);
        c->rom[g] = b; c->inval = 1;
    }
    c->rom_dirty[g] |= (uint16_t)(1u << ((off >> 12) & 15));
    return c->rom[g] + (off & (MEETS_GRAN_SIZE - 1));
}
static inline uint8_t rom_rd8(const MeetsCore *c, uint32_t off)
{
    const uint8_t *p = c->rom[(off >> MEETS_GRAN_SHIFT) & (MEETS_NGRAN - 1)];
    return p ? p[off & (MEETS_GRAN_SIZE - 1)] : 0xFF;
}

/* ---------------------------------------------------------------------------------------------------- SPI NOR (25Q64: JEDEC C8 40 17) */
static void spi_begin(MeetsCore *c) { c->spi_cmd = -1; c->spi_n = 0; c->spi_addr = 0; c->spi_pending = 0; }
MEETS_IRAM static void spi_erase_do(MeetsCore *c)
{
    uint32_t a = c->spi_pend_addr, size = c->spi_pend_size; a = (a % MEETS_ROM_SIZE) & ~(size - 1);
    for (uint32_t o = a; o < a + size; o += 0x1000) {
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
            if (c->spi_wel) { uint32_t a = c->spi_addr % MEETS_ROM_SIZE; int oom = 0; uint8_t *p = meets_rom_wptr(c, a, &oom); if (p) *p &= b; c->spi_addr = (c->spi_addr & ~0xFFu) | ((c->spi_addr + 1) & 0xFF); }
            return 0xFF;
        }
    }
    return 0xFF;
}

/* ---------------------------------------------------------------------------------------------------- peripheral register pages */
MEETS_IRAM static uint8_t *mm_page(MeetsCore *c, uint32_t a)
{
    uint32_t key = a >> 12;
    for (int i = 0; i < c->mm_n; i++) if (c->mm_key[i] == key) return c->mm[i];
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
        if (c->tone_on && c->on_tone) { uint32_t per = 65536u - c->tone_per; c->on_tone(c, c->user, 2, per ? 12e6 / per : 0.0, (uint32_t)c->tick_n); }   /* a new pitch while the note sounds */
    }
    if (off == 0x80) {                                            /* ... and its enable bit */
        if ((v & 0x2000) && !c->tone_on) {
            uint32_t per = 65536u - c->tone_per; c->tone_on = 1; c->tone_start_tick = (uint32_t)c->tick_n;
            if (c->on_tone) c->on_tone(c, c->user, 1, per ? 12e6 / per : 0.0, 0);
        } else if (!(v & 0x2000) && c->tone_on) {
            uint32_t per = 65536u - c->tone_per; c->tone_on = 0;
            if (c->on_tone) c->on_tone(c, c->user, 0, per ? 12e6 / per : 0.0, (uint32_t)c->tick_n - c->tone_start_tick);
        }
    }
}
static void tmr_expire(MeetsCore *c, int ch) { uint32_t o = ch * 0x20; if (c->tmr[o >> 2] & 0x4000) c->tmr[o >> 2] |= 0x8000; }

/* ---------------------------------------------------------------------------------------------------- bus */
MEETS_IRAM static uint32_t mmio_read(MeetsCore *c, uint32_t a, int size)
{
    uint32_t w = a & ~3u, v;
    if (a - 0xC0020000u < 0x1000u) { v = tmr_read(c, a - 0xC0020000u); }
    else {
        switch (w) {
        case 0xC0000020u: mm_set(c, w, c->keys); break;
        case 0xD000003Cu: mm_set(c, w, (mm_w(c, 0xD000001Cu) & 0x8000) ? 2 : 1); break;
        case 0xD0000064u: mm_set(c, w, 0); break;
        case 0xC0150004u: mm_set(c, w, 0); break;
        case 0xC0090010u: mm_set(c, w, 1); break;
        default: break;
        }
        v = mm_w(c, w);
    }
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
MEETS_IRAM static void mmio_write(MeetsCore *c, uint32_t a, uint32_t v, int size)
{
    if (a - 0xC0020000u < 0x1000u) { tmr_write(c, a - 0xC0020000u, v); return; }
    if (a == 0xC0150000u) { int cs = (v >> 6) & 1; if (cs && !c->spi_cs) spi_begin(c); if (!cs && c->spi_cs) spi_end(c); c->spi_cs = (uint8_t)cs; }
    else if (a == 0xC0150008u) { uint8_t rx = spi_xfer(c, (uint8_t)v); mm_set(c, 0xC015000Cu, rx); }
    else if (a == 0xD0500140u && (v & 0xFFFFu) == 0x20D3u) { if (c->on_flush) c->on_flush(c, c->user); }     /* 0x20D3 = start of the LCD frame transfer (the 0x2083 / 0x20A3 strobes are the byte-wise command/data writes of the LCD init) */
    uint8_t *p = mm_page(c, a); if (!p) return;
    if (size == 4) memcpy(p + (a & 0xFFF), &v, 4); else if (size == 2) memcpy(p + (a & 0xFFF), &v, 2); else p[a & 0xFFF] = (uint8_t)v;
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
            if (!g) return size == 4 ? 0xFFFFFFFFu : size == 2 ? 0xFFFFu : 0xFFu;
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
static inline int cond_ok(uint32_t cpsr, uint32_t cond)
{
    int n = (cpsr >> 31) & 1, z = (cpsr >> 30) & 1, cf = (cpsr >> 29) & 1, v = (cpsr >> 28) & 1;
    switch (cond) {
    case 0: return z; case 1: return !z; case 2: return cf; case 3: return !cf; case 4: return n; case 5: return !n; case 6: return v; case 7: return !v;
    case 8: return cf && !z; case 9: return !cf || z; case 10: return n == v; case 11: return n != v; case 12: return !z && n == v; case 13: return z || n != v;
    case 14: return 1; default: return 0;
    }
}
static inline void set_nz(MeetsCore *c, uint32_t v) { c->cpsr = (c->cpsr & ~(F_N | F_Z)) | (v & F_N) | (v == 0 ? F_Z : 0); }
static inline void set_nzcv(MeetsCore *c, uint32_t res, int cf, int vf) { c->cpsr = (c->cpsr & ~(F_N | F_Z | F_C | F_V)) | (res & F_N) | (res == 0 ? F_Z : 0) | (cf ? F_C : 0) | (vf ? F_V : 0); }
static inline uint32_t add_flags(MeetsCore *c, uint32_t a, uint32_t b, uint32_t cin, int s)
{
    uint64_t r = (uint64_t)a + b + cin; uint32_t res = (uint32_t)r;
    if (s) set_nzcv(c, res, (r >> 32) & 1, (~(a ^ b) & (a ^ res)) >> 31);
    return res;
}
static inline uint32_t sub_flags(MeetsCore *c, uint32_t a, uint32_t b, uint32_t cin, int s)     /* a - b - !cin  (cin=1 for SUB) */
{
    uint64_t r = (uint64_t)a + (uint32_t)~b + cin; uint32_t res = (uint32_t)r;
    if (s) set_nzcv(c, res, (r >> 32) & 1, ((a ^ b) & (a ^ res)) >> 31);
    return res;
}
MEETS_IRAM static void exception(MeetsCore *c, uint32_t mode, uint32_t vec, uint32_t lr, int irq_mask)
{
    uint32_t old = c->cpsr; int nb = bank_of(mode);
    switch_mode(c, (old & ~0x3Fu) | mode | F_I);
    c->spsr[nb] = old; c->r[14] = lr; c->r[15] = vec; (void)irq_mask;
}
static inline void branch_ex(MeetsCore *c, uint32_t target)                        /* BX / interworking load */
{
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

MEETS_IRAM static void arm_step(MeetsCore *c, uint32_t pc, uint32_t op)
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
MEETS_IRAM static void thumb_step(MeetsCore *c, uint32_t pc, uint32_t op)
{
    uint32_t pc4 = pc + 4;
    c->r[15] = pc + 2;
    switch (op >> 11) {
    case 0: case 1: case 2: {                                              /* shift by immediate */
        uint32_t rd = op & 7, rs = (op >> 3) & 7, amt = (op >> 6) & 31, sc, res = shift_imm(c, c->r[rs], op >> 11, amt, &sc);
        c->r[rd] = res; set_nz(c, res); c->cpsr = (c->cpsr & ~F_C) | (sc ? F_C : 0); return;
    }
    case 3: {                                                              /* add / sub */
        uint32_t rd = op & 7, a = c->r[(op >> 3) & 7], b = (op & (1u << 10)) ? ((op >> 6) & 7) : c->r[(op >> 6) & 7];
        c->r[rd] = (op & (1u << 9)) ? sub_flags(c, a, b, 1, 1) : add_flags(c, a, b, 0, 1); return;
    }
    case 4: c->r[(op >> 8) & 7] = op & 0xFF; set_nz(c, op & 0xFF); return;                          /* MOV imm */
    case 5: sub_flags(c, c->r[(op >> 8) & 7], op & 0xFF, 1, 1); return;                              /* CMP imm */
    case 6: { uint32_t rd = (op >> 8) & 7; c->r[rd] = add_flags(c, c->r[rd], op & 0xFF, 0, 1); return; }
    case 7: { uint32_t rd = (op >> 8) & 7; c->r[rd] = sub_flags(c, c->r[rd], op & 0xFF, 1, 1); return; }
    case 8:
        if (op & (1u << 10)) {                                             /* hi register ops / BX */
            uint32_t opc = (op >> 8) & 3, rd = (op & 7) | ((op >> 4) & 8), rs = (op >> 3) & 15, b = rs == 15 ? pc4 : c->r[rs];
            if (opc == 3) { branch_ex(c, b); return; }                     /* BX (BLX ignored) */
            uint32_t a = rd == 15 ? pc4 : c->r[rd];
            if (opc == 0) { a += b; } else if (opc == 1) { sub_flags(c, a, b, 1, 1); return; } else a = b;
            if (rd == 15) c->r[15] = a & ~1u; else c->r[rd] = a;
            return;
        }
        alu_thumb(c, (op >> 6) & 15, op & 7, (op >> 3) & 7); return;
    case 9: c->r[(op >> 8) & 7] = RD32(((pc4 & ~3u)) + ((op & 0xFF) << 2)); return;                  /* LDR literal */
    case 10: case 11: {                                                    /* load/store register offset */
        uint32_t rd = op & 7, addr = c->r[(op >> 3) & 7] + c->r[(op >> 6) & 7];
        if (!(op & (1u << 9))) {
            switch ((op >> 10) & 3) { case 0: WR32(addr, c->r[rd]); break; case 1: WR8(addr, c->r[rd]); break; case 2: c->r[rd] = RD32(addr); break; default: c->r[rd] = RD8(addr); break; }
        } else {
            switch ((op >> 10) & 3) { case 0: WR16(addr, c->r[rd]); break; case 1: c->r[rd] = (uint32_t)(int32_t)(int8_t)RD8(addr); break; case 2: c->r[rd] = RD16(addr); break; default: c->r[rd] = (uint32_t)(int32_t)(int16_t)RD16(addr); break; }
        }
        return;
    }
    case 12: { uint32_t rd = op & 7, addr = c->r[(op >> 3) & 7] + (((op >> 6) & 31) << 2); if (op & (1u << 11)) c->r[rd] = RD32(addr); else WR32(addr, c->r[rd]); return; }
    case 13: { uint32_t rd = op & 7, addr = c->r[(op >> 3) & 7] + (((op >> 6) & 31) << 2); c->r[rd] = RD32(addr); return; }
    case 14: { uint32_t rd = op & 7, addr = c->r[(op >> 3) & 7] + ((op >> 6) & 31); WR8(addr, c->r[rd]); return; }
    case 15: { uint32_t rd = op & 7, addr = c->r[(op >> 3) & 7] + ((op >> 6) & 31); c->r[rd] = RD8(addr); return; }
    case 16: { uint32_t rd = op & 7, addr = c->r[(op >> 3) & 7] + (((op >> 6) & 31) << 1); WR16(addr, c->r[rd]); return; }
    case 17: { uint32_t rd = op & 7, addr = c->r[(op >> 3) & 7] + (((op >> 6) & 31) << 1); c->r[rd] = RD16(addr); return; }
    case 18: WR32(c->r[13] + ((op & 0xFF) << 2), c->r[(op >> 8) & 7]); return;
    case 19: c->r[(op >> 8) & 7] = RD32(c->r[13] + ((op & 0xFF) << 2)); return;
    case 20: c->r[(op >> 8) & 7] = (pc4 & ~3u) + ((op & 0xFF) << 2); return;                         /* ADD rd, PC, imm */
    case 21: c->r[(op >> 8) & 7] = c->r[13] + ((op & 0xFF) << 2); return;                             /* ADD rd, SP, imm */
    case 22: case 23:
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
            return;
        }
        return;
    case 24: case 25: {                                                    /* STMIA / LDMIA */
        uint32_t rb = (op >> 8) & 7, list = op & 0xFF, a = c->r[rb];
        if (!(op & (1u << 11))) { for (uint32_t i = 0; i < 8; i++) if (list & (1u << i)) { WR32(a, c->r[i]); a += 4; } c->r[rb] = a; }
        else { for (uint32_t i = 0; i < 8; i++) if (list & (1u << i)) { c->r[i] = RD32(a); a += 4; } if (!(list & (1u << rb))) c->r[rb] = a; }
        return;
    }
    case 26: case 27: {                                                    /* conditional branch / SWI */
        uint32_t cnd = (op >> 8) & 15;
        if (cnd == 15) { exception(c, 0x13, 0x08, pc + 2, 0); c->cpsr &= ~F_T; return; }
        if (cnd != 14 && cond_ok(c->cpsr, cnd)) c->r[15] = pc4 + (uint32_t)((int32_t)(int8_t)(op & 0xFF) << 1);
        return;
    }
    case 28: c->r[15] = pc4 + (uint32_t)((int32_t)(op << 21) >> 20); return;                         /* B */
    case 29: return;                                                        /* BLX suffix (v5): undefined here */
    case 30: {                                                             /* BL prefix: with its suffix it is one 32-bit instruction (as QEMU/Unicorn execute it, so a slice or an IRQ never splits it) */
        uint32_t base = pc4 + (uint32_t)((int32_t)(op << 21) >> 9), op2 = RD16(pc + 2);
        if ((op2 >> 11) == 31) { c->r[14] = (pc + 4) | 1; c->r[15] = base + ((op2 & 0x7FF) << 1); } else c->r[14] = base;
        return;
    }
    default: { uint32_t target = c->r[14] + ((op & 0x7FF) << 1); c->r[14] = (pc + 2) | 1; c->r[15] = target; return; }   /* BL suffix */
    }
}

/* ---------------------------------------------------------------------------------------------------- native versions of hot firmware functions */
/* Between them about 97% of where a busy tick ran out of instructions. Each is a leaf function: only r0 (and, for the scan, its two results) matters to the caller. */
#define NATIVE_ID_BASE 0xF800DBDAu                                             /* the 4-byte id they compare with, and the bit table */
static const struct { uint32_t entry, bytes, hash; } NATIVE_SITES[3] = { {0x20125F9Cu, 274u, 0x560DEEA7u}, {0x2012C210u, 68u, 0x5B19C0A4u}, {0x20152088u, 56u, 0x756D631Fu} };
enum { NATIVE_SCAN, NATIVE_SAME_ID, NATIVE_BIT };

/* The firmware's three timer waits: each spins until the tick's interrupt handler sets its bit in this byte. Interrupts only arrive at the start of a tick, so with the bit clear nothing can change before the next one. */
#define NATIVE_WAIT_FLAGS 0xF800D780u
#define NATIVE_WAIT_CODE  0x20164420u
#define NATIVE_WAIT_BYTES 192u
#define NATIVE_WAIT_HASH  0x112FB824u
static const struct { uint32_t pc, bit; } NATIVE_WAITS[3] = { {0x20164486u, 0x01u}, {0x201644AAu, 0x04u}, {0x201644CEu, 0x20u} };

/* Finds the palette entry (key0, key1) of an image, then the first pixel in it with that colour. x and y come back flipped if the flags say so. */
MEETS_IRAM static int native_scan(MeetsCore *c, uint32_t img, uint32_t key0, uint32_t key1, uint32_t flags, uint32_t *xo, uint32_t *yo)
{
    uint32_t n = RD8(img + 2), colour = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (RD8(img + 6 + 2 * i) == key0 && RD8(img + 7 + 2 * i) == key1) break;
        colour = (colour + 1) & 0xFF;
    }
    uint32_t h = RD8(img + 1), w = RD8(img) >> 1;
    for (uint32_t y = 0; y < h; y++) {
        uint32_t p = img + 6 + 2 * n + y * w;
        for (uint32_t k = 0; k < w; k++) {
            uint32_t b = RD8(p + k), x;
            if ((b & 15) == colour) x = k * 2; else if ((b >> 4) == colour) x = k * 2 + 1; else continue;
            *yo = (flags & 0x20) ? (h - 1 - y) & 0xFFFF : y;
            *xo = (flags & 0x10) ? (RD8(img) - x) & 0xFFFF : x;
            return 1;
        }
    }
    return 0;
}
MEETS_IRAM static uint32_t native_same_id(MeetsCore *c, uint32_t p)
{
    for (uint32_t i = 0; i < 4; i++) if (RD8(p + i) != RD8(NATIVE_ID_BASE + i)) return 1;
    return 0;
}
MEETS_IRAM static uint32_t native_bit(MeetsCore *c, uint32_t i)
{
    return i > 0x1D ? 0 : (RD8(NATIVE_ID_BASE + i / 8) >> (i & 7)) & 1;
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
        c->hookmask[c->fv_ret & 0xFF] = 1;
        return 0;
    }
    if (n) native_flash_program(c, off, src, n);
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
static void native_find(MeetsCore *c)
{
    c->native_found = 1;
    for (int k = 0; k < 3; k++) {
        uint32_t h = 2166136261u;
        for (uint32_t i = 0; i < NATIVE_SITES[k].bytes; i++) h = (h ^ rom_rd8(c, (NATIVE_SITES[k].entry & 0xFFFFFF) + i)) * 16777619u;
        if (h != NATIVE_SITES[k].hash) c->native_found = 0;
    }
    if (!c->fw) c->native_found = 0;
    c->native = c->native_found;
    if (c->native_found) for (int k = 0; k < 3; k++) c->hookmask[NATIVE_SITES[k].entry & 0xFF] = 1;
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < NATIVE_WAIT_BYTES; i++) h = (h ^ rom_rd8(c, (NATIVE_WAIT_CODE & 0xFFFFFF) + i)) * 16777619u;
    c->wait_found = c->fw && h == NATIVE_WAIT_HASH;
    if (c->wait_found) for (int k = 0; k < 3; k++) c->hookmask[NATIVE_WAITS[k].pc & 0xFF] = 1;
    c->flash_found = c->fw != NULL;
    for (int k = 0; k < 2; k++) {
        h = 2166136261u;
        for (uint32_t i = 0; i < NATIVE_SAVE_CODE[k].bytes; i++) h = (h ^ rom_rd8(c, NATIVE_SAVE_CODE[k].va - NATIVE_IMAGE_SRAM + NATIVE_IMAGE_FLASH + i)) * 16777619u;
        if (h != NATIVE_SAVE_CODE[k].hash) c->flash_found = 0;
    }
    c->flash_mode = c->flash_found; c->fv_ret = 0;
    if (c->flash_found) { c->hookmask[NATIVE_FLASH_WRITE & 0xFF] = 1; c->hookmask[NATIVE_SAVE_LOOP & 0xFF] = 1; c->hookmask[NATIVE_SAVE_DONE & 0xFF] = 1; c->hookmask[NATIVE_SAVE_FAIL & 0xFF] = 1; }
}

/* ---------------------------------------------------------------------------------------------------- driver */
void meets_reset(MeetsCore *c)
{
    memset(c->r, 0, sizeof c->r); memset(c->spsr, 0, sizeof c->spsr); memset(c->r13b, 0, sizeof c->r13b); memset(c->r14b, 0, sizeof c->r14b);
    memset(c->r8_12_fiq, 0, sizeof c->r8_12_fiq); memset(c->r8_12_usr, 0, sizeof c->r8_12_usr);
    c->cpsr = 0x400001D3u; c->r[15] = 0x20000048u; c->instr = 0; c->stop = 0;
    memset(c->tmr, 0, sizeof c->tmr); c->tmr_ctr = 0; c->pend_n = 0; c->keys = 0; c->tick_n = 0; c->irq_n = 0; c->spi_cs = 0; c->spi_cmd = -1; c->spi_wel = 0; c->spi_ext = 0; c->spi_pending = 0;
    c->tone_on = 0; c->idle_count = 0; c->fix_done = 0; c->inval = 1;
    c->fw = meets_fw_find(c); c->fw_supported = c->fw != NULL;
    memset(c->hookmask, 0, sizeof c->hookmask);
    if (c->fw) {
        const MeetsFw *f = c->fw; const uint32_t sites[] = {f->fill_g, f->fill_pal, f->companion, f->gate_main, f->gate_wait, f->gate_tick};
        for (unsigned i = 0; i < sizeof sites / sizeof sites[0]; i++) c->hookmask[sites[i] & 0xFF] = 1;
    }
    else { c->hle = 0; c->idle_passes = 0; c->ipt = 0; }                       /* an unknown firmware build runs as plain interpretation, without any of the shortcuts */
    native_find(c);
    if (c->ch2_div < 1) c->ch2_div = 1; c->ch2_cnt = 0;
    for (int i = 0; i < c->mm_n; i++) memset(c->mm[i], 0, 4096);
    memset(c->low, 0, sizeof c->low);
    for (int i = 0; i < 0x100; i++) c->low[i] = rom_rd8(c, 0x0C + i);                  /* the vector table, as the harness copies it to address 0 */
}

static inline void mm_set_sram32(MeetsCore *c, uint32_t a, uint32_t v) { memcpy(c->sram + (a - MEETS_SRAM_BASE), &v, 4); }
MEETS_IRAM uint64_t meets_run(MeetsCore *c, uint32_t count)
{
    uint32_t n = 0, flo = 0, flen = 0; const uint8_t *fp = NULL;               /* the window of memory the program counter is in (a flash granule or the SRAM): instructions are fetched straight from it */
    c->stop = 0; c->idle_count = 0; c->inval = 0; c->at_gate = 0;
    while (n < count) {
        uint32_t pc = c->r[15], off = pc - flo;
        if (__builtin_expect(off >= flen || c->inval, 0)) {
            c->inval = 0; flen = 0;
            if (pc - MEETS_SRAM_BASE < MEETS_SRAM_SIZE) { flo = MEETS_SRAM_BASE; flen = MEETS_SRAM_SIZE - 4; fp = c->sram; }
            else if ((pc >> 24) == 0x20 && (pc & 0xFFFFFFu) < MEETS_ROM_SIZE) { const uint8_t *g = c->rom[(pc >> MEETS_GRAN_SHIFT) & (MEETS_NGRAN - 1)]; if (g) { flo = pc & ~(MEETS_GRAN_SIZE - 1); flen = MEETS_GRAN_SIZE - 4; fp = g; } }
            off = pc - flo;
            if (off >= flen) {                                                  /* low RAM, an erased flash granule, a granule edge: the slow way */
                if (c->cpsr & F_T) thumb_step(c, pc, RD16(pc)); else arm_step(c, pc, RD32(pc));
                n++; continue;
            }
        }
        if (__builtin_expect(c->hookmask[pc & 0xFF], 0)) {
            if (c->verify_ret && pc == c->verify_ret && c->r[13] == c->verify_sp) {     /* verify: the real code has just returned */
                int ok = c->r[0] == c->verify_r0;
                for (int k = 0; k < c->verify_writes; k++) if (RD16(c->verify_out[k]) != c->verify_val[k]) ok = 0;
                if (ok) c->verify_ok++; else { c->verify_bad++; c->verify_last[0] = (uint32_t)c->verify_kind; c->verify_last[1] = c->r[0]; c->verify_last[2] = c->verify_r0; c->verify_last[3] = c->r[14]; }
                c->verify_ret = 0;
            }
            if (c->native && (c->cpsr & F_T)) {
                int kind = pc == NATIVE_SITES[0].entry ? 0 : pc == NATIVE_SITES[1].entry ? 1 : pc == NATIVE_SITES[2].entry ? 2 : -1;
                if (kind >= 0 && c->native == 1) {
                    uint32_t out[2] = {0, 0}, val[2] = {0, 0}, lr = c->r[14]; int writes;
                    c->r[0] = native_answer(c, kind, out, val, &writes);
                    for (int k = 0; k < writes; k++) WR16(out[k], val[k]);
                    c->native_calls[kind]++;
                    if (lr & 1) { c->cpsr |= F_T; c->r[15] = lr & ~1u; } else { c->cpsr &= ~F_T; c->r[15] = lr & ~3u; }
                    n++; continue;
                }
                if (kind >= 0 && !c->verify_ret) {                                       /* verify: note the answer, let the real code run */
                    c->verify_r0 = native_answer(c, kind, c->verify_out, c->verify_val, &c->verify_writes);
                    c->verify_kind = kind; c->native_calls[kind]++;
                    c->verify_ret = c->r[14] & ~1u; c->verify_sp = c->r[13]; c->hookmask[c->verify_ret & 0xFF] = 1;
                }
            }
            if (c->flash_found && native_flash_hook(c, pc)) { n++; continue; }
            if (c->wait_found && c->native == 1 && c->idle_passes && (c->cpsr & F_T) && (c->cpsr & 0x1F) != 0x12)
                for (int k = 0; k < 3; k++)
                    if (pc == NATIVE_WAITS[k].pc && !(RD8(NATIVE_WAIT_FLAGS) & NATIVE_WAITS[k].bit)) { c->stop = 1; c->wait_stops++; }   /* the rest of this tick would only spin */
            if (c->hle && (pc == c->fw->fill_g || pc == c->fw->fill_pal)) {
                uint32_t lr = c->r[14];
                uint64_t px0 = c->hle_px[0] + c->hle_px[1], it0 = c->hle_iter;
                if (pc == c->fw->fill_g) meets_hle_fill_g(c, c->r[0] & 0xFF, c->r[1] & 0xFF, c->r[2] & 0xFF, c->r[3] & 0xFF); else meets_hle_fill_pal(c, c->r[0] & 0xFF, c->r[1] & 0xFF, c->r[2] & 0xFF, c->r[3] & 0xFF);
                if (c->ipt) c->debt += 350u * (c->hle_px[0] + c->hle_px[1] - px0) + 18u * (c->hle_iter - it0);      /* the real chip needed time for this: paid at the next idle gate */
                if (lr & 1) { c->cpsr |= F_T; c->r[15] = lr & ~1u; } else { c->cpsr &= ~F_T; c->r[15] = lr & ~3u; }
                n++; continue;
            }
            if (pc == c->fw->companion) { c->idle_count = 0; mm_set_sram32(c, c->fw->companion_var, 1); }     /* the firmware's wait for its companion chip (boot, Family, Connection, Go outside...): the answer arrives at once */
            if (pc == c->fw->gate_main) c->gate_n[0]++; else if (pc == c->fw->gate_wait) c->gate_n[1]++; else if (pc == c->fw->gate_tick) c->gate_n[2]++;
            if ((pc == c->fw->gate_main || pc == c->fw->gate_wait || pc == c->fw->gate_tick) && c->idle_passes && ++c->idle_count >= c->idle_passes) { c->stop = 1; c->at_gate = 1; }     /* main-loop pass / key-combo wait loop / get_tick (delays poll it): the firmware is idle */
        }
        if (c->cpsr & F_T) thumb_step(c, pc, *(const uint16_t *)(fp + off)); else arm_step(c, pc, *(const uint32_t *)(fp + off));
        n++;
        if (__builtin_expect(c->stop, 0)) break;
    }
    c->instr += n;
    return n;
}

MEETS_IRAM void meets_tick(MeetsCore *c)
{
    c->tick_n++;
    if (c->cpsr & F_I) { c->lost_ticks[c->in_busy]++; return; }            /* interrupts are masked: this tick is lost, as in the harness */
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
    if (c->debt && c->at_gate) { uint64_t pay = c->debt < c->ipt ? c->debt : c->ipt; c->debt -= pay; return 0; }   /* whole ticks, only while the CPU waits at an idle gate (a known safe place) */
    return c->ipt ? c->ipt : 22000u;                                          /* without a speed model: the same number of instructions per tick */
}
