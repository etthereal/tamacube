/* TamaTown Tama-Go emulation core: see tamago_core.h. */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O2", "jump-tables", "tree-switch-conversion")   /* the firmware is built with -Os -fno-jump-tables: this file runs every 6502 instruction, the opcode switch needs its table */
#endif
#include "tamago_core.h"
#include <string.h>
#define TG_INLINE inline __attribute__((always_inline))
#ifdef __XTENSA__
#include <esp_attr.h>
#define TG_FAST_DATA DRAM_ATTR
#else
#define TG_FAST_DATA
#endif

/* ---------------------------------------------------------------------------------------------------------------- */
/* registers (offsets inside page 30)                                                                                */
#define R_BANK      0x00
#define R_PA_DIR    0x11
#define R_PA_DATA   0x12
#define R_PB_DIR    0x15
#define R_PB_DATA   0x16
#define R_INT_EN0   0x70
#define R_INT_EN1   0x71
#define R_INT_PEND0 0x73
#define R_INT_PEND1 0x74
#define R_NMI_EN    0x76

/* time base low: 2 Hz. Both games count two of its interrupts per second (the clock code waits for $0100 >= 2, then takes 2 off);
 * at 1 Hz everything that waits on it (the clock, the room's animation while the CPU sleeps) ran at half speed. */
#define TBL_PERIOD  (TG_CLOCK_HZ / 2)
/* the "2048" and "8192" interrupts (IRQ 3 and 4) divide the CPU clock: the Friends counts 122 of the first per frame, which at 8 MHz is
 * 31.2 ms - the Tama-Go's 32 Hz frame tick. As a fixed 2048 Hz the Friends ran at 16.8 frames a second. */
#define T2K_PERIOD  2048u
#define T8K_PERIOD  8192u
/* time base high (IRQ 12): only the music sequencer uses it ($D230 counts note steps in it, $F4C2 / $F9CD the envelope and slides). 512 Hz:
 * at 128 Hz a key beep lasted 380 ms and everything that waits for a sound to end dragged; T7Emu (Paramix Studio) came to 512 Hz by
 * comparing with real Tama-Gos (256 Hz was still too slow). The frame tick is timer 1 (IRQ 10, 32 Hz): the factory test at bank 3 $A016
 * counts IRQ 10 against the 2 Hz time base. */
#ifndef TG_TBH_HZ
#define TG_TBH_HZ 512u
#endif
#define TBH_PERIOD  (TG_CLOCK_HZ / TG_TBH_HZ)

/* The idle loop, where both games wait for their next frame. Friends: $CE11 JSR $D2A6 / $D2AE / $D2B6 / $D2BE / $D2C6, LDA $2D, BEQ $CE11,
 * each routine LDA zp, CLC, ADC #n, STA zp, RTS on $C0-$C4 (+7, +3, +13, +23, +13). Tama-Go: the same at $CE66 with $D2ED.. on $C4-$C8
 * (+7, +3, +13, +23, +19). One pass: 5 x (6 + 3 + 2 + 2 + 3 + 6) + 3 + 3 = 116 cycles, 32 instructions. Used only when the ROM has
 * exactly these bytes (idle_parse). */
#define IDLE_LOOP_CYCLES 116u
#define IDLE_LOOP_INSTR  32u

static const uint8_t TG_FAST_DATA CYC[256] = {
    7,6,0,0,0,3,5,0, 3,2,2,0,0,4,6,0,   2,5,0,0,0,4,6,0, 2,4,0,0,0,4,7,0,
    6,6,0,0,3,3,5,0, 4,2,2,0,4,4,6,0,   2,5,0,0,0,4,6,0, 2,4,0,0,0,4,7,0,
    6,6,0,0,0,3,5,0, 3,2,2,0,3,4,6,0,   2,5,0,0,0,4,6,0, 2,4,0,0,0,4,7,0,
    6,6,0,0,0,3,5,0, 4,2,2,0,5,4,6,0,   2,5,0,0,0,4,6,0, 2,4,0,0,0,4,7,0,
    0,6,0,0,3,3,3,0, 2,0,2,0,4,4,4,0,   2,6,0,0,4,4,4,0, 2,5,2,0,0,5,0,0,
    2,6,2,0,3,3,3,0, 2,2,2,0,4,4,4,0,   2,5,0,0,4,4,4,0, 2,4,2,0,4,4,4,0,
    2,6,0,0,3,3,5,0, 2,2,2,0,4,4,6,0,   2,5,0,0,0,4,6,0, 2,4,0,0,0,4,7,0,
    2,6,0,0,3,3,5,0, 2,2,2,0,4,4,6,0,   2,5,0,0,0,4,6,0, 2,4,0,0,0,4,7,0,
};

/* ---------------------------------------------------------------------------------------------------------------- */
/* interrupts                                                                                                        */

static TG_INLINE unsigned pending_irq(const TamaGo *t) { return ((unsigned)t->reg[R_INT_PEND0] << 8) | t->reg[R_INT_PEND1]; }

/* i = 0..15 in vector-table order (0 = TM0 ... 7 = frame pulse, 10 = TM1, 12 = time base high, 13 = time base low) */
static TG_INLINE void fire_irq(TamaGo *t, int i) {
    unsigned mask = ((unsigned)t->reg[R_INT_EN0] << 8) | t->reg[R_INT_EN1];
    if (!((0x8000u >> i) & mask)) return;
    t->reg[R_INT_PEND0 + (i >> 3)] |= (uint8_t)(0x80 >> (i & 7));
}

static TG_INLINE uint8_t rom_at(const TamaGo *t, uint32_t i) { return i < t->rom_len ? t->rom[i] : 0xFF; }
/* CPU 4000-BFFF: a 32 KB window; the Friends maps bank 0 straight through (file offset = address) and bank n at (n+1) * 8000 */
static TG_INLINE uint32_t win_base(const TamaGo *t) { return t->bank ? t->bank_base + (uint32_t)t->bank * 0x8000u : t->bank0_base; }
/* a 1 KB piece of the window into the fast buffer */
static void fill_window(TamaGo *t, uint32_t piece) {
    uint32_t from = win_base(t) + piece * 0x400u;
    uint8_t *to = t->win_buf + piece * 0x400u;
    if (t->win) memcpy(to, t->win + piece * 0x400u, 0x400u);
    else for (uint32_t i = 0; i < 0x400u; i++) to[i] = rom_at(t, from + i);
    t->win_valid |= 1u << piece;
    for (int k = 0; k < 4; k++) t->rmap[0x40 + piece * 4 + k] = to + k * 0x100;
}
static TG_INLINE uint8_t rom_win(TamaGo *t, uint16_t a) {
    uint32_t off = a - 0x4000u;
    if (t->win_buf) {
        if (!(t->win_valid & (1u << (off >> 10)))) fill_window(t, off >> 10);
        return t->win_buf[off];
    }
    return t->win ? t->win[off] : rom_at(t, win_base(t) + off);
}
/* the fast pointers: the window of the current bank (when it lies inside the ROM) and the fixed 16 KB */
static void map_window(TamaGo *t) {
    uint32_t base = win_base(t);
    t->win = (t->rom && base + 0x8000u <= t->rom_len) ? t->rom + base : NULL;
    t->win_valid = 0;
    for (int p = 0; p < 0x80; p++) t->rmap[0x40 + p] = (!t->win_buf && t->win) ? t->win + p * 0x100 : NULL;
}

void tg_remap(TamaGo *t) {
    for (int p = 0; p < 0x10; p++) t->rmap[p] = t->wmap[p] = t->ram + (p % 6) * 256;
    for (int p = 0x10; p < 0x30; p++) t->rmap[p] = t->wmap[p] = t->dram + (p & 1) * 256;
    for (int p = 0x30; p < 0x100; p++) { t->rmap[p] = NULL; t->wmap[p] = NULL; }
    for (int p = 0xC0; p < 0xFF; p++) t->rmap[p] = t->fixed ? t->fixed + (p - 0xC0) * 0x100 : NULL;   /* page FF has the vectors */
    map_window(t);
}

void tg_set_window_buffer(TamaGo *t, uint8_t *buf32k) { t->win_buf = buf32k; tg_remap(t); }
static void map_fixed(TamaGo *t) {
    static const uint8_t blank[0x4000] = {0};
    t->fixed = (t->rom && t->fixed_base + 0x4000u <= t->rom_len) ? t->rom + t->fixed_base : blank;
}

static uint16_t irq_vector(const TamaGo *t) {
    unsigned p = pending_irq(t);
    int hi = 0;
    while (p > 1) { p >>= 1; hi++; }
    int idx = 15 - hi;                                   /* p == 0 reads vector 15 */
    return (uint16_t)(t->fixed[0x3FC0 + 2 * idx] | (t->fixed[0x3FC1 + 2 * idx] << 8));
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* I2C EEPROM (24C32-class, 2 address bytes), bit-banged on port B 0..2                                               */

enum { EE_OFF, EE_CMD, EE_ADDR, EE_READ, EE_WRITE };

static void ee_update(TamaGo *t, int power, int clk, int data) {
    clk = clk ? 1 : 0; data = data ? 1 : 0;
    int clk_d = clk - t->ee.last_clk, data_d = data - t->ee.last_data;
    t->ee.last_clk = clk; t->ee.last_data = data;
    if (!power) { t->ee.state = EE_OFF; t->ee.output = 1; return; }
    if (!clk_d && !data_d) return;
    if (clk && data_d) {                                 /* data moved while the clock is high: start or stop */
        if (data_d > 0) { t->ee.state = EE_OFF; t->ee.output = 0; }
        else { t->ee.state = EE_CMD; t->ee.output = 0; t->ee.bits = 0; t->ee.rd = 0; }
    }
    if (t->ee.state == EE_OFF) return;
    if (clk_d > 0) {
        t->ee.rd = ((t->ee.rd << 1) & 0xFF) | data;
    } else if (clk_d < 0) {
        if (t->ee.bits < 8) {
            t->ee.output = (t->ee.state == EE_READ) ? ((t->eeprom[t->ee.addr] << t->ee.bits) & 0x80) != 0 : 1;
        } else if (t->ee.bits == 8) {
            t->ee.output = 0;                            /* ack */
            switch (t->ee.state) {
            case EE_CMD:
                if ((t->ee.rd & 0xF1) == 0xA0) { t->ee.state = EE_ADDR; t->ee.addr_bytes = 0; t->ee.addr = 0; }
                else if ((t->ee.rd & 0xF1) == 0xA1) t->ee.state = EE_READ;
                else t->ee.output = 1;
                break;
            case EE_ADDR:
                t->ee.addr = (t->ee.addr << 8) | (t->ee.rd & 0xFF);
                if (++t->ee.addr_bytes >= 2) { t->ee.addr &= 0xFFF; t->ee.state = EE_WRITE; }
                break;
            case EE_WRITE:
                t->ee_writes[t->cycles >= TG_BOOT_CYCLES]++;
                if (t->eeprom[t->ee.addr] != (uint8_t)t->ee.rd) { t->eeprom[t->ee.addr] = (uint8_t)t->ee.rd; t->eeprom_dirty = 1; }
                t->ee.addr = (t->ee.addr + 1) & 0xFFF;
                break;
            case EE_READ:
                t->ee_reads[t->cycles >= TG_BOOT_CYCLES]++;
                t->ee.addr = (t->ee.addr + 1) & 0xFFF;
                break;
            }
        }
        t->ee.bits = (t->ee.bits + 1) % 9;
    }
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* the figure: serial ROM on port B 4..7 (CSN, CLK, MOSI, MISO), power on port A 4                                    */

static void fig_read(TamaGo *t, uint32_t off, uint8_t *buf, uint32_t n) {
    if (!t->figure_in || !t->figure_read) { memset(buf, 0xFF, n); return; }
    if (off >= t->figure_size) { memset(buf, 0xFF, n); return; }
    if (off + n > t->figure_size) { uint32_t k = t->figure_size - off; t->figure_read(t->figure_user, off, buf, k); memset(buf + k, 0xFF, n - k); return; }
    t->figure_read(t->figure_user, off, buf, n);
}

static uint8_t fig_byte(TamaGo *t, uint32_t off) {
    uint8_t b; fig_read(t, off, &b, 1); return b;
}

/* One byte through the SPI engine: the figure behaves like a serial flash (command 03, three address bytes, then data). */
static void spi_push(TamaGo *t, uint8_t b) { t->spi.rx[t->spi.rx_tail & 255] = b; t->spi.rx_tail++; }
static int spi_have(const TamaGo *t) { return t->spi.rx_head != t->spi.rx_tail; }
static uint8_t spi_pop(TamaGo *t) { if (!spi_have(t)) return 0xFF; return t->spi.rx[t->spi.rx_head++ & 255]; }

static void spi_transfer(TamaGo *t, uint8_t v) {
    uint8_t out = 0xFF;
    if (t->spi.cs && t->figure_in) {
        switch (t->spi.phase) {
        case 0: t->spi.phase = (v == 0x03) ? 1 : 9; t->spi.addr = 0; break;
        case 1: case 2: case 3: t->spi.addr = (t->spi.addr << 8) | v; t->spi.phase++; break;
        case 4: out = fig_byte(t, t->spi.addr++); t->spi.reads++; break;
        default: break;
        }
    }
    spi_push(t, out);
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* memory                                                                                                            */

static void timers_sync(TamaGo *t, uint64_t now);

static uint8_t reg_read(TamaGo *t, int r) {
    switch (r) {
    case R_PA_DATA: {
        if (t->trace_regs > 1 && t->log) {                /* who polls the keys and the figure pins: each caller once */
            int k; for (k = 0; k < t->pa_seen_n; k++) if (t->pa_seen[k] == t->pc) break;
            if (k == t->pa_seen_n && k < 64) { t->pa_seen[t->pa_seen_n++] = t->pc; t->log("[pa] read at pc=%04X bank=%d\n", t->pc, t->bank); }
        }
        uint8_t mask = t->reg[R_PA_DIR], val = t->reg[R_PA_DATA];
        int spi_power = (mask & val & 0x10) != 0;
        uint8_t in = (uint8_t)(~t->keys & 0x0F);         /* keys read low when pressed */
        if (t->figure_in && !spi_power) in |= (uint8_t)(t->figure_cd << 5);
        /* The infrared receiver's output idles high. On the Friends with the link off too: its receiver takes a low as a start bit, and
         * waited for a byte that never came whenever it listened with nobody there (5 December; the other half is at JSR $A548 in step()).
         * The Tama-Go's STAND BY has always ended by itself and is left as it was. */
        if (t->link_on || t->model == TG_MODEL_FRIENDS) in |= 0x80;
        return (uint8_t)((mask & val) | (~mask & in));
    }
    case R_PB_DATA: {
        uint8_t mask = t->reg[R_PB_DIR];
        uint8_t in = (uint8_t)(t->ee.output ? 1 : 0);
        return (uint8_t)((mask & t->reg[R_PB_DATA]) | (~mask & in));
    }
    case 0x08: return t->reg[0x08];
    case 0xB6: return spi_pop(t);
    case 0xB7: return spi_have(t) ? 0x04 : 0x00;
    case 0x32: timers_sync(t, t->cycles); return (uint8_t)t->t0;
    case 0x33: timers_sync(t, t->cycles); return (uint8_t)(t->t0 >> 8);
    default:
        if (t->trace_regs && !(t->reg_seen[r >> 5] & (1u << (r & 31)))) {
            t->reg_seen[r >> 5] |= 1u << (r & 31);
            if (t->log) t->log("[reg] read  30%02X at pc=%04X -> %02X\n", r, t->pc, t->reg[r]);
        }
        if (r == 0xB7) return 0xFF;
        return t->reg[r];
    }
}

/* The infrared LED (port B bit 3) went on. $748E (bank 3) sends $32 bytes from $0220: it sets $32 and $5B to minus the count, flashes a
 * preamble, then the bytes ($32 counts up). The packet is taken at the first switch-on of the preamble ($32 == $5B), as 32 bytes with the sum
 * in the last, and not again until the sending is over ($32 and $5B differ, or are 0). */
static void link_led_on(TamaGo *t) {
    if (t->bank != 3) return;
    if (t->ram[0x32] != t->ram[0x5B] || !t->ram[0x32]) { t->link_tx_seen = 0; return; }
    if (t->link_tx_seen || (t->ram[0x220] & 0x0F) != 2) return;
    t->link_tx_seen = 1;
    unsigned n = (uint8_t)(0u - t->ram[0x32]); if (n > 32) n = 32;
    unsigned sum = 0;
    for (unsigned i = 0; i < 32; i++) { uint8_t b = i < n ? t->ram[0x220 + i] : 0; t->link_tx[i] = b; if (i < 31) sum += b; }
    if (!t->link_tx[31]) t->link_tx[31] = (uint8_t)sum;
    t->link_tx_ready = 1;
}

static void reg_write(TamaGo *t, int r, uint8_t v) {
    if (r >= 0x31 && r <= 0x35) { timers_sync(t, t->cycles); t->batch_end = 1; }   /* the timers change: count up to now, then a new horizon */
    switch (r) {
    case 0x60: t->reg[r] = v; if (t->on_sound) t->on_sound(t, v); return;
    case 0x08: t->reg[0x08] &= (uint8_t)~v; return;
    case 0x01: t->reg[r] = v; if (v == 0x07) { t->sleeping = 1; t->batch_end = 1; } return;
    case R_BANK: t->reg[r] = v; t->bank = (uint8_t)(v % t->bank_count); map_window(t); t->bank_switches++; return;
    case R_INT_PEND0: case R_INT_PEND1: t->reg[r] &= (uint8_t)~v; return;
    case R_PB_DATA: case R_PB_DIR: {
        t->reg[r] = v;
        uint8_t mask = t->reg[R_PB_DIR];
        uint8_t d = (uint8_t)(~mask | t->reg[R_PB_DATA]);
        if (t->link_on && (d & 8) && (mask & 8)) link_led_on(t);
        ee_update(t, d & 4, d & 2, d & 1);
        int cs = (mask & 0x10) && !(d & 0x10);           /* chip select is active low */
        if (cs && !t->spi.cs) { t->spi.phase = 0; t->spi.addr = 0; t->spi.rx_head = t->spi.rx_tail = 0; }
        t->spi.cs = cs;
        return;
    }
    case 0xB3: t->reg[r] = v; if (t->reg[0xB0] & 0x80) spi_transfer(t, v); return;
    case 0xB0: t->reg[r] = v; if (!(v & 0x80)) t->spi.rx_head = t->spi.rx_tail = 0; return;
    case 0x32: t->t0pre = (t->t0pre & 0xFF00) | v; t->t0 = t->t0pre; return;
    case 0x33: t->t0pre = (t->t0pre & 0x00FF) | ((uint32_t)v << 8); t->t0 = t->t0pre; return;
    case 0x34: t->t1pre = (t->t1pre & 0xFF00) | v; t->t1 = t->t1pre; return;
    case 0x35: t->t1pre = (t->t1pre & 0x00FF) | ((uint32_t)v << 8); t->t1 = t->t1pre; return;
    default:
        if (t->trace_regs && !(t->reg_seen[r >> 5] & (1u << (r & 31)))) {
            t->reg_seen[r >> 5] |= 1u << (r & 31);
            if (t->log) t->log("[reg] write 30%02X=%02X at pc=%04X\n", r, v, t->pc);
        }
        t->reg[r] = v;
    }
}

/* the slow paths, kept out of line so the interpreter stays small enough for the instruction cache */
static __attribute__((noinline)) uint8_t rd_slow(TamaGo *t, uint16_t a) {
    unsigned page = a >> 8;
    if (page >= 0xC0) {
        if (a >= 0xFFFE) return (a == 0xFFFE) ? (uint8_t)irq_vector(t) : (uint8_t)(irq_vector(t) >> 8);
        return t->fixed[a - 0xC000u];
    }
    if (page >= 0x40) return rom_win(t, a);
    if (page >= 0x30) return reg_read(t, a & 0xFF);
    if (page >= 0x10) return t->dram[a & 0x1FF];
    return t->ram[(page % 6) * 256 + (a & 0xFF)];
}

static __attribute__((noinline)) void wr_slow(TamaGo *t, uint16_t a, uint8_t v) {
    unsigned page = a >> 8;
    if (page >= 0x40) return;                            /* ROM */
    if (page >= 0x30) { reg_write(t, a & 0xFF, v); return; }
    if (page >= 0x10) { t->dram[a & 0x1FF] = v; return; }
    t->ram[(page % 6) * 256 + (a & 0xFF)] = v;
}

uint8_t tg_peek(TamaGo *t, uint16_t a) {
    unsigned page = a >> 8;
    if (page >= 0xC0) return (a >= 0xFFFE) ? 0 : rom_at(t, t->fixed_base + (a - 0xC000u));
    if (page >= 0x40) return rom_at(t, win_base(t) + (a - 0x4000u));
    if (page >= 0x30) return t->reg[a & 0xFF];
    if (page >= 0x10) return t->dram[a & 0x1FF];
    return t->ram[(page % 6) * 256 + (a & 0xFF)];
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* timers: timer 0 counts CPU cycles, timer 1 the 32768 Hz crystal. They are brought up to date lazily (when the game touches them and at
 * the end of every run_batch, which never runs past the cycle where one of them overflows), so the instruction loop does not count them. */

static void timers_sync(TamaGo *t, uint64_t now) {
    uint64_t dc = now - t->tsync;
    uint8_t ctl = t->reg[0x31];
    t->tsync = now;
    if (!dc) return;
    if (ctl & 0x20) {
        t->t0 += (uint32_t)dc;
        if (t->t0 > 0xFFFF) { t->t0 = t->t0pre + (t->t0 - 0x10000); fire_irq(t, 0); }
    }
    if (ctl & 0x02) {
        uint64_t acc = t->t1_acc + dc * 32768u;
        t->t1 += (uint32_t)(acc / TG_CLOCK_HZ);
        t->t1_acc = acc % TG_CLOCK_HZ;
        if (t->t1 > 0xFFFF) {
            t->t1 = t->t1pre + (t->t1 - 0x10000);
            fire_irq(t, 10);
            if (t->reg[R_NMI_EN] & 0x02) t->nmi_pending = 1;
        }
    }
}

/* the CPU cycle at which the next timer overflows (or far away) */
static uint64_t timers_horizon(const TamaGo *t) {
    uint64_t h = ~(uint64_t)0;
    uint8_t ctl = t->reg[0x31];
    if (ctl & 0x20) h = t->t0 > 0xFFFF ? t->tsync : t->tsync + (0x10000u - t->t0);
    if (ctl & 0x02) {
        uint64_t h1;
        if (t->t1 > 0xFFFF) h1 = t->tsync;
        else {
            uint64_t need = (uint64_t)(0x10000u - t->t1) * TG_CLOCK_HZ - t->t1_acc;   /* in units of 1/32768 CPU cycle */
            h1 = t->tsync + (need + 32767u) / 32768u;
        }
        if (h1 < h) h = h1;
    }
    return h;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* the 6502: run instructions until the cycle count reaches `next` or something (sleep, a timer register, a crash) ends the batch. The CPU
 * registers live in locals here: kept in the struct, every byte the game stores would make the compiler load them all again. */

static void run_batch(TamaGo *t, uint64_t next) {
    /* N and Z share one value (N = bit 15, Z = its low byte is 0), I and D another: the Xtensa has 14 free registers, and with every flag
     * in its own variable the compiler kept them on the stack */
    uint8_t A = t->a, X = t->x, Y = t->y, S = t->s, FC = t->c, FV = t->v;
    unsigned NZ_ = (t->z ? 0 : 1) | (t->n ? 0x8000 : 0), ID = (t->i ? 4 : 0) | (t->d ? 8 : 0);
    uint16_t PC = t->pc;
    const uint64_t cyc0 = t->cycles;
    const uint32_t limit = next <= cyc0 ? 0 : (next - cyc0 > 0x40000000u ? 0x40000000u : (uint32_t)(next - cyc0));
    uint32_t used = 0, count = 0;
    const uint8_t *const *const rmap = t->rmap;
    t->batch_end = 0;

/* memory: the page maps, or the slow path (which may look at pc and the cycle count) */
#define RD(addr) ({ uint16_t a_ = (uint16_t)(addr); const uint8_t *p_ = rmap[a_ >> 8]; \
                    p_ ? p_[a_ & 0xFF] : (t->pc = PC, t->cycles = cyc0 + used, rd_slow(t, a_)); })
#define WR(addr, val) do { uint16_t a_ = (uint16_t)(addr); uint8_t v_ = (uint8_t)(val); uint8_t *p_ = t->wmap[a_ >> 8]; \
                           if (p_) p_[a_ & 0xFF] = v_; else { t->pc = PC; t->cycles = cyc0 + used; wr_slow(t, a_, v_); } } while (0)
#define FETCH()      RD(PC++)
#define NZ(val)      do { unsigned r_ = (uint8_t)(val); NZ_ = r_ | ((r_ & 0x80) << 8); } while (0)
#define FLAG_N       ((NZ_ >> 15) & 1)
#define FLAG_Z       (!(NZ_ & 0xFF))
#define PUSH(val)    do { t->ram[0x100 + S] = (uint8_t)(val); S--; } while (0)
#define PULL()       ({ S++; t->ram[0x100 + S]; })
#define GETP()       ((uint8_t)(FC | (FLAG_Z << 1) | ID | 0x20 | (FV << 6) | (FLAG_N << 7)))
#define SETP(p)      do { uint8_t q_ = (p); FC = q_ & 1; NZ_ = ((q_ & 2) ? 0 : 1) | ((q_ & 0x80) << 8); ID = q_ & 0x0C; FV = (q_ >> 6) & 1; } while (0)
#define CMP(r, mm)   do { uint8_t r2_ = (r), m2_ = (mm); FC = r2_ >= m2_; NZ(r2_ - m2_); } while (0)
#define ADC(mm) do { unsigned m_ = (mm), a_ = A, sum_ = a_ + m_ + FC; \
        FV = (~(a_ ^ m_) & (a_ ^ sum_) & 0x80) != 0; \
        if (ID & 8) { unsigned al_ = (a_ & 0x0F) + (m_ & 0x0F) + FC, ah_ = (a_ >> 4) + (m_ >> 4); \
                  NZ_ = (sum_ & 0xFF) ? 1 : 0; if (al_ > 9) { al_ += 6; ah_++; } if (ah_ & 8) NZ_ |= 0x8000; \
                  FV = (~(a_ ^ m_) & (a_ ^ (ah_ << 4)) & 0x80) != 0; if (ah_ > 9) ah_ += 6; FC = ah_ > 15; \
                  A = (uint8_t)(((ah_ << 4) | (al_ & 0x0F)) & 0xFF); } \
        else { FC = sum_ > 0xFF; A = (uint8_t)sum_; NZ(A); } } while (0)
#define SBC(mm) do { unsigned m_ = (mm), a_ = A, diff_ = a_ - m_ - (1 - FC); \
        FV = ((a_ ^ m_) & (a_ ^ diff_) & 0x80) != 0; int c_out_ = !(diff_ & 0x100); \
        if (ID & 8) { int al_ = (int)(a_ & 0x0F) - (int)(m_ & 0x0F) - (1 - FC), ah_ = (int)(a_ >> 4) - (int)(m_ >> 4); \
                  if (al_ < 0) { al_ -= 6; ah_--; } if (ah_ < 0) ah_ -= 6; NZ(diff_); \
                  A = (uint8_t)(((ah_ << 4) | (al_ & 0x0F)) & 0xFF); } \
        else { A = (uint8_t)diff_; NZ(A); } FC = (uint8_t)c_out_; } while (0)
#define IRQ(brk) do { PUSH(PC >> 8); PUSH(PC & 0xFF); PUSH(GETP() | ((brk) ? 0x10 : 0)); \
                      uint8_t lo_ = RD(0xFFFE); PC = (uint16_t)(lo_ | (RD(0xFFFF) << 8)); ID |= 4; } while (0)
/* effective addresses: they fetch the operand bytes at PC */
#define A_ZP()   ((uint16_t)FETCH())
#define A_ZPX()  ((uint16_t)(uint8_t)(FETCH() + X))
#define A_ZPY()  ((uint16_t)(uint8_t)(FETCH() + Y))
#define A_ABS()  ({ uint8_t lo_ = FETCH(); (uint16_t)(lo_ | (FETCH() << 8)); })
#define A_IDX(reg, cross) ({ uint16_t b_ = A_ABS(); uint16_t v_ = (uint16_t)(b_ + (reg)); if ((cross) && ((b_ ^ v_) & 0xFF00)) extra = 1; v_; })
#define A_INX()  ({ uint8_t z_ = (uint8_t)(FETCH() + X); uint8_t lo_ = RD(z_); (uint16_t)(lo_ | (RD((uint8_t)(z_ + 1)) << 8)); })
#define A_INY(cross) ({ uint8_t z_ = FETCH(); uint8_t lo_ = RD(z_); uint16_t b_ = (uint16_t)(lo_ | (RD((uint8_t)(z_ + 1)) << 8)); \
                        uint16_t v_ = (uint16_t)(b_ + Y); if ((cross) && ((b_ ^ v_) & 0xFF00)) extra = 1; v_; })

    if (t->nmi_pending) {                                /* set by the timers, which only overflow at the end of a batch */
        t->nmi_pending = 0;
        PUSH(PC >> 8); PUSH(PC & 0xFF); PUSH(GETP());
        PC = (uint16_t)(rom_at(t, t->fixed_base + 0x3FFA) | (rom_at(t, t->fixed_base + 0x3FFB) << 8));
        ID |= 4; used += 7; t->tsync += 7;               /* the timers do not count the interrupt entry */
    }
    do {
        if (!(ID & 4) && (t->reg[R_INT_PEND0] | t->reg[R_INT_PEND1])) {
            if (t->sleeping && (t->reg[0x07] & 2)) t->reg[0x08] |= 2;   /* an interrupt that wakes the CPU also latches the wake flag the firmware reads after waking */
            t->sleeping = 0; IRQ(0); used += 7; t->tsync += 7;
        }
        uint16_t pc0 = PC;
        uint8_t op = FETCH();
        unsigned cy = CYC[op], extra = 0;
        uint16_t ea; uint8_t m;
        switch (op) {
        /* ---- loads / stores ---- */
        case 0xA9: A = FETCH(); NZ(A); break;
        case 0xA5: A = RD(A_ZP()); NZ(A); break;
        case 0xB5: A = RD(A_ZPX()); NZ(A); break;
        case 0xAD: A = RD(A_ABS()); NZ(A); break;
        case 0xBD: A = RD(A_IDX(X, 1)); NZ(A); break;
        case 0xB9: A = RD(A_IDX(Y, 1)); NZ(A); break;
        case 0xA1: A = RD(A_INX()); NZ(A); break;
        case 0xB1: A = RD(A_INY(1)); NZ(A); break;
        case 0xA2: X = FETCH(); NZ(X); break;
        case 0xA6: X = RD(A_ZP()); NZ(X); break;
        case 0xB6: X = RD(A_ZPY()); NZ(X); break;
        case 0xAE: X = RD(A_ABS()); NZ(X); break;
        case 0xBE: X = RD(A_IDX(Y, 1)); NZ(X); break;
        case 0xA0: Y = FETCH(); NZ(Y); break;
        case 0xA4: Y = RD(A_ZP()); NZ(Y); break;
        case 0xB4: Y = RD(A_ZPX()); NZ(Y); break;
        case 0xAC: Y = RD(A_ABS()); NZ(Y); break;
        case 0xBC: Y = RD(A_IDX(X, 1)); NZ(Y); break;
        case 0x85: WR(A_ZP(), A); break;
        case 0x95: WR(A_ZPX(), A); break;
        case 0x8D: WR(A_ABS(), A); break;
        case 0x9D: WR(A_IDX(X, 0), A); break;
        case 0x99: WR(A_IDX(Y, 0), A); break;
        case 0x81: WR(A_INX(), A); break;
        case 0x91: WR(A_INY(0), A); break;
        case 0x86: WR(A_ZP(), X); break;
        case 0x96: WR(A_ZPY(), X); break;
        case 0x8E: WR(A_ABS(), X); break;
        case 0x84: WR(A_ZP(), Y); break;
        case 0x94: WR(A_ZPX(), Y); break;
        case 0x8C: WR(A_ABS(), Y); break;
        /* ---- transfers / stack / flags ---- */
        case 0xAA: X = A; NZ(X); break;
        case 0xA8: Y = A; NZ(Y); break;
        case 0x8A: A = X; NZ(A); break;
        case 0x98: A = Y; NZ(A); break;
        case 0xBA: X = S; NZ(X); break;
        case 0x9A: S = X; break;
        case 0x48: PUSH(A); break;
        case 0x68: A = PULL(); NZ(A); break;
        case 0x08: PUSH(GETP() | 0x10); break;
        case 0x28: SETP(PULL()); break;
        case 0x18: FC = 0; break;
        case 0x38: FC = 1; break;
        case 0x58: ID &= ~4u; break;
        case 0x78: ID |= 4; break;
        case 0xB8: FV = 0; break;
        case 0xD8: ID &= ~8u; break;
        case 0xF8: ID |= 8; break;
        case 0xEA: break;
        /* ---- logic and arithmetic ---- */
#define ALU(OPC_IMM, OPC_ZP, OPC_ZPX, OPC_ABS, OPC_ABX, OPC_ABY, OPC_INX, OPC_INY, DO) \
        case OPC_IMM: m = FETCH(); DO; break; \
        case OPC_ZP:  m = RD(A_ZP()); DO; break; \
        case OPC_ZPX: m = RD(A_ZPX()); DO; break; \
        case OPC_ABS: m = RD(A_ABS()); DO; break; \
        case OPC_ABX: m = RD(A_IDX(X, 1)); DO; break; \
        case OPC_ABY: m = RD(A_IDX(Y, 1)); DO; break; \
        case OPC_INX: m = RD(A_INX()); DO; break; \
        case OPC_INY: m = RD(A_INY(1)); DO; break;
        ALU(0x09, 0x05, 0x15, 0x0D, 0x1D, 0x19, 0x01, 0x11, { A |= m; NZ(A); })
        ALU(0x29, 0x25, 0x35, 0x2D, 0x3D, 0x39, 0x21, 0x31, { A &= m; NZ(A); })
        ALU(0x49, 0x45, 0x55, 0x4D, 0x5D, 0x59, 0x41, 0x51, { A ^= m; NZ(A); })
        ALU(0x69, 0x65, 0x75, 0x6D, 0x7D, 0x79, 0x61, 0x71, ADC(m))
        ALU(0xE9, 0xE5, 0xF5, 0xED, 0xFD, 0xF9, 0xE1, 0xF1, SBC(m))
        ALU(0xC9, 0xC5, 0xD5, 0xCD, 0xDD, 0xD9, 0xC1, 0xD1, CMP(A, m))
#undef ALU
        case 0xE0: m = FETCH(); CMP(X, m); break;
        case 0xE4: m = RD(A_ZP()); CMP(X, m); break;
        case 0xEC: m = RD(A_ABS()); CMP(X, m); break;
        case 0xC0: m = FETCH(); CMP(Y, m); break;
        case 0xC4: m = RD(A_ZP()); CMP(Y, m); break;
        case 0xCC: m = RD(A_ABS()); CMP(Y, m); break;
        case 0x24: m = RD(A_ZP()); FV = (m >> 6) & 1; NZ_ = (A & m) | ((m & 0x80) << 8); break;
        case 0x2C: m = RD(A_ABS()); FV = (m >> 6) & 1; NZ_ = (A & m) | ((m & 0x80) << 8); break;
        /* ---- shifts and read-modify-write ---- */
#define RMW(OPC_A, OPC_ZP, OPC_ZPX, OPC_ABS, OPC_ABX, BODY) \
        case OPC_A:   { uint8_t v = A; BODY; A = v; } break; \
        case OPC_ZP:  { ea = A_ZP(); uint8_t v = RD(ea); BODY; WR(ea, v); } break; \
        case OPC_ZPX: { ea = A_ZPX(); uint8_t v = RD(ea); BODY; WR(ea, v); } break; \
        case OPC_ABS: { ea = A_ABS(); uint8_t v = RD(ea); BODY; WR(ea, v); } break; \
        case OPC_ABX: { ea = A_IDX(X, 0); uint8_t v = RD(ea); BODY; WR(ea, v); } break;
        RMW(0x0A, 0x06, 0x16, 0x0E, 0x1E, FC = v >> 7; v = (uint8_t)(v << 1); NZ(v))
        RMW(0x4A, 0x46, 0x56, 0x4E, 0x5E, FC = v & 1; v >>= 1; NZ(v))
        RMW(0x2A, 0x26, 0x36, 0x2E, 0x3E, { uint8_t c_ = FC; FC = v >> 7; v = (uint8_t)((v << 1) | c_); NZ(v); })
        RMW(0x6A, 0x66, 0x76, 0x6E, 0x7E, { uint8_t c_ = FC; FC = v & 1; v = (uint8_t)((v >> 1) | (c_ << 7)); NZ(v); })
#undef RMW
#define INCDEC(OPC_ZP, OPC_ZPX, OPC_ABS, OPC_ABX, D) \
        case OPC_ZP:  ea = A_ZP();  m = (uint8_t)(RD(ea) + (D)); NZ(m); WR(ea, m); break; \
        case OPC_ZPX: ea = A_ZPX(); m = (uint8_t)(RD(ea) + (D)); NZ(m); WR(ea, m); break; \
        case OPC_ABS: ea = A_ABS(); m = (uint8_t)(RD(ea) + (D)); NZ(m); WR(ea, m); break; \
        case OPC_ABX: ea = A_IDX(X, 0); m = (uint8_t)(RD(ea) + (D)); NZ(m); WR(ea, m); break;
        INCDEC(0xC6, 0xD6, 0xCE, 0xDE, -1)
        INCDEC(0xE6, 0xF6, 0xEE, 0xFE, 1)
#undef INCDEC
        case 0xCA: X--; NZ(X); break;
        case 0x88: Y--; NZ(Y); break;
        case 0xE8: X++; NZ(X); break;
        case 0xC8: Y++; NZ(Y); break;
        /* ---- control flow ---- */
        case 0x4C: PC = A_ABS(); break;
        case 0x6C: { uint16_t p2 = A_ABS(); uint16_t hi = (uint16_t)((p2 & 0xFF00) | ((p2 + 1) & 0x00FF)); uint8_t lo = RD(p2); PC = (uint16_t)(lo | (RD(hi) << 8)); } break;
        case 0x20: {
            uint16_t dst = A_ABS();
            if (dst == 0x72D0 && pc0 == 0x60C4 && t->link_on && t->model == TG_MODEL_TAMAGO && t->bank == 3) {   /* the game asks its infrared receiver for a packet (JSR $72D0) */
                t->link_polls++; t->link_poll_cycle = cyc0 + used;
                if (t->link_rx_pending) {                      /* the packet is put where the receiver leaves it, and the JSR is skipped */
                    memcpy(t->ram + 0x200, t->link_rx, 32);
                    t->ram[0x5A] = 0x20; t->ram[0x1B2] = 0x20;    /* the byte count */
                    A = 0x80; NZ(A); FC = 0;                   /* "a packet came": A != 0, carry clear */
                    t->link_rx_pending = 0;
                    break;                                     /* PC is already after the JSR */
                }
            }
            if (t->model == TG_MODEL_FRIENDS && t->bank == 0) {
                /* The game sends the byte in A: it goes out at once, and the byte counts as sent (the end of the sending sets $0169 to $10).
                 * With the link off too, where the byte goes nowhere: the toy's own sending is clocked by a timer interrupt this core does
                 * not have, so $0169 stayed at 1 ("sending") for good, CONNECT with nobody there never ended and took no key, and the
                 * saved game came back on it (5 December). A game saved like that is let go when it is loaded (tg_state_load). */
                if (dst == 0xA548 && !(t->ram[0x169] & 3)) {
                    if (t->link_on) {
                        uint8_t next = (uint8_t)((t->link_txq_head + 1) & 127);
                        if (next != t->link_txq_tail) { t->link_txq[t->link_txq_head] = A; t->link_txq_head = next; }
                    }
                    t->ram[0x167] = A; t->ram[0x169] = 0x10;
                    A = 0; NZ(A);                                 /* "started" */
                    break;
                }
                if (t->link_on && dst == 0xA606) {                /* the game arms its receiver */
                    t->link_polls++; t->link_poll_cycle = cyc0 + used;
                    if (t->link_rxq_head != t->link_rxq_tail && !(t->ram[0x169] & 3)) {   /* a byte is waiting: it arrives as a received byte ($0168, $0169 = 8) */
                        t->ram[0x168] = t->link_rxq[t->link_rxq_tail]; t->link_rxq_tail = (uint8_t)((t->link_rxq_tail + 1) & 127);
                        t->ram[0x169] = 8;
                        break;
                    }
                }
            }
            uint16_t r = (uint16_t)(PC - 1); PUSH(r >> 8); PUSH(r & 0xFF); PC = dst;
        } break;
        case 0x60: { uint8_t lo = PULL(); uint8_t hi = PULL(); PC = (uint16_t)((lo | (hi << 8)) + 1); } break;
        case 0x40: { SETP(PULL()); uint8_t lo = PULL(); uint8_t hi = PULL(); PC = (uint16_t)(lo | (hi << 8)); } break;
        case 0x00: PC++; IRQ(1); break;
#define BR(OPC, COND) case OPC: { int8_t off = (int8_t)FETCH(); if (COND) { uint16_t dst = (uint16_t)(PC + off); cy += 1 + (((dst ^ PC) & 0xFF00) != 0); PC = dst; } } break;
        BR(0x10, !(NZ_ & 0x8000)) BR(0x30, NZ_ & 0x8000) BR(0x50, !FV) BR(0x70, FV) BR(0x90, !FC) BR(0xB0, FC) BR(0xD0, NZ_ & 0xFF)
        case 0xF0: {
            int8_t off = (int8_t)FETCH();
            if (!(NZ_ & 0xFF)) {
                uint16_t dst = (uint16_t)(PC + off);
                cy += 1 + (((dst ^ PC) & 0xFF00) != 0);
                PC = dst;
                /* The game waits for its next frame in a loop that only stirs its random bytes (idle_parse): k passes of it are done at
                 * once, with exactly the RAM, stack bytes, flags, cycles and instruction count that k real passes leave. Only while the
                 * frame flag $2D really is 0: an interrupt between LDA $2D and this BEQ may have set it (the branch still uses the old
                 * flags), and then the loop makes one more pass and leaves. */
                if (dst == t->idle_pc && !t->ram[0x2D] && !(ID & 8) && ((ID & 4) || !(t->reg[R_INT_PEND0] | t->reg[R_INT_PEND1])) && !t->batch_end) {
                    uint32_t room = limit > used + cy ? limit - used - cy : 0, k = room / IDLE_LOOP_CYCLES;
                    if (k) {
                        uint8_t *r = t->ram + t->idle_zp;
                        uint8_t n4 = t->idle_add[4];
                        uint8_t last = (uint8_t)(r[4] + (k - 1) * n4);                       /* the last byte before the last pass's addition */
                        unsigned sum = (unsigned)last + n4;
                        for (int j = 0; j < 4; j++) r[j] = (uint8_t)(r[j] + k * t->idle_add[j]);
                        r[4] = (uint8_t)sum;
                        FC = sum > 0xFF; FV = (~(last ^ n4) & (last ^ sum) & 0x80) != 0;     /* left by the last ADC; A and N/Z by LDA $2D (unchanged) */
                        t->ram[0x100 + S] = (uint8_t)(t->idle_ret >> 8);                     /* the last JSR's return address */
                        t->ram[0x100 + (uint8_t)(S - 1)] = (uint8_t)t->idle_ret;
                        used += k * IDLE_LOOP_CYCLES;
                        count += k * IDLE_LOOP_INSTR;
                    }
                }
            }
        } break;
#undef BR
        default:                                         /* an opcode this core does not know */
            t->crashed = 1; t->crash_op = op; t->crash_pc = pc0; PC = pc0; t->batch_end = 1;
            continue;
        }
        used += cy + extra;
        count++;
    } while (used < limit && !t->batch_end);

#undef RD
#undef WR
#undef FETCH
#undef NZ
#undef FLAG_N
#undef FLAG_Z
#undef PUSH
#undef PULL
#undef GETP
#undef SETP
#undef CMP
#undef ADC
#undef SBC
#undef IRQ
#undef A_ZP
#undef A_ZPX
#undef A_ZPY
#undef A_ABS
#undef A_IDX
#undef A_INX
#undef A_INY
    t->a = A; t->x = X; t->y = Y; t->s = S; t->pc = PC;
    t->c = FC; t->z = !(NZ_ & 0xFF); t->n = (NZ_ >> 15) & 1; t->i = (ID >> 2) & 1; t->d = (ID >> 3) & 1; t->v = FV;
    t->cycles = cyc0 + used;
    t->instr += count;
    timers_sync(t, t->cycles);
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* the machine                                                                                                       */

/* Is there an idle loop at `pc` in the fixed bank (`fx` = its 16 KB)? Five JSRs to LDA zp / CLC / ADC #n / STA zp / RTS on five bytes in a
 * row, then LDA $2D / BEQ pc. Sets idle_pc and the rest when the bytes are exactly that. */
static void idle_parse(TamaGo *t, const uint8_t *fx, uint16_t pc) {
    const uint8_t *p = fx + (pc - 0xC000u);
    uint8_t zp = 0, add[5];
    for (int j = 0; j < 5; j++) {
        if (p[3 * j] != 0x20) return;
        unsigned s = (unsigned)(p[3 * j + 1] | p[3 * j + 2] << 8);
        if (s < 0xC000u || s > 0xFFF8u) return;
        const uint8_t *q = fx + (s - 0xC000u);
        if (j == 0) zp = q[1];
        if (q[0] != 0xA5 || q[1] != (uint8_t)(zp + j) || q[2] != 0x18 || q[3] != 0x69 || q[5] != 0x85 || q[6] != q[1] || q[7] != 0x60) return;
        add[j] = q[4];
    }
    if (zp > 0xFB || p[15] != 0xA5 || p[16] != 0x2D || p[17] != 0xF0 || p[18] != 0xED) return;   /* BEQ -19: back to pc */
    if (zp <= 0x2D && 0x2D <= zp + 4) return;
    t->idle_zp = zp; memcpy(t->idle_add, add, 5);
    t->idle_ret = (uint16_t)(pc + 14);                                   /* JSR at pc + 12 pushes its address + 2 */
    t->idle_pc = pc;
}

void tg_set_model(TamaGo *t, TgModel model, const uint8_t *rom, uint32_t rom_len) {
    t->rom = rom; t->rom_len = rom_len; t->model = (uint8_t)model;
    if (model == TG_MODEL_FRIENDS) { t->fixed_base = 0xC000; t->bank_base = 0x8000; t->bank0_base = 0x4000; t->bank_count = 24; }   /* the fixed bank is the 16 KB at C000 */
    else { t->fixed_base = 0; t->bank_base = 0; t->bank0_base = 0; t->bank_count = 20; }
    map_fixed(t);
    t->idle_pc = 0;
    if (t->fixed_base + 0x4000u <= rom_len) {
        static const uint16_t at[] = { 0xCE11, 0xCE66 };                 /* Friends, Tama-Go */
        for (unsigned i = 0; i < sizeof at / sizeof at[0] && !t->idle_pc; i++) idle_parse(t, rom + t->fixed_base, at[i]);
    }
    tg_reset(t);
}

void tg_set_fixed_copy(TamaGo *t, const uint8_t *copy16k) { if (copy16k) t->fixed = copy16k; else map_fixed(t); tg_remap(t); }
const uint8_t *tg_fixed_source(const TamaGo *t) { return t->rom + t->fixed_base; }

void tg_init(TamaGo *t, const uint8_t *rom) {
    memset(t, 0, sizeof *t);
    t->rom = rom; t->rom_len = TG_ROM_SIZE; t->bank_count = 20;
    map_fixed(t);
    memset(t->eeprom, 0xFF, sizeof t->eeprom);
    t->keys = 0;
    tg_reset(t);
}

void tg_reset(TamaGo *t) {
    memset(t->ram, 0, sizeof t->ram);
    memset(t->dram, 0, sizeof t->dram);
    memset(t->reg, 0, sizeof t->reg);
    t->bank = 0; tg_remap(t);
    t->a = t->x = t->y = 0; t->s = 0xFD;
    t->c = t->z = t->i = t->d = t->v = t->n = 0; t->i = 1;
    t->ee.state = EE_OFF; t->ee.output = 1; t->ee.last_clk = 0; t->ee.last_data = 0;
    memset(&t->spi, 0, sizeof t->spi);
    t->crashed = 0;
    t->cycles = 0; t->instr = 0;
    t->ee_reads[0] = t->ee_reads[1] = t->ee_writes[0] = t->ee_writes[1] = 0;
    t->t0 = t->t0pre = t->t1 = t->t1pre = 0; t->t1_acc = 0; t->nmi_pending = 0; t->sleeping = 0; t->wake_req = 0; t->tsync = 0;
    t->tbh_next = TBH_PERIOD;
    t->tbl_next = TBL_PERIOD;
    t->fp_next = TG_CLOCK_HZ / 64;
    t->t2k_next = T2K_PERIOD;
    t->t8k_next = T8K_PERIOD;
    t->pc = (uint16_t)(rom_at(t, t->fixed_base + 0x3FFC) | (rom_at(t, t->fixed_base + 0x3FFD) << 8));
}

/* More bytes written than this is the toy clearing its EEPROM for a new game (about 4,200); a toy that has a game writes one byte at most
 * while it starts, and none on DOWNLOAD. */
#define BOOT_CLEARING_BYTES 16u

TgBoot tg_boot_choice(const TamaGo *t) {
    if (t->ee_writes[0] > BOOT_CLEARING_BYTES) return TG_BOOT_NO_SAVE;
    if (t->ee_writes[1] > BOOT_CLEARING_BYTES) return TG_BOOT_NEW_GAME;
    if (t->ee_reads[1]) return TG_BOOT_DOWNLOAD;
    return TG_BOOT_WAITING;
}

static void wake_event(TamaGo *t, uint8_t bit) { t->wake_req |= bit; }

/* A key going down wakes the sleeping toy, and so does a key let go: the chip wakes on any change of the key pins. Only presses woke it
 * until 26 November 2026, and the Friends then swallowed quick presses: it sleeps about 70 ms after a press, still remembering the key
 * as down ($52); the release went unnoticed, and at the next press its wake-up code ($CF46: compare the pins with $52, the same = back
 * to sleep) saw "no change" and dropped it. A second A only counted once the half-second timer had woken the toy (up to 0.5 s; eight
 * presses 350 ms apart moved the icon three times). With the release waking it too, every press counts (PC, the owner's own save). */
void tg_set_keys(TamaGo *t, uint8_t keys) {
    if ((keys ^ t->keys) & (TG_KEY_A | TG_KEY_B | TG_KEY_C)) wake_event(t, 1);
    t->keys = keys;
}

void tg_link_enable(TamaGo *t, int on) {
    t->link_on = on != 0;
    t->link_txq_head = t->link_txq_tail = t->link_rxq_head = t->link_rxq_tail = 0;
    t->link_tx_ready = t->link_tx_seen = t->link_rx_pending = 0; t->link_polls = 0; t->link_poll_cycle = 0;
}
int tg_link_take(TamaGo *t, uint8_t *out32) {
    if (!t->link_tx_ready) return 0;
    memcpy(out32, t->link_tx, 32); t->link_tx_ready = 0;
    return 1;
}
void tg_link_give(TamaGo *t, const uint8_t *pkt32) { memcpy(t->link_rx, pkt32, 32); t->link_rx_pending = 1; }
int tg_link_take_byte(TamaGo *t) {
    if (t->link_txq_head == t->link_txq_tail) return -1;
    int b = t->link_txq[t->link_txq_tail]; t->link_txq_tail = (uint8_t)((t->link_txq_tail + 1) & 127);
    return b;
}
int tg_link_give_byte(TamaGo *t, uint8_t b) {
    uint8_t next = (uint8_t)((t->link_rxq_head + 1) & 127);
    if (next == t->link_rxq_tail) return 0;
    t->link_rxq[t->link_rxq_head] = b; t->link_rxq_head = next;
    return 1;
}
int tg_link_polling(const TamaGo *t, uint64_t cycles) { return t->link_polls && t->cycles - t->link_poll_cycle < cycles; }

void tg_insert_figure(TamaGo *t, tg_figure_read_fn rd_fn, void *user, uint32_t size, int cd) {
    t->figure_read = rd_fn; t->figure_user = user; t->figure_size = size; t->figure_cd = cd; t->figure_in = 1;
    wake_event(t, 2);
}
void tg_remove_figure(TamaGo *t) { t->figure_in = 0; wake_event(t, 2); }

void tg_run(TamaGo *t, uint32_t cycles) {
    uint64_t end = t->cycles + cycles;
    t->stop = 0;
    while (t->cycles < end && !t->stop && !t->crashed) {
        uint64_t next;
        if (t->sleeping) {                               /* the clock is stopped: only the 32 kHz time bases run */
            if (t->wake_req) {
                uint8_t ev = t->wake_req & t->reg[0x07];
                t->wake_req = 0;
                if (ev) { t->reg[0x08] |= ev; t->sleeping = 0; continue; }
            }
            next = t->tbl_next < end ? t->tbl_next : end;
            if (t->cycles < next) t->cycles = next;
            t->tsync = t->cycles;                        /* the timers stand still while the CPU sleeps */
            while (t->tbh_next <= t->cycles) t->tbh_next += TBH_PERIOD;
            while (t->fp_next <= t->cycles) t->fp_next += TG_CLOCK_HZ / 64;
            while (t->t2k_next <= t->cycles) t->t2k_next += T2K_PERIOD;
            while (t->t8k_next <= t->cycles) t->t8k_next += T8K_PERIOD;
            if (t->cycles >= t->tbl_next) { t->tbl_next += TBL_PERIOD; fire_irq(t, 13); }
            if (!(pending_irq(t) && !t->i)) continue;    /* nothing wakes the CPU yet */
            next = 0;                                    /* woken: one instruction (it takes the interrupt), then the checks again */
        } else {
            t->wake_req = 0;
            if (t->cycles >= t->tbh_next) { t->tbh_next += TBH_PERIOD; fire_irq(t, 12); }
            if (t->cycles >= t->tbl_next) { t->tbl_next += TBL_PERIOD; fire_irq(t, 13); }
            if (t->cycles >= t->fp_next) { t->fp_next += TG_CLOCK_HZ / 64; fire_irq(t, 7); }
            if (t->cycles >= t->t2k_next) { t->t2k_next += T2K_PERIOD; fire_irq(t, 3); }
            if (t->cycles >= t->t8k_next) { t->t8k_next += T8K_PERIOD; fire_irq(t, 4); }
            /* run straight on to the next time-base event (the timers inside step() raise their own interrupts) */
            next = end;
            if (t->tbh_next < next) next = t->tbh_next;
            if (t->tbl_next < next) next = t->tbl_next;
            if (t->fp_next < next) next = t->fp_next;
            if (t->t2k_next < next) next = t->t2k_next;
            if (t->t8k_next < next) next = t->t8k_next;
            uint64_t h = timers_horizon(t);
            if (h < next) next = h;
        }
        run_batch(t, next);
    }
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* display                                                                                                           */

static const uint16_t LCD_ROW[TG_LCD_H] = {
    0x0C0, 0x0CC, 0x0D8, 0x0E4, 0x0F0, 0x0FC, 0x108, 0x114, 0x120, 0x12C, 0x138, 0x144, 0x150, 0x15C, 0x168, 0x174,
    0x0B4, 0x0A8, 0x09C, 0x090, 0x084, 0x078, 0x06C, 0x060, 0x054, 0x048, 0x03C, 0x030, 0x024, 0x018, 0x00C };

void tg_render(const TamaGo *t, uint8_t *px) {
    for (int y = 0; y < TG_LCD_H; y++) {
        const uint8_t *row = t->dram + LCD_ROW[y];
        for (int x = 0; x < TG_LCD_W; x += 4) {
            uint8_t d = *row++;
            px[y * TG_LCD_W + x + 0] = (d >> 6) & 3;
            px[y * TG_LCD_W + x + 1] = (d >> 4) & 3;
            px[y * TG_LCD_W + x + 2] = (d >> 2) & 3;
            px[y * TG_LCD_W + x + 3] = d & 3;
        }
    }
}

void tg_icons(const TamaGo *t, uint8_t *ic) {
    int a = 4, b = 0;
    for (int g = 0; g < TG_ICONS; g++) {
        ic[g] = (t->dram[a] >> b) & 3;
        if ((b -= 2) < 0) { b = 6; a++; }
    }
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* saved state                                                                                                       */

#define TG_STATE_MAGIC 0x31304754u   /* "TG01" */
/* The saved part of the struct: everything before the fast pointers (they are rebuilt), rounded up the way sizeof rounded the struct
 * when it ended there, so saves from before the pointers were added still load. */
#define TG_SAVED_END   offsetof(TamaGo, fixed)
#define TG_SAVED_SIZE  ((TG_SAVED_END + 7u) & ~7u)

uint32_t tg_state_size(void) { return 8 + (uint32_t)TG_SAVED_SIZE; }

void tg_state_save(const TamaGo *t, uint8_t *out) {
    uint32_t head[2] = { TG_STATE_MAGIC, (uint32_t)TG_SAVED_SIZE };
    memcpy(out, head, 8);
    TamaGo copy = *t;
    copy.rom = NULL; copy.figure_read = NULL; copy.figure_user = NULL; copy.on_sound = NULL; copy.log = NULL;
    copy.fixed = NULL; copy.win = NULL; copy.bank_switches = 0; copy.win_buf = NULL; copy.win_valid = 0; copy.tsync = 0; copy.batch_end = 0; copy.idle_pc = 0;
    memcpy(out + 8, &copy, TG_SAVED_SIZE);
}

int tg_state_load(TamaGo *t, const uint8_t *in, uint32_t n) {
    uint32_t head[2];
    if (n < tg_state_size()) return 0;
    memcpy(head, in, 8);
    if (head[0] != TG_STATE_MAGIC || head[1] != TG_SAVED_SIZE) return 0;
    TamaGo keep = *t;
    memcpy(t, in + 8, TG_SAVED_END);
    t->rom = keep.rom; t->rom_len = keep.rom_len; t->fixed_base = keep.fixed_base; t->bank_base = keep.bank_base; t->bank0_base = keep.bank0_base; t->bank_count = keep.bank_count; t->model = keep.model; t->figure_read = keep.figure_read; t->figure_user = keep.figure_user; t->on_sound = keep.on_sound; t->log = keep.log;
    t->fixed = keep.fixed; t->win = NULL; t->bank_switches = 0; t->win_buf = keep.win_buf; t->win_valid = 0; t->tsync = t->cycles;
    t->idle_pc = keep.idle_pc;
    t->bank = (uint8_t)(t->bank % t->bank_count);
    tg_remap(t);
    t->trace_regs = 0;
    /* A Friends saved on CONNECT before 5 December waits for a byte that never finishes going out ($0169 = 1, see the JSR $A548 in step())
     * or coming in (2). Neither is ever set now, so one found here is that game: the byte counts as done and the game's own "nobody
     * there" follows. */
    if (t->model == TG_MODEL_FRIENDS && (t->ram[0x169] & 3)) t->ram[0x169] = 0x10;
    return 1;
}
