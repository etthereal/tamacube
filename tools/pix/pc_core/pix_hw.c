// The SNC7320's hardware blocks and the chips on the Pix's board: a port of pixhw.py (and the register routing of
// pixpc.py) to C, with the same behaviour. README.md has what is known about each block; the comments here only say
// where the C differs in form.
#include <string.h>
#include "pix_internal.h"

// ---------------------------------------------------------------- registers that remember what is written

// pixhw.py keeps a dictionary per block (and pixpc.py one for unmodelled registers); here one table holds them all,
// keyed by address. Every block is rebuilt at power-up, so the table is cleared then.
static uint32_t slot(uint32_t a) { return (a * 2654435761u) >> 21; }     // 11 bits: IO_SLOTS = 2048

uint32_t io_get(uint32_t a) {
    for (uint32_t i = slot(a);; i = (i + 1) & (IO_SLOTS - 1)) {
        if (M.io_key[i] == a) return M.io_val[i];
        if (!M.io_key[i]) return 0;
    }
}

void io_set(uint32_t a, uint32_t v) {
    for (uint32_t i = slot(a);; i = (i + 1) & (IO_SLOTS - 1)) {
        if (M.io_key[i] == a) { M.io_val[i] = v; return; }
        if (!M.io_key[i]) {
            if (!v) return;                                      // reads as 0 already
            if (M.io_used >= IO_SLOTS * 3 / 4) { M.io_lost++; return; }
            M.io_key[i] = a; M.io_val[i] = v; M.io_used++;
            return;
        }
    }
}

void io_clear(void) {
    memset(M.io_key, 0, sizeof M.io_key);
    memset(M.io_val, 0, sizeof M.io_val);
    M.io_used = 0;
}

uint32_t hw_cpu_hz(void) {          // pixhw.cpu_hz: from the 1 ms SysTick reload (96 or 162 MHz; the timers count at it)
    uint64_t rvr = arm_systick_rvr();
    return rvr ? (uint32_t)((rvr + 1) * 1000) : 96000000u;
}

// ---------------------------------------------------------------- the clock chip (PCF8563 behaviour)

#define TPS ((int64_t)PIX_TICKS_PER_SECOND)

static int64_t floordiv(int64_t a, int64_t b) { int64_t q = a / b; return (a % b && (a < 0) != (b < 0)) ? q - 1 : q; }
static int bcd(int n) { return (n / 10) << 4 | n % 10; }
static int unbcd(int v) { return (v >> 4) * 10 + (v & 15); }

typedef struct { int year, mon, mday, hour, min, sec, wday; } Civil;     // wday: Monday = 0, like Python's tm_wday

static Civil civil(int64_t secs) {           // as time.gmtime
    Civil c;
    int64_t days = floordiv(secs, 86400), s = secs - days * 86400;
    c.hour = (int)(s / 3600); c.min = (int)(s / 60 % 60); c.sec = (int)(s % 60);
    c.wday = (int)(((days + 3) % 7 + 7) % 7);
    int64_t z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097, doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    c.mday = (int)(doy - (153 * mp + 2) / 5 + 1);
    c.mon = (int)(mp < 10 ? mp + 3 : mp - 9);
    c.year = (int)(yoe + era * 400 + (c.mon <= 2));
    return c;
}

static int64_t days_from_civil(int64_t y, int m, int d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400;
    int64_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static int64_t rtc_time(void) { return M.clock + M.rtc.offset; }

static void rtc_timer(void) {           // moves the countdown on; sets 'ran out' when it reaches zero
    Rtc *r = &M.rtc;
    if (!r->has_timer_from || !(r->regs[0x0e] & 0x80) || !r->regs[0x0f]) return;
    int64_t n = r->regs[0x0f];
    static const int64_t per[4] = {TPS / 4096, TPS / 64, TPS, 60 * TPS};     // 4096 Hz, 64 Hz, 1 Hz, 1/60 Hz
    int64_t period = n * per[r->regs[0x0e] & 3], d = M.clock - r->timer_from;
    if (d >= period) {
        r->regs[1] |= 0x04;
        r->timer_from += period * (d / period);
    }
}

static void rtc_alarm(void) {           // the alarm, compared once per minute of the chip's time
    Rtc *r = &M.rtc;
    int64_t t = rtc_time(), minute = floordiv(t, 60 * TPS);
    if (r->has_alarm_checked && minute == r->alarm_checked) return;
    r->has_alarm_checked = 1; r->alarm_checked = minute;
    Civil c = civil(floordiv(t, TPS));
    int now[4] = {bcd(c.min), bcd(c.hour), bcd(c.mday), (c.wday + 1) % 7};
    int used = 0, all = 1;
    for (int i = 0; i < 4; i++)
        if (!(r->regs[9 + i] & 0x80)) { used = 1; if ((r->regs[9 + i] & 0x7f) != now[i]) all = 0; }
    if (used && all) r->regs[1] |= 0x08;
}

int hw_rtc_interrupt(void) {
    rtc_timer(); rtc_alarm();
    uint8_t f = M.rtc.regs[1];
    return ((f & 0x04) && (f & 0x01)) || ((f & 0x08) && (f & 0x02));
}

// pix_wake_frames: the frames until hw_rtc_interrupt() would first be true, if nothing writes to the chip meanwhile.
// pix_frame() moves the clock on by a frame and then asks, so frame k (k = 1 for the next call) sees clock + k frames.
static int64_t frames_until(int64_t ticks) {    // the first k >= 1 with clock + k * frame >= ticks
    int64_t d = ticks - M.clock;
    if (d <= PIX_FRAME_TICKS) return 1;
    return (d + PIX_FRAME_TICKS - 1) / PIX_FRAME_TICKS;
}

int64_t pix_wake_frames(void) {
    Rtc *r = &M.rtc;
    if (M.power_on) return 0;
    uint8_t f = r->regs[1];
    if (((f & 0x04) && (f & 0x01)) || ((f & 0x08) && (f & 0x02))) return 1;
    int64_t best = -1;
    if ((f & 0x01) && r->has_timer_from && (r->regs[0x0e] & 0x80) && r->regs[0x0f]) {      // the countdown
        static const int64_t per[4] = {TPS / 4096, TPS / 64, TPS, 60 * TPS};
        int64_t period = r->regs[0x0f] * per[r->regs[0x0e] & 3], d = M.clock - r->timer_from;
        int64_t due = r->timer_from + (d >= period ? period * (d / period) : 0) + period;   // where rtc_timer will next set the flag
        if (d >= period) due = M.clock;                                                   // already ran out: the next frame
        best = frames_until(due);
    }
    int used = 0;
    for (int i = 0; i < 4; i++) if (!(r->regs[9 + i] & 0x80)) used = 1;
    if ((f & 0x02) && used) {                   // the alarm: the first minute (compared at its first frame) that matches
        int64_t t = rtc_time(), m = floordiv(t, 60 * TPS);
        if (r->has_alarm_checked && m == r->alarm_checked) m++;
        for (int64_t k = 0; k < 32 * 24 * 60; k++, m++) {
            Civil c = civil(m * 60);
            int now[4] = {bcd(c.min), bcd(c.hour), bcd(c.mday), (c.wday + 1) % 7}, all = 1;
            for (int i = 0; i < 4; i++) if (!(r->regs[9 + i] & 0x80) && (r->regs[9 + i] & 0x7f) != now[i]) all = 0;
            if (!all) continue;
            int64_t fr = frames_until(m * 60 * TPS - r->offset);
            if (best < 0 || fr < best) best = fr;
            break;
        }
    }
    return best;
}

static void rtc_start(int reading) {
    Rtc *r = &M.rtc;
    r->first = !reading;
    rtc_timer(); rtc_alarm();
    if (reading) {
        Civil c = civil(floordiv(rtc_time(), TPS));
        r->regs[2] = (uint8_t)bcd(c.sec); r->regs[3] = (uint8_t)bcd(c.min); r->regs[4] = (uint8_t)bcd(c.hour);
        r->regs[5] = (uint8_t)bcd(c.mday); r->regs[6] = (uint8_t)((c.wday + 1) % 7); r->regs[7] = (uint8_t)bcd(c.mon);
        r->regs[8] = (uint8_t)bcd(c.year % 100);
    }
}

static int rtc_write(int b) {
    Rtc *r = &M.rtc;
    if (r->first) { r->ptr = b & 15; r->first = 0; return 1; }
    r->regs[r->ptr] = (uint8_t)b;
    if (r->ptr == 0x0e || r->ptr == 0x0f) { r->has_timer_from = 1; r->timer_from = M.clock; }
    if (r->ptr >= 2 && r->ptr <= 8) r->setting = 1;
    r->ptr = (r->ptr + 1) & 15;
    return 1;
}

static int rtc_read(void) {
    Rtc *r = &M.rtc;
    int b = r->regs[r->ptr];
    r->ptr = (r->ptr + 1) & 15;
    return b;
}

static void rtc_stop(void) {            // the program set the time: keep it as an offset to the clock
    Rtc *r = &M.rtc;
    if (!r->setting) return;
    r->setting = 0;
    const uint8_t *g = r->regs;
    int mon = unbcd(g[7] & 0x1f);
    if (mon < 1 || mon > 12) return;    // what the reference's time conversion refuses
    int64_t days = days_from_civil(2000 + unbcd(g[8]), mon, 1) + unbcd(g[5] & 0x3f) - 1;
    int64_t secs = ((days * 24 + unbcd(g[4] & 0x3f)) * 60 + unbcd(g[3] & 0x7f)) * 60 + unbcd(g[2] & 0x7f);
    r->offset = secs * TPS - M.clock;
    r->has_alarm_checked = 0;
}

// ---------------------------------------------------------------- the camera chip's registers (GC0308)

static void sensor_start(int reading) { M.sensor.first = !reading; }
static int sensor_write(int b) {
    Sensor *s = &M.sensor;
    if (s->first) { s->ptr = b; s->first = 0; }
    else { s->regs[s->ptr] = (uint8_t)b; s->ptr = (s->ptr + 1) & 0xff; }
    return 1;
}
static int sensor_read(void) {
    Sensor *s = &M.sensor;
    int v = s->ptr == 0 ? 0x9b : s->regs[s->ptr];
    s->ptr = (s->ptr + 1) & 0xff;
    return v;
}

// ---------------------------------------------------------------- I2C

static int i2c_device(int bus, int addr) {
    if (bus == 0 && addr == 0x21) return DEV_SENSOR;
    if (bus == 1 && addr == 0x51) return DEV_RTC;
    return -1;
}
static void dev_start(int d, int reading) { if (d == DEV_RTC) rtc_start(reading); else sensor_start(reading); }
static int dev_write(int d, int b) { return d == DEV_RTC ? rtc_write(b) : sensor_write(b); }
static int dev_read(int d) { return d == DEV_RTC ? rtc_read() : sensor_read(); }
static void dev_stop(int d) { if (d == DEV_RTC) rtc_stop(); }

static uint32_t i2c_rd(int n, uint32_t a) {
    I2C *b = &M.i2c[n];
    switch (a & 0xffc) { case 0: return b->ctrl; case 4: return b->stat; case 0xc: return b->rx; }
    return io_get(a);
}

static void i2c_wr(int n, uint32_t a, uint32_t v) {
    I2C *b = &M.i2c[n];
    uint32_t off = a & 0xffc;
    if (off == 0) {
        b->ctrl = v & ~0x36u;
        if (v & 0x20) { b->phase = PH_ADDRESS; b->stat = 0x30; }
        if ((v & 0x06) && b->phase == PH_READ) { b->rx = b->dev >= 0 ? (uint32_t)dev_read(b->dev) & 0xff : 0xff; b->stat = 0x21; }
        if (v & 0x10) { if (b->dev >= 0) dev_stop(b->dev); b->dev = -1; b->phase = PH_IDLE; b->stat = 0x08; }
    } else if (off == 8) {
        if (b->phase == PH_ADDRESS) {
            b->dev = i2c_device(n, (v >> 1) & 0x7f);
            if (b->dev < 0) { b->stat = 0x24; b->phase = PH_IDLE; }
            else { dev_start(b->dev, v & 1); b->stat = 0x22; b->phase = (v & 1) ? PH_READ : PH_WRITE; }
        } else if (b->phase == PH_WRITE) {
            b->stat = dev_write(b->dev, v & 0xff) ? 0x22 : 0x24;
        }
    } else io_set(a, v);
}

// ---------------------------------------------------------------- the LCD panel behind the display interface

// Only its state: the picture comes from the picture unit, never from the panel, so its pixels are counted, not kept.
static void panel_command(int c) {
    Panel *p = &M.panel;
    p->cmd = (uint32_t)c; p->nargs = 0; p->has_half = 0;
    p->rd = 0;
    if (c == 0x2c) { p->x = p->x0; p->y = p->y0; p->frames++; }
    else if (c == 0x2e) { p->rd = 1; p->rd_k = -1; p->rd_x = p->x0; p->rd_y = p->y0; p->row_y = -1; }
    else if (c == 0x29) p->on = 1;
    else if (c == 0x28) p->on = 0;
}

// A byte read from the panel: its memory after 0x2E (a dummy first, then R G B of each pixel, 6 bits in bits 7:2), else 0.
// The memory is the picture unit's picture, pixel (x, y) at column 2 + x, row 1 + y, a row as it is when the read reaches it.
static int panel_read(void) {
    Panel *p = &M.panel;
    if (!p->rd) return 0;
    if (p->rd_k < 0) { p->rd_k = 0; return 0; }
    int px = (int)p->rd_x - 2, py = (int)p->rd_y - 1, v = 0;
    if (px >= 0 && px < PIX_W && py >= 0 && py < PIX_H) {
        if (p->row_y != py) { ppu_row565(py, p->row); p->row_y = py; }
        uint32_t c = p->row[px];
        v = (int)(p->rd_k == 0 ? ((c >> 11) << 1 | c >> 15) : p->rd_k == 1 ? (c >> 5 & 63) : ((c & 31) << 1 | (c >> 4 & 1))) << 2;
    }
    if (++p->rd_k == 3) {
        p->rd_k = 0;
        if (++p->rd_x > p->x1) { p->rd_x = p->x0; if (++p->rd_y > p->y1) p->rd_y = p->y0; }
    }
    return v;
}

static void panel_data(int b) {
    Panel *p = &M.panel;
    if (p->cmd == 0x2c) {
        if (!p->has_half) { p->half = (uint32_t)b; p->has_half = 1; return; }
        p->has_half = 0;
        p->pixels++;
        p->x++;
        if (p->x > p->x1) { p->x = p->x0; p->y++; if (p->y > p->y1) p->y = p->y0; }
        return;
    }
    if (p->nargs < 16) p->args[p->nargs++] = (uint8_t)b;
    if (p->cmd == 0x2a && p->nargs == 4) { p->x0 = p->args[0] << 8 | p->args[1]; p->x1 = p->args[2] << 8 | p->args[3]; }
    else if (p->cmd == 0x2b && p->nargs == 4) { p->y0 = p->args[0] << 8 | p->args[1]; p->y1 = p->args[2] << 8 | p->args[3]; }
}

#define DISP 0x40050000u

static void display_wr(uint32_t a, uint32_t v) {
    uint32_t off = a & 0xffc;
    if (off == 0xc0 && (v & 1)) {
        uint32_t d = io_get(DISP + 0xc8), n = ((v >> 3) & 3) + 1;
        if (v & 4) {
            for (uint32_t i = 0; i < n; i++) {
                int b = (int)((d >> (8 * (n - 1 - i))) & 0xff);
                if (v & 2) panel_data(b); else panel_command(b);
            }
        } else {
            uint32_t r = 0;
            for (uint32_t i = 0; i < n; i++) r = r << 8 | (uint32_t)panel_read();
            io_set(DISP + 0xc8, r);
        }
        v &= ~1u;
    }
    if (off == 0x54) v &= ~0x8000u;         // a copy inside the unit: done at once
    if (off == 0xb4) { io_set(a, io_get(a) & ~v); return; }     // interrupt flags: write 1 to clear
    io_set(a, v);
}

// ---------------------------------------------------------------- timers

// x / d and x % d for a 64-bit x that mostly grows a little between calls: from the last answer for the same slot, with
// 32-bit arithmetic (the 64-bit division is a slow library call on the board, and the timers are read often). Exact.
static struct { uint64_t x, q; uint32_t d, r; } dm_cache[8];
static uint64_t divmod_cached(int slot, uint64_t x, uint32_t d, uint32_t *rem) {
    if (d && d == dm_cache[slot].d && x >= dm_cache[slot].x && x - dm_cache[slot].x < 0x80000000u) {
        uint32_t t = dm_cache[slot].r + (uint32_t)(x - dm_cache[slot].x);
        if (t >= dm_cache[slot].r) {                        // no carry out of 32 bits
            uint64_t q = dm_cache[slot].q + t / d;
            dm_cache[slot].x = x; dm_cache[slot].q = q; dm_cache[slot].r = t % d;
            if (rem) *rem = t % d;
            return q;
        }
    }
    uint64_t q = x / d;
    dm_cache[slot].x = x; dm_cache[slot].q = q; dm_cache[slot].d = d; dm_cache[slot].r = (uint32_t)(x - q * d);
    if (rem) *rem = dm_cache[slot].r;
    return q;
}

static uint64_t timer_count(int n) {
    Timer *t = &M.timer[n];
    if (!t->running) return t->base;
    uint64_t d = (uint64_t)io_get(0x40000000u + 0x1000u * n + 8) + 1;
    if (d > 0xffffffffu) return t->base + (arm_cycles() - t->t0) / d;
    return t->base + divmod_cached(n & 3, arm_cycles() - t->t0, (uint32_t)d, 0);
}

static uint32_t timer_rd(int n, uint32_t a) {
    uint32_t base = 0x40000000u + 0x1000u * (uint32_t)n;
    if ((a & 0xffc) == 4) {
        uint64_t c = timer_count(n), m = io_get(base + 0x18);
        if ((io_get(base + 0x14) & 2) && m) {
            if (m == 0xffffffffu) c %= m + 1;
            else { uint32_t rm; divmod_cached(4 + (n & 3), c, (uint32_t)(m + 1), &rm); c = rm; }
        }
        return (uint32_t)(c & 0xffff);
    }
    return io_get(a);
}

static void timer_wr(int n, uint32_t a, uint32_t v) {
    Timer *t = &M.timer[n];
    uint32_t off = a & 0xffc, given = v;
    int was = (int)(io_get(a & ~0xfffu) & 1);
    if (off == 0) {
        if (v & 2) { t->base = 0; t->t0 = arm_cycles(); v &= ~2u; }
        if ((int)(v & 1) != t->running) { t->base = timer_count(n); t->t0 = arm_cycles(); t->running = (int)(v & 1); }
    } else if (off == 4) { t->base = v; t->t0 = arm_cycles(); }
    io_set(a, v);
    if (n == 6) snd_timer6_write(off, given, was);     // the speaker listens to timer 6 (pixhw.Speaker)
}

// ---------------------------------------------------------------- flash controller, analogue converter, RAM controller

void flash_erase(uint32_t at, uint32_t n);      // pix_machine.c

#define FLASHCTL 0x40022000u
static void flashctl_wr(uint32_t a, uint32_t v) {
    if ((a & 0xffc) == 4) {
        uint32_t size = (v & 0x400) ? 0x1000 : (v & 0x200) ? 0x10000 : (v & 0x100) ? PIX_FLASH_BYTES : 0;
        if (size) {
            uint32_t at = (uint32_t)(((((uint64_t)io_get(FLASHCTL + 8) << 16) | io_get(FLASHCTL + 0xc)) << 1) & 0xffffff) & ~(size - 1);
            flash_erase(at, size);
            M.erases++;
        }
        if (v & 0x4000) io_set(FLASHCTL + 0x14, 0);
        v &= ~0x5f02u;
    }
    io_set(a, v);
}

#define ADC 0x4003a000u
static uint32_t adc_rd(uint32_t a) {
    if ((a & 0xffc) == 8) arm_line(9, 0);       // collecting the result drops the interrupt
    return io_get(a);
}
static void adc_wr(uint32_t a, uint32_t v) {
    if ((a & 0xffc) == 4 && (v & 1)) {
        uint32_t ch = io_get(ADC) >> 13 & 7;
        io_set(ADC + 8, (uint32_t)(M.adc_level[ch] & 0x3ff) << 6);
        v &= ~1u;
        arm_line(9, 1);                         // the result is collected in interrupt 9
    }
    io_set(a, v);
}

static uint32_t dram_forced(uint32_t off) {    // pixhw.DRAM_READY
    switch (off) { case 0x00: return 0x00020000; case 0x18: return 0x03000000; case 0xe0: return 0x00000002; case 0xec: return 0x80000000; }
    return 0;
}

// ---------------------------------------------------------------- the camera interface (0x40025000)

#define CAP 0x40025000u
// The sensor's frames a second: CAM_FPS unless the host asked for another rate (pix_camera_fps). A host setting, not machine
// state: a host whose camera is a still picture loses nothing with fewer frames, and every frame costs it the lines' copies,
// 120 interrupts and the scaler's work. The reference (pixhw.py) and every check run at CAM_FPS.
static uint32_t cam_fps = CAM_FPS;
void hw_camera_fps(int fps) { cam_fps = fps >= 1 && fps <= CAM_FPS ? (uint32_t)fps : CAM_FPS; }

static int cap_on(void) { return (io_get(CAP) & 0x8000) && (io_get(CAP + 0x118) & 1); }

static void cap_wr(uint32_t a, uint32_t v) {
    uint32_t off = a & 0xffc;
    if (off == 4) M.cap.ptr = v;
    if (off == 0x118 && (v & 1) && !(io_get(CAP + 0x118) & 1)) { M.cap.line = 0; M.cap.has_started = 0; }
    io_set(a, v);
}

// pixhw.Capture._line. With 8-line strips (+0 bit 9) a strip holds Y Cb Cr 4:2:2 MCUs, as the JPEG blocks take them (README
// "Download codes": the code reader reads them so): line r of the strip is row r of each 16 x 8 piece's four 8 x 8 blocks
// (Y left, Y right, Cb, Cr) at piece * 256 + block * 64 + r * 8; else the lines one after another.
static void cap_line(void) {
    Capture *c = &M.cap;
    uint64_t n = (uint64_t)(io_get(CAP + 0x10) ? io_get(CAP + 0x10) : PIX_CAM_W) * 2, at = c->line * n;
    if (M.camera && at + n <= CAM_BYTES) {
        if ((io_get(CAP) & 0x200) && !(n % 32)) {
            uint32_t base = c->ptr - (uint32_t)((c->line & 7) * n), r8 = (uint32_t)(c->line & 7) * 8;
            const uint8_t *ln = M.camera + at;
            for (uint32_t p = 0; p < n / 32; p++) {
                const uint8_t *q = ln + 32 * p;
                uint8_t b[4][8];
                for (int j = 0; j < 8; j++) { b[0][j] = q[2 * j]; b[1][j] = q[16 + 2 * j]; b[2][j] = q[4 * j + 1]; b[3][j] = q[4 * j + 3]; }
                uint32_t to = base + 256 * p + r8;
                for (int k = 0; k < 4; k++) arm_write(to + 64 * (uint32_t)k, b[k], 8);
            }
        } else arm_write(c->ptr, M.camera + at, (uint32_t)n);
    }
    c->ptr += (uint32_t)n; c->line++;
    arm_irq(11, 1);
    if (c->line * n >= io_get(CAP + 0x114)) {
        io_set(CAP + 0x118, io_get(CAP + 0x118) & ~1u);
        c->frames++; c->line = 0; c->has_started = 0;
        arm_irq(10, 1);
    }
}

static uint64_t cap_due(uint64_t now) {         // the cycle at which the next line is due
    Capture *c = &M.cap;
    uint64_t period = hw_cpu_hz() / (cam_fps * CAM_LINES);
    if (!c->has_started) {
        uint64_t whole = period * CAM_LINES, t = c->has_frame_at ? c->frame_at : now;
        if (t < now && whole) t += (now - t + whole - 1) / whole * whole;
        c->frame_at = c->started = t; c->has_frame_at = c->has_started = 1;
    }
    return c->started + c->line * period;
}

// pixhw.Capture.run: runs the CPU for `cycles`, sending the sensor's lines on time while the interface is on.
int hw_capture_run(uint64_t cycles) {
    uint64_t end = arm_cycles() + cycles;
    for (;;) {
        uint64_t now = arm_cycles();
        if (now >= end) return 0;
        if (!cap_on()) return arm_run(end - now);
        uint64_t due = cap_due(now);
        if (due >= end) return arm_run(end - now);
        if (due > now) { int why = arm_run(due - now); if (why) return why; }
        if (cap_on()) cap_line();
    }
}

// ---------------------------------------------------------------- the scaler (0x40026000)

// pixhw.Scaler does its colour conversion in numpy float32. Here the same arithmetic is done on integers in units of
// 2^-26, rounding each step as float32 would (to 24 significant bits, ties to even), so the result is bit for bit the same.
#define K_1402 94086624LL               // float32(1.402) * 2^26, exact
#define K_0344 23085450LL
#define K_0714 47915728LL
#define K_1772 118916904LL

static int64_t f32(int64_t v) {
    uint64_t m = v < 0 ? (uint64_t)-v : (uint64_t)v;
    if (m < (1u << 24)) return v;
    int top = 63;
    while (!(m >> top)) top--;
    int drop = top - 23;
    uint64_t low = m & ((1ull << drop) - 1), half = 1ull << (drop - 1);
    m -= low;
    if (low > half || (low == half && (m >> drop) & 1)) m += 1ull << drop;
    return v < 0 ? -(int64_t)m : (int64_t)m;
}

static int clip8(int64_t v) { return v < 0 ? 0 : v > (255LL << 26) ? 255 : (int)(v >> 26); }

static uint16_t yuv565_exact(int y, int cb, int cr) {      // cb, cr already less 128
    int64_t Y = (int64_t)y << 26;
    int r = clip8(f32(Y + f32(K_1402 * cr)));
    int g = clip8(f32(f32(Y - f32(K_0344 * cb)) - f32(K_0714 * cr)));
    int b = clip8(f32(Y + f32(K_1772 * cb)));
    return (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | b >> 3);
}

// The same conversion from tables (13 November). The arithmetic above costs a few thousand host instructions a pixel on a
// 32-bit chip (64-bit shifts in a loop, five times), and the camera view asks for 27648 pixels a camera frame. With y a
// whole number red and blue are exactly clip(y + floor(k c)); green is clip(y + floor(-0.344 cb - 0.714 cr)) except for 38
// (cb, cr) pairs whose sum lies so near a whole number that float32's rounding decides, y by y: those have green listed
// for every y. pix_yuv_tab.h is made, and checked against numpy float32 for all 2^24 inputs, by gen_yuv.py; pix_test_yuv
// and pix_test_yuv_exact give both ways for every input (the same). What depends on the chroma pair is worked out once
// a pair (YuvPair), so a pixel is three table reads.
#include "pix_yuv_tab.h"

typedef struct { int32_t r, g, b; const uint8_t *gs; } YuvPair;

static const uint8_t *yuv_listed(uint32_t cb, uint32_t cr) {       // green for every y if the pair is one of the 38, else 0
    uint32_t key = cb << 8 | cr;
    int lo = 0, hi = YUV_PAIRS - 1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        if (YUV_KEYS[mid] == key) return YUV_GS[mid];
        if (YUV_KEYS[mid] < key) lo = mid + 1; else hi = mid - 1;
    }
    return 0;
}

static inline void yuv_pair(YuvPair *p, uint32_t cb, uint32_t cr) {      // cb, cr: the camera's bytes (not less 128)
    p->r = YUV_FR[cr] + 256; p->b = YUV_FB[cb] + 256; p->g = ((YUV_GA[cb] + YUV_GC[cr]) >> 16) + 256;
    p->gs = YUV_HAS[cb] ? yuv_listed(cb, cr) : 0;
}

static inline uint16_t yuv_px(const YuvPair *p, uint32_t y) {
    uint32_t g = p->gs ? (uint32_t)(p->gs[y] >> 2) << 5 : YUV_CG[y + p->g];
    return (uint16_t)(YUV_CR[y + p->r] | g | YUV_CB[y + p->b]);
}

static uint16_t yuv565(int y, int cb, int cr) {            // cb, cr: the camera's bytes (not less 128)
    YuvPair p;
    yuv_pair(&p, (uint32_t)cb, (uint32_t)cr);
    return yuv_px(&p, (uint32_t)y);
}

void hw_test_yuv(uint16_t *out, int exact) {    // every Y, Cb, Cr: for checking against numpy, and the two ways against each other
    for (int y = 0; y < 256; y++)
        for (int cb = 0; cb < 256; cb++)
            for (int cr = 0; cr < 256; cr++)
                out[(y << 16) | (cb << 8) | cr] = exact ? yuv565_exact(y, cb - 128, cr - 128) : yuv565(y, cb, cr);
}

#define SC 0x40026000u
static int sc_in(uint64_t at) { return at < CAM_BYTES ? M.sc.inp[at] : 0; }

// Scaler mode 2's input as it comes in (pixhw.mcu_strip): a transfer of 16 w bytes (w a multiple of 16) is one 8-line strip
// of w pixels in Y Cb Cr 4:2:2 MCU order (per 16 x 8 piece 64 Y left, 64 Y right, 64 Cb, 64 Cr, each block row by row);
// it goes into the input as raster lines of Y Cb Y Cr, only its first k bytes (the rest is dropped). Other lengths are taken
// as they are. mapped = 0: the source is not memory and reads as zeros.
static void sc_take(uint8_t *to, uint32_t src, uint32_t n, uint64_t k, int mapped) {
    if (!k) return;
    if (!mapped) { memset(to, 0, (size_t)k); return; }
    if (n % 256) { arm_read(src, to, (uint32_t)k); return; }
    uint32_t w = n / 16;
    uint8_t b[256], ln[32];
    for (uint32_t p = 0; p < w / 16; p++) {
        arm_read(src + 256 * p, b, 256);
        for (uint32_t r = 0; r < 8; r++) {
            uint64_t o = (uint64_t)r * 2 * w + 32 * p;
            if (o >= k) continue;
            for (int j = 0; j < 8; j++) {
                ln[2 * j] = b[8 * r + j]; ln[16 + 2 * j] = b[64 + 8 * r + j];
                ln[4 * j + 1] = b[128 + 8 * r + j]; ln[4 * j + 3] = b[192 + 8 * r + j];
            }
            memcpy(to + o, ln, (size_t)(k - o < 32 ? k - o : 32));
        }
    }
}

// Which input pixel each output pixel of a line takes (x * iw / ow), kept from call to call: a 64-bit division a pixel
// otherwise. Not machine state: made again whenever the two widths are not the ones it was made for.
#define SC_XMAP 1024
static uint16_t sc_xmap[SC_XMAP];
static uint32_t sc_xmap_iw, sc_xmap_ow;

static void sc_output(void) {
    Scaler *s = &M.sc;
    uint32_t dst = s->pend_dst, n = s->pend_n;
    uint64_t iw = io_get(SC + 0x50) ? io_get(SC + 0x50) : PIX_CAM_W, ih = io_get(SC + 0x54) ? io_get(SC + 0x54) : PIX_CAM_H;
    uint64_t ow = io_get(SC + 0x2c) ? io_get(SC + 0x2c) : 192, oh = io_get(SC + 0x30) ? io_get(SC + 0x30) : 144;
    uint64_t lines = n / (2 * ow);
    if (lines < 1) lines = 1;
    uint64_t last = s->out_line + lines < oh ? s->out_line + lines : oh;
    uint64_t need = (last * ih + oh - 1) / oh;
    if (need > ih) need = ih;
    if (s->inp_len < need * iw * 2) return;         // wait for more input
    uint8_t buf[256];
    uint64_t done = 0;
    int failed = 0;
    // The usual case the short way: the line's pixels from the table of input columns, the chroma work once a pair. The
    // same bytes in the same pieces as the loop below it, which stays for widths the table does not hold and for a line
    // that reaches past the kept input (those bytes read as 0).
    int quick = ow <= SC_XMAP && iw <= 0xffff && !(iw & 1);
    if (quick && (sc_xmap_iw != iw || sc_xmap_ow != ow)) {
        for (uint32_t x = 0; x < ow; x++) sc_xmap[x] = (uint16_t)(x * (uint32_t)iw / (uint32_t)ow);
        sc_xmap_iw = (uint32_t)iw; sc_xmap_ow = (uint32_t)ow;
    }
    for (uint64_t y = s->out_line; y < last && done < n && !failed; y++) {
        uint64_t row = (y * ih / oh) * iw * 2;
        if (quick && row + iw * 2 <= CAM_BYTES) {
            const uint8_t *in = s->inp + row;
            const uint32_t w = (uint32_t)ow;
            uint32_t pair = 0xffffffffu;
            YuvPair pp;
            for (uint32_t x = 0; x < w && done < n && !failed;) {
                uint32_t k = 0;
                for (; x < w && k < sizeof buf; x++, k += 2) {
                    const uint32_t sx = sc_xmap[x];
                    if ((sx >> 1) != pair) { pair = sx >> 1; yuv_pair(&pp, in[4 * pair + 1], in[4 * pair + 3]); }
                    const uint16_t v = yuv_px(&pp, in[2 * sx]);
                    buf[k] = (uint8_t)v; buf[k + 1] = (uint8_t)(v >> 8);
                }
                if (k > n - done) k = (uint32_t)(n - done);
                failed = arm_write(dst + (uint32_t)done, buf, k);
                done += k;
            }
            continue;
        }
        for (uint64_t x = 0; x < ow && done < n && !failed;) {
            uint32_t k = 0;
            for (; x < ow && k < sizeof buf; x++, k += 2) {
                uint64_t sx = x * iw / ow;
                uint16_t v = yuv565(sc_in(row + 2 * sx), sc_in(row + 4 * (sx / 2) + 1), sc_in(row + 4 * (sx / 2) + 3));
                buf[k] = (uint8_t)v; buf[k + 1] = (uint8_t)(v >> 8);
            }
            if (k > n - done) k = (uint32_t)(n - done);
            failed = arm_write(dst + (uint32_t)done, buf, k);
            done += k;
        }
    }
    memset(buf, 0, sizeof buf);
    while (done < n && !failed) {                   // a transfer longer than the lines: the rest is zeros
        uint32_t k = n - done < sizeof buf ? (uint32_t)(n - done) : (uint32_t)sizeof buf;
        failed = arm_write(dst + (uint32_t)done, buf, k);
        done += k;
    }
    s->out_line = (uint32_t)last;
    s->pending = 0;
    io_set(SC + 0x118, io_get(SC + 0x118) & ~1u);
    arm_irq(51, 1);
    if (s->out_line >= oh) s->frames++;
}

// Mode 3 (pixhw.Scaler._mode3, rgb565_to_mcus): RGB565 strips to Y Cb Cr 4:2:2 in the encoder's order, a 16 x 8 piece
// (256 bytes: Y left, Y right, Cb, Cr, 8 x 8 each) at a time, a pair of pixels at a time.
static void sc_mcu(uint32_t src, uint32_t w, int ok, uint8_t *o) {
    uint8_t px[32];
    for (int y = 0; y < 8; y++) {
        if (ok) arm_read(src + 2 * w * (uint32_t)y, px, 32); else memset(px, 0, 32);
        uint8_t *oy = o + 8 * y, *oc = o + 128 + 8 * y;
        for (int j = 0; j < 8; j++) {
            uint32_t v0 = px[4 * j] | (uint32_t)px[4 * j + 1] << 8, v1 = px[4 * j + 2] | (uint32_t)px[4 * j + 3] << 8;
            int r0 = (int)(v0 >> 11), g0 = (int)(v0 >> 5 & 63), b0 = (int)(v0 & 31);
            int r1 = (int)(v1 >> 11), g1 = (int)(v1 >> 5 & 63), b1 = (int)(v1 & 31);
            r0 = r0 << 3 | r0 >> 2; g0 = g0 << 2 | g0 >> 4; b0 = b0 << 3 | b0 >> 2;
            r1 = r1 << 3 | r1 >> 2; g1 = g1 << 2 | g1 >> 4; b1 = b1 << 3 | b1 >> 2;
            uint8_t *yy = oy + (j < 4 ? 2 * j : 64 + 2 * (j - 4));
            yy[0] = (uint8_t)((77 * r0 + 150 * g0 + 29 * b0 + 128) >> 8);
            yy[1] = (uint8_t)((77 * r1 + 150 * g1 + 29 * b1 + 128) >> 8);
            int r = r0 + r1, g = g0 + g1, b = b0 + b1;
            int cb = (-43 * r - 85 * g + 128 * b + 256 + 65536) >> 9, cr = (128 * r - 107 * g - 21 * b + 256 + 65536) >> 9;
            oc[j] = (uint8_t)(cb > 255 ? 255 : cb);
            oc[64 + j] = (uint8_t)(cr > 255 ? 255 : cr);
        }
    }
}

static void sc_mode3(uint32_t off) {
    Scaler *s = &M.sc;
    if (off == 0x108) {
        s->m3_in = 1; s->m3_src = io_get(SC + 0x100); s->m3_src_n = io_get(SC + 0x104);
        io_set(SC + 0x108, io_get(SC + 0x108) & ~1u);
        arm_irq(50, 1);
    } else {
        s->m3_out = 1; s->m3_dst = (io_get(SC + 0x20) & 0xffff) | (io_get(SC + 0x24) & 0xffff) << 16; s->m3_dst_n = io_get(SC + 0x114);
    }
    if (!s->m3_in || !s->m3_out) return;
    s->m3_in = s->m3_out = 0;
    uint32_t w = io_get(SC + 0x28) ? io_get(SC + 0x28) : 128, n = s->m3_dst_n, done = 0;
    int ok = mem_mapped(s->m3_src, s->m3_src_n);        // pixhw: pix.mem() gives nothing -> zeros
    uint32_t bands = s->m3_src_n / (2 * w) / 8;
    uint8_t buf[256];
    int failed = 0;
    for (uint32_t band = 0; band < bands && done < n && !failed; band++)
        for (uint32_t m = 0; m < w / 16 && done < n && !failed; m++) {
            sc_mcu(s->m3_src + band * 16 * w + 32 * m, w, ok, buf);
            uint32_t k = n - done < 256 ? n - done : 256;
            failed = arm_write(s->m3_dst + done, buf, k);
            done += k;
        }
    memset(buf, 0, sizeof buf);
    while (done < n && !failed) {
        uint32_t k = n - done < sizeof buf ? n - done : (uint32_t)sizeof buf;
        failed = arm_write(s->m3_dst + done, buf, k);
        done += k;
    }
    io_set(SC + 0x118, io_get(SC + 0x118) & ~1u);
    s->m3_strips++;
    arm_irq(51, 1);
}

// Mode 2 without scaling, +0 bit 6 clear (pixhw.Scaler._plain: the album's 0xE100, or 0xE1B0 after the camera): channel 6's input is copied in at once (at most
// CAM_BYTES wait), channel 7 takes as many input bytes as it writes, oldest first, Y Cb Y Cr to RGB565 pixel for pixel.
static void sc_plain(uint32_t off) {
    Scaler *s = &M.sc;
    if (off == 0x108) {
        uint32_t src = (io_get(SC + 0x18) & 0xffff) | (io_get(SC + 0x1c) & 0xffff) << 16, n = io_get(SC + 0x104);
        uint64_t room = s->inp_len < CAM_BYTES ? CAM_BYTES - s->inp_len : 0, k = n < room ? n : room;
        sc_take(s->inp + s->inp_len, src, n, k, mem_mapped(src, n));                  // pixhw: not memory -> zeros
        s->inp_len += k;
        io_set(SC + 0x108, io_get(SC + 0x108) & ~1u);
        arm_irq(50, 1);
    } else {
        s->pending = 1; s->pend_dst = io_get(SC + 0x110); s->pend_n = io_get(SC + 0x114);
    }
    if (!s->pending || s->inp_len < s->pend_n) return;
    uint32_t dst = s->pend_dst, n = s->pend_n, done = 0, pairs = n / 4;
    uint8_t buf[256];
    int failed = 0;
    s->pending = 0;
    for (uint32_t i = 0; i < pairs && !failed;) {
        uint32_t k = 0;
        for (; i < pairs && k < sizeof buf; i++, k += 4) {
            const uint8_t *p = s->inp + 4 * i;
            YuvPair pp;
            yuv_pair(&pp, p[1], p[3]);
            uint16_t v0 = yuv_px(&pp, p[0]), v1 = yuv_px(&pp, p[2]);
            buf[k] = (uint8_t)v0; buf[k + 1] = (uint8_t)(v0 >> 8); buf[k + 2] = (uint8_t)v1; buf[k + 3] = (uint8_t)(v1 >> 8);
        }
        failed = arm_write(dst + done, buf, k);
        done += k;
    }
    memset(buf, 0, sizeof buf);
    while (done < n && !failed) {
        uint32_t k = n - done < sizeof buf ? n - done : (uint32_t)sizeof buf;
        failed = arm_write(dst + done, buf, k);
        done += k;
    }
    memmove(s->inp, s->inp + n, (size_t)(s->inp_len - n));
    s->inp_len -= n;
    io_set(SC + 0x118, io_get(SC + 0x118) & ~1u);
    arm_irq(51, 1);
}

static void sc_wr(uint32_t a, uint32_t v) {
    Scaler *s = &M.sc;
    uint32_t off = a & 0xffc;
    if (off == 0 && (v & 0x8000) && !(io_get(SC) & 0x8000)) { s->inp_len = 0; s->out_line = 0; s->pending = 0; s->m3_in = s->m3_out = 0; }
    if (off == 0 && (io_get(SC) & 0x40) && !(v & 0x40)) {     // bit 6 dropping ends an output transfer waiting for input
        s->inp_len = 0; s->out_line = 0; s->pending = 0; s->m3_in = s->m3_out = 0;
        io_set(SC + 0x118, io_get(SC + 0x118) & ~1u);
    }
    io_set(a, v);
    if (((io_get(SC) >> 12) & 3) == 3 && (off == 0x108 || off == 0x118) && (v & 1)) { sc_mode3(off); return; }
    if ((io_get(SC) & 0x3040) == 0x2000 && (off == 0x108 || off == 0x118) && (v & 1)) { sc_plain(off); return; }
    if (off == 0x108 && (v & 1)) {
        uint32_t src = (io_get(SC + 0x18) & 0xffff) | (io_get(SC + 0x1c) & 0xffff) << 16, len = io_get(SC + 0x104);
        if (mem_mapped(src, len)) {
            // Only the first CAM_BYTES of a frame's input are kept: all a 320 x 240 picture needs. A frame of more
            // (the firmware has not been seen to set one up) would read zeros past that.
            if (s->inp_len < CAM_BYTES) {
                uint64_t k = CAM_BYTES - s->inp_len < len ? CAM_BYTES - s->inp_len : len;
                sc_take(s->inp + s->inp_len, src, len, k, 1);
            }
            s->inp_len += len;
        }
        io_set(SC + 0x108, v & ~1u);
        arm_irq(50, 1);
        if (s->pending) sc_output();
    } else if (off == 0x118 && (v & 1)) {
        s->pending = 1; s->pend_dst = io_get(SC + 0x110); s->pend_n = io_get(SC + 0x114);
        sc_output();
    }
}

// ---------------------------------------------------------------- the JPEG encoder (0x40027000)

// pixhw.JpegEncoder: a baseline scan of 4:2:2 MCUs, integer only. Huffman codes of the standard tables (T.81 Annex K.3),
// (length << 16) | code by symbol.
static const uint32_t HUFF_DC0[12] = {
    0x20000, 0x30002, 0x30003, 0x30004, 0x30005, 0x30006,
    0x4000e, 0x5001e, 0x6003e, 0x7007e, 0x800fe, 0x901fe,
};
static const uint32_t HUFF_AC0[256] = {
    0x4000a, 0x20000, 0x20001, 0x30004, 0x4000b, 0x5001a, 0x70078, 0x800f8,
    0xa03f6, 0x10ff82, 0x10ff83, 0, 0, 0, 0, 0,
    0, 0x4000c, 0x5001b, 0x70079, 0x901f6, 0xb07f6, 0x10ff84, 0x10ff85,
    0x10ff86, 0x10ff87, 0x10ff88, 0, 0, 0, 0, 0,
    0, 0x5001c, 0x800f9, 0xa03f7, 0xc0ff4, 0x10ff89, 0x10ff8a, 0x10ff8b,
    0x10ff8c, 0x10ff8d, 0x10ff8e, 0, 0, 0, 0, 0,
    0, 0x6003a, 0x901f7, 0xc0ff5, 0x10ff8f, 0x10ff90, 0x10ff91, 0x10ff92,
    0x10ff93, 0x10ff94, 0x10ff95, 0, 0, 0, 0, 0,
    0, 0x6003b, 0xa03f8, 0x10ff96, 0x10ff97, 0x10ff98, 0x10ff99, 0x10ff9a,
    0x10ff9b, 0x10ff9c, 0x10ff9d, 0, 0, 0, 0, 0,
    0, 0x7007a, 0xb07f7, 0x10ff9e, 0x10ff9f, 0x10ffa0, 0x10ffa1, 0x10ffa2,
    0x10ffa3, 0x10ffa4, 0x10ffa5, 0, 0, 0, 0, 0,
    0, 0x7007b, 0xc0ff6, 0x10ffa6, 0x10ffa7, 0x10ffa8, 0x10ffa9, 0x10ffaa,
    0x10ffab, 0x10ffac, 0x10ffad, 0, 0, 0, 0, 0,
    0, 0x800fa, 0xc0ff7, 0x10ffae, 0x10ffaf, 0x10ffb0, 0x10ffb1, 0x10ffb2,
    0x10ffb3, 0x10ffb4, 0x10ffb5, 0, 0, 0, 0, 0,
    0, 0x901f8, 0xf7fc0, 0x10ffb6, 0x10ffb7, 0x10ffb8, 0x10ffb9, 0x10ffba,
    0x10ffbb, 0x10ffbc, 0x10ffbd, 0, 0, 0, 0, 0,
    0, 0x901f9, 0x10ffbe, 0x10ffbf, 0x10ffc0, 0x10ffc1, 0x10ffc2, 0x10ffc3,
    0x10ffc4, 0x10ffc5, 0x10ffc6, 0, 0, 0, 0, 0,
    0, 0x901fa, 0x10ffc7, 0x10ffc8, 0x10ffc9, 0x10ffca, 0x10ffcb, 0x10ffcc,
    0x10ffcd, 0x10ffce, 0x10ffcf, 0, 0, 0, 0, 0,
    0, 0xa03f9, 0x10ffd0, 0x10ffd1, 0x10ffd2, 0x10ffd3, 0x10ffd4, 0x10ffd5,
    0x10ffd6, 0x10ffd7, 0x10ffd8, 0, 0, 0, 0, 0,
    0, 0xa03fa, 0x10ffd9, 0x10ffda, 0x10ffdb, 0x10ffdc, 0x10ffdd, 0x10ffde,
    0x10ffdf, 0x10ffe0, 0x10ffe1, 0, 0, 0, 0, 0,
    0, 0xb07f8, 0x10ffe2, 0x10ffe3, 0x10ffe4, 0x10ffe5, 0x10ffe6, 0x10ffe7,
    0x10ffe8, 0x10ffe9, 0x10ffea, 0, 0, 0, 0, 0,
    0, 0x10ffeb, 0x10ffec, 0x10ffed, 0x10ffee, 0x10ffef, 0x10fff0, 0x10fff1,
    0x10fff2, 0x10fff3, 0x10fff4, 0, 0, 0, 0, 0,
    0xb07f9, 0x10fff5, 0x10fff6, 0x10fff7, 0x10fff8, 0x10fff9, 0x10fffa, 0x10fffb,
    0x10fffc, 0x10fffd, 0x10fffe, 0, 0, 0, 0, 0,
};
static const uint32_t HUFF_DC1[12] = {
    0x20000, 0x20001, 0x20002, 0x30006, 0x4000e, 0x5001e,
    0x6003e, 0x7007e, 0x800fe, 0x901fe, 0xa03fe, 0xb07fe,
};
static const uint32_t HUFF_AC1[256] = {
    0x20000, 0x20001, 0x30004, 0x4000a, 0x50018, 0x50019, 0x60038, 0x70078,
    0x901f4, 0xa03f6, 0xc0ff4, 0, 0, 0, 0, 0,
    0, 0x4000b, 0x60039, 0x800f6, 0x901f5, 0xb07f6, 0xc0ff5, 0x10ff88,
    0x10ff89, 0x10ff8a, 0x10ff8b, 0, 0, 0, 0, 0,
    0, 0x5001a, 0x800f7, 0xa03f7, 0xc0ff6, 0xf7fc2, 0x10ff8c, 0x10ff8d,
    0x10ff8e, 0x10ff8f, 0x10ff90, 0, 0, 0, 0, 0,
    0, 0x5001b, 0x800f8, 0xa03f8, 0xc0ff7, 0x10ff91, 0x10ff92, 0x10ff93,
    0x10ff94, 0x10ff95, 0x10ff96, 0, 0, 0, 0, 0,
    0, 0x6003a, 0x901f6, 0x10ff97, 0x10ff98, 0x10ff99, 0x10ff9a, 0x10ff9b,
    0x10ff9c, 0x10ff9d, 0x10ff9e, 0, 0, 0, 0, 0,
    0, 0x6003b, 0xa03f9, 0x10ff9f, 0x10ffa0, 0x10ffa1, 0x10ffa2, 0x10ffa3,
    0x10ffa4, 0x10ffa5, 0x10ffa6, 0, 0, 0, 0, 0,
    0, 0x70079, 0xb07f7, 0x10ffa7, 0x10ffa8, 0x10ffa9, 0x10ffaa, 0x10ffab,
    0x10ffac, 0x10ffad, 0x10ffae, 0, 0, 0, 0, 0,
    0, 0x7007a, 0xb07f8, 0x10ffaf, 0x10ffb0, 0x10ffb1, 0x10ffb2, 0x10ffb3,
    0x10ffb4, 0x10ffb5, 0x10ffb6, 0, 0, 0, 0, 0,
    0, 0x800f9, 0x10ffb7, 0x10ffb8, 0x10ffb9, 0x10ffba, 0x10ffbb, 0x10ffbc,
    0x10ffbd, 0x10ffbe, 0x10ffbf, 0, 0, 0, 0, 0,
    0, 0x901f7, 0x10ffc0, 0x10ffc1, 0x10ffc2, 0x10ffc3, 0x10ffc4, 0x10ffc5,
    0x10ffc6, 0x10ffc7, 0x10ffc8, 0, 0, 0, 0, 0,
    0, 0x901f8, 0x10ffc9, 0x10ffca, 0x10ffcb, 0x10ffcc, 0x10ffcd, 0x10ffce,
    0x10ffcf, 0x10ffd0, 0x10ffd1, 0, 0, 0, 0, 0,
    0, 0x901f9, 0x10ffd2, 0x10ffd3, 0x10ffd4, 0x10ffd5, 0x10ffd6, 0x10ffd7,
    0x10ffd8, 0x10ffd9, 0x10ffda, 0, 0, 0, 0, 0,
    0, 0x901fa, 0x10ffdb, 0x10ffdc, 0x10ffdd, 0x10ffde, 0x10ffdf, 0x10ffe0,
    0x10ffe1, 0x10ffe2, 0x10ffe3, 0, 0, 0, 0, 0,
    0, 0xb07f9, 0x10ffe4, 0x10ffe5, 0x10ffe6, 0x10ffe7, 0x10ffe8, 0x10ffe9,
    0x10ffea, 0x10ffeb, 0x10ffec, 0, 0, 0, 0, 0,
    0, 0xe3fe0, 0x10ffed, 0x10ffee, 0x10ffef, 0x10fff0, 0x10fff1, 0x10fff2,
    0x10fff3, 0x10fff4, 0x10fff5, 0, 0, 0, 0, 0,
    0xa03fa, 0xf7fc3, 0x10fff6, 0x10fff7, 0x10fff8, 0x10fff9, 0x10fffa, 0x10fffb,
    0x10fffc, 0x10fffd, 0x10fffe, 0, 0, 0, 0, 0,
};

// zigzag position -> natural index
static const uint8_t ZIGZAG[64] = {0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34,
                                   27, 20, 13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44,
                                   51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

#define ENC 0x40027000u

// the IJG "islow" forward DCT (pixhw.fdct_islow), in place; results 8 times the true DCT. One pass over the rows (st 1,
// first-pass scaling) and one over the columns (st 8).
#define DESCALE(x, n) (((x) + (1 << ((n) - 1))) >> (n))
#define FDCT_1D(v, st, DC, SH) do {                                                                                        \
        int32_t t0 = v[0] + v[7 * st], t7 = v[0] - v[7 * st], t1 = v[st] + v[6 * st], t6 = v[st] - v[6 * st];          \
        int32_t t2 = v[2 * st] + v[5 * st], t5 = v[2 * st] - v[5 * st], t3 = v[3 * st] + v[4 * st], t4 = v[3 * st] - v[4 * st]; \
        int32_t t10 = t0 + t3, t13 = t0 - t3, t11 = t1 + t2, t12 = t1 - t2;                                              \
        v[0] = DC(t10 + t11); v[4 * st] = DC(t10 - t11);                                                                  \
        int32_t z1 = (t12 + t13) * 4433;                                                                                  \
        v[2 * st] = DESCALE(z1 + t13 * 6270, SH);                                                                         \
        v[6 * st] = DESCALE(z1 - t12 * 15137, SH);                                                                        \
        z1 = t4 + t7;                                                                                                     \
        int32_t z2 = t5 + t6, z3 = t4 + t6, z4 = t5 + t7, z5 = (z3 + z4) * 9633;                                          \
        t4 *= 2446; t5 *= 16819; t6 *= 25172; t7 *= 12299;                                                                \
        z1 *= -7373; z2 *= -20995; z3 = z3 * -16069 + z5; z4 = z4 * -3196 + z5;                                           \
        v[7 * st] = DESCALE(t4 + z1 + z3, SH);                                                                            \
        v[5 * st] = DESCALE(t5 + z2 + z4, SH);                                                                            \
        v[3 * st] = DESCALE(t6 + z2 + z3, SH);                                                                            \
        v[st] = DESCALE(t7 + z1 + z4, SH);                                                                                \
    } while (0)
#define DC_ROW(x) ((x) * 4)
#define DC_COL(x) DESCALE(x, 2)
static void fdct_islow(int32_t *d) {
    for (int i = 0; i < 8; i++) { int32_t *v = d + 8 * i; FDCT_1D(v, 1, DC_ROW, 11); }
    for (int i = 0; i < 8; i++) { int32_t *v = d + i; FDCT_1D(v, 8, DC_COL, 15); }
}

// bits in m, for m < 256
static const uint8_t NBITS[256] = {
    0, 1, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 4, 4, 4, 4, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5,
    6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6,
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
    8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8,
    8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8,
    8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8,
    8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8};
#define NB(m) ((m) < 256 ? (uint32_t)NBITS[m] : 8u + NBITS[(m) >> 8])      // m < 65536

// bits out, MSB first, with a 0 after each FF (pixhw.JpegEncoder._put). The pending bits are the low nbits of bits
// (nbits < 8 between calls); a put of n <= 24 bits keeps everything needed within 32 bits.
#define PUT(code, n) do {                                                                                                 \
        bits = bits << (n) | (code); nbits += (n);                                                                        \
        while (nbits >= 8) { nbits -= 8; uint8_t b_ = (uint8_t)(bits >> nbits); *fp++ = b_; if (b_ == 0xff) *fp++ = 0; } \
    } while (0)

static void enc_put(JpegEnc *e, uint32_t code, uint32_t size) {
    uint32_t bits = e->bits, nbits = e->nbits;
    uint8_t *fp = e->fifo + e->fifo_len;
    PUT(code & ((1u << size) - 1), size);
    e->bits = bits & ((1u << nbits) - 1); e->nbits = nbits; e->fifo_len = (uint32_t)(fp - e->fifo);
}

// x / qv for the quantization: (x * recip) >> 32 with recip = ceil(2^32 / qv), exact for x < 2^16 and 8 <= qv < 2^12
// (the error x * (recip - 2^32 / qv) / 2^32 < 2^-16 stays below the gap 1 / qv between x / qv and the next integer);
// checked against the division for every x < 2^16 and every qv used (8 .. 2040).
static void enc_recips(JpegEnc *e) {
    for (int k = 0; k < 128; k++) { uint32_t qv = (uint32_t)(e->table[k] ? e->table[k] : 1) << 3; e->recip[k] = 0xffffffffu / qv + 1; }
    e->recip_ok = 1;
}

// One MCU (4 blocks: Y, Y, Cb, Cr). At most 4 x 209 bytes, doubled by stuffing: it fits the FIFO, which is empty when
// an MCU starts (enc_step).
static void enc_mcu(JpegEnc *e, const uint8_t *data) {
    static const uint8_t comp_of[4] = {0, 0, 1, 2};
    int32_t d[64];
    if (!e->recip_ok) enc_recips(e);
    uint32_t bits = e->bits, nbits = e->nbits;
    uint8_t *fp = e->fifo + e->fifo_len;
    for (int blk = 0; blk < 4; blk++) {
        int comp = comp_of[blk];
        for (int k = 0; k < 64; k++) d[k] = (int32_t)data[64 * blk + k] - 128;
        fdct_islow(d);
        const uint8_t *q = e->table + (comp ? 64 : 0);
        const uint32_t *rc = e->recip + (comp ? 64 : 0);
        const uint32_t *dct = comp ? HUFF_DC1 : HUFF_DC0, *act = comp ? HUFF_AC1 : HUFF_AC0;
        // DC
        int32_t c = d[0];
        uint32_t half = (uint32_t)(q[0] ? q[0] : 1) << 2, t = (uint32_t)(c < 0 ? -c : c) + half;
        int32_t v = (int32_t)(uint32_t)(((uint64_t)t * rc[0]) >> 32);
        if (c < 0) v = -v;
        int32_t diff = v - e->dc[comp];
        if (diff > 2047) diff = 2047; else if (diff < -2047) diff = -2047;
        e->dc[comp] = v;
        uint32_t m = (uint32_t)(diff < 0 ? -diff : diff), nb = NB(m), h = dct[nb];
        PUT(h & 0xffff, h >> 16);
        if (nb) PUT((uint32_t)(diff >= 0 ? diff : diff - 1) & ((1u << nb) - 1), nb);
        // AC, in zigzag order
        int run = 0;
        for (int k = 1; k < 64; k++) {
            c = d[ZIGZAG[k]];
            half = (uint32_t)(q[k] ? q[k] : 1) << 2;
            t = (uint32_t)(c < 0 ? -c : c) + half;
            if (t < half << 1) { run++; continue; }      // quantizes to 0
            v = (int32_t)(uint32_t)(((uint64_t)t * rc[k]) >> 32);
            if (v > 1023) v = 1023;
            m = (uint32_t)v; nb = NB(m);
            if (c < 0) v = -v;
            while (run > 15) { h = act[0xf0]; PUT(h & 0xffff, h >> 16); run -= 16; }
            h = act[run << 4 | nb];
            uint32_t hs = h >> 16, val = (uint32_t)(v >= 0 ? v : v - 1) & ((1u << nb) - 1);
            if (hs + nb <= 24) PUT((h & 0xffff) << nb | val, hs + nb);
            else { PUT(h & 0xffff, hs); PUT(val, nb); }
            run = 0;
        }
        if (run) { h = act[0]; PUT(h & 0xffff, h >> 16); }
    }
    e->bits = bits & ((1u << nbits) - 1); e->nbits = nbits; e->fifo_len = (uint32_t)(fp - e->fifo);
    e->mcus++;
}

// writes what waits into channel 9's buffer; a full buffer stops the channel (+0x114 = bytes written) and raises 56
static void enc_drain(JpegEnc *e) {
    if (e->fifo_pos >= e->fifo_len || !e->out || !(io_get(ENC + 0x118) & 1)) return;
    uint32_t k = e->fifo_len - e->fifo_pos, room = e->out_len > e->written ? e->out_len - e->written : 0;
    if (k > room) k = room;
    if (k) { arm_write(e->out_addr + e->written, e->fifo + e->fifo_pos, k); e->fifo_pos += k; e->written += k; }
    if (e->fifo_pos >= e->fifo_len) e->fifo_pos = e->fifo_len = 0;
    if (e->written >= e->out_len) {
        io_set(ENC + 0x114, e->written); io_set(ENC + 0x118, io_get(ENC + 0x118) & ~1u);
        arm_irq(56, 1);
    }
}

static void enc_step(void) {
    JpegEnc *e = &M.jpeg;
    for (;;) {
        enc_drain(e);
        if (e->fifo_len) return;
        if (e->finished) {
            if (!e->done) {
                e->done = 1; e->encoded++;
                io_set(ENC + 4, io_get(ENC + 4) | 0x8000);
                if (io_get(ENC + 0x118) & 1) { io_set(ENC + 0x114, e->written); io_set(ENC + 0x118, io_get(ENC + 0x118) & ~1u); }
            }
            return;
        }
        uint32_t ctrl = io_get(ENC);
        if (!(ctrl & 0x8000)) return;
        if (e->inp) {
            if (e->pos + 256 <= e->in_len) {
                uint8_t data[256];
                if (mem_mapped(e->in_addr + e->pos, 256)) arm_read(e->in_addr + e->pos, data, 256);
                else memset(data, 0, sizeof data);
                enc_mcu(e, data);
                e->pos += 256;
                continue;
            }
            e->inp = 0;
            io_set(ENC + 0x108, io_get(ENC + 0x108) & ~1u);
            arm_irq(55, 1);
            continue;
        }
        if (ctrl & 0x400) {         // last input given and all encoded: pad with 1s, FF D9
            if (e->nbits) enc_put(e, (1u << (8 - e->nbits)) - 1, 8 - e->nbits);
            e->fifo[e->fifo_len++] = 0xff; e->fifo[e->fifo_len++] = 0xd9;
            e->finished = 1;
            continue;
        }
        return;
    }
}

static void enc_wr(uint32_t a, uint32_t v) {
    JpegEnc *e = &M.jpeg;
    uint32_t off = a & 0xffc, old = io_get(a);
    if (off == 0x10) {                  // the quantization table port, while +0 bit 11 is set
        if (io_get(ENC) & 0x800) { e->table[e->tpos & 127] = (uint8_t)v; e->tpos++; e->recip_ok = 0; }
        io_set(a, v);
        return;
    }
    io_set(a, v);
    if (off == 0) {
        if ((v & 0x800) && !(old & 0x800)) e->tpos = 0;
        if ((v & 0x8000) && !(old & 0x8000)) {     // start: a new picture (channel 9 stays as it is)
            e->dc[0] = e->dc[1] = e->dc[2] = 0; e->bits = e->nbits = 0; e->fifo_len = e->fifo_pos = 0;
            e->inp = 0; e->pos = 0; e->finished = e->done = 0; e->mcus = 0;
            io_set(ENC + 4, io_get(ENC + 4) & ~0x8000u);
        }
    } else if (off == 0x108) {
        if (!(v & 1)) return;
        e->inp = 1; e->in_addr = io_get(ENC + 0x100); e->in_len = io_get(ENC + 0x104); e->pos = 0;
    } else if (off == 0x118) {
        if (!(v & 1)) return;
        e->out = 1; e->out_addr = io_get(ENC + 0x110); e->out_len = io_get(ENC + 0x114); e->written = 0;
    } else return;
    enc_step();
}

// ---------------------------------------------------------------- the JPEG decoder (0x40028000)

// pixhw.JpegDecoder: a baseline decoder of 4:2:2 scans with the standard Huffman tables (T.81 Annex K.3), bit by bit
// (T.81 F.2.2.3), the IJG islow inverse DCT, Y Cb Y Cr strips out. Every step as in the reference, in the same order.
#define JDEC 0x40028000u
static const uint8_t HB_DC0[16] = {0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0};
static const uint8_t HB_DC1[16] = {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0};
static const uint8_t HB_AC0[16] = {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d};
static const uint8_t HB_AC1[16] = {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77};
static const uint8_t HV_DC[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
static const uint8_t HV_AC0[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32,
    0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16,
    0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45,
    0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94,
    0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6,
    0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8,
    0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa};
static const uint8_t HV_AC1[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81,
    0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34,
    0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44,
    0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
    0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92,
    0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4,
    0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6,
    0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa};

// per code length L: the smallest code, the largest (-1: none), where its values start (pixhw._dec_table); made once,
// from the constants above, so not machine state
typedef struct { int32_t mincode[17], maxcode[17], valptr[17]; const uint8_t *vals; } HuffDec;
static HuffDec hdec[4];                     // DC 0, AC 0, DC 1, AC 1
static int hdec_ok;

static void hdec_make(HuffDec *t, const uint8_t *bits, const uint8_t *vals) {
    int32_t code = 0, k = 0;
    for (int len = 1; len <= 16; len++) {
        int n = bits[len - 1];
        t->mincode[len] = 0; t->maxcode[len] = -1; t->valptr[len] = 0;
        if (n) { t->valptr[len] = k; t->mincode[len] = code; code += n; k += n; t->maxcode[len] = code - 1; }
        code <<= 1;
    }
    t->vals = vals;
}

enum { JD_OK, JD_UNDER, JD_MARKER };

// one bit of the data (FF 00 is FF; FF and anything else is a marker, not read); *st set when it cannot be had
static uint32_t jd_bit(JpegDec *d, int *st) {
    if (!d->nb) {
        uint32_t p = d->bp, v;
        if (p >= d->blen) { *st = JD_UNDER; return 0; }
        v = d->buf[p];
        if (v == 0xff) {
            if (p + 1 >= d->blen) { *st = JD_UNDER; return 0; }
            if (d->buf[p + 1]) { *st = JD_MARKER; return 0; }
            p++;
        }
        d->bp = p + 1; d->cur = v; d->nb = 8;
    }
    d->nb--;
    return (d->cur >> d->nb) & 1;
}

static uint32_t jd_bits(JpegDec *d, int n, int *st) {
    uint32_t v = 0;
    for (int i = 0; i < n && !*st; i++) v = v << 1 | jd_bit(d, st);
    return v;
}

static int jd_symbol(JpegDec *d, const HuffDec *t, int *st) {
    int32_t code = 0;
    for (int len = 1; len <= 16; len++) {
        code = code << 1 | (int32_t)jd_bit(d, st);
        if (*st) return 0;
        if (code <= t->maxcode[len]) return t->vals[t->valptr[len] + code - t->mincode[len]];
    }
    return 0;                               // no code of 16 bits matches: symbol 0
}

// one pass of the IJG islow inverse DCT (pixhw._idct_1d) on 8 values 'st' apart, results descaled by sh, in place;
// 64-bit throughout (inputs at most 32767 x 255 in magnitude, so nothing overflows)
static void idct_1d(int64_t *v, int st, int sh) {
    int64_t z2 = v[2 * st], z3 = v[6 * st];
    int64_t z1 = (z2 + z3) * 4433;
    int64_t t2 = z1 - z3 * 15137, t3 = z1 + z2 * 6270;
    int64_t t0 = (v[0] + v[4 * st]) * 8192, t1 = (v[0] - v[4 * st]) * 8192;
    int64_t t10 = t0 + t3, t13 = t0 - t3, t11 = t1 + t2, t12 = t1 - t2;
    int64_t o0 = v[7 * st], o1 = v[5 * st], o2 = v[3 * st], o3 = v[st];
    int64_t z4;
    z1 = o0 + o3; z2 = o1 + o2; z3 = o0 + o2; z4 = o1 + o3;
    int64_t z5 = (z3 + z4) * 9633;
    o0 *= 2446; o1 *= 16819; o2 *= 25172; o3 *= 12299;
    z1 *= -7373; z2 *= -20995; z3 = z3 * -16069 + z5; z4 = z4 * -3196 + z5;
    o0 += z1 + z3; o1 += z2 + z4; o2 += z2 + z3; o3 += z1 + z4;
    int64_t r = (int64_t)1 << (sh - 1);
    v[0] = (t10 + o3 + r) >> sh; v[st] = (t11 + o2 + r) >> sh; v[2 * st] = (t12 + o1 + r) >> sh; v[3 * st] = (t13 + o0 + r) >> sh;
    v[4 * st] = (t13 - o0 + r) >> sh; v[5 * st] = (t12 - o1 + r) >> sh; v[6 * st] = (t11 - o2 + r) >> sh; v[7 * st] = (t10 - o3 + r) >> sh;
}

// pixhw.idct_islow: columns (descaled by 11), then rows (by 18), plus 128, clamped
static void idct_islow(int64_t *c, uint8_t *out) {
    for (int x = 0; x < 8; x++) idct_1d(c + x, 8, 11);
    for (int y = 0; y < 8; y++) {
        idct_1d(c + 8 * y, 1, 18);
        for (int x = 0; x < 8; x++) { int64_t v = c[8 * y + x] + 128; out[8 * y + x] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
    }
}

// one MCU (Y left, Y right, Cb, Cr) into out; JD_UNDER leaves the decoder as it was (pixhw.JpegDecoder._mcu)
static int jd_mcu(JpegDec *d, uint8_t out[4][64]) {
    static const uint8_t comp_of[4] = {0, 0, 1, 2};
    uint32_t sbp = d->bp, scur = d->cur, snb = d->nb;
    int32_t sdc[3] = {d->dc[0], d->dc[1], d->dc[2]};
    int st = JD_OK;
    if (!hdec_ok) {
        hdec_make(&hdec[0], HB_DC0, HV_DC); hdec_make(&hdec[1], HB_AC0, HV_AC0);
        hdec_make(&hdec[2], HB_DC1, HV_DC); hdec_make(&hdec[3], HB_AC1, HV_AC1);
        hdec_ok = 1;
    }
    if (d->bp < d->blen && d->buf[d->bp] == 0xff) {         // an RSTn in front of the MCU
        if (d->bp + 1 >= d->blen) return JD_UNDER;
        if (d->buf[d->bp + 1] >= 0xd0 && d->buf[d->bp + 1] <= 0xd7) { d->bp += 2; d->nb = 0; d->dc[0] = d->dc[1] = d->dc[2] = 0; }
    }
    for (int blk = 0; blk < 4 && !st; blk++) {
        int comp = comp_of[blk], t = comp ? 1 : 0;
        const uint8_t *q = d->table + 64 * t;
        const HuffDec *dct = &hdec[2 * t], *act = &hdec[2 * t + 1];
        int64_t c[64];
        memset(c, 0, sizeof c);
        int s = jd_symbol(d, dct, &st);
        int32_t diff = s ? (int32_t)jd_bits(d, s, &st) : 0;
        if (st) break;
        if (s && diff < (1 << (s - 1))) diff -= (1 << s) - 1;
        int32_t v = d->dc[comp] + diff;
        v = v < -32768 ? -32768 : v > 32767 ? 32767 : v;
        d->dc[comp] = v;
        c[0] = (int64_t)v * q[0];
        for (int k = 1; k < 64;) {
            int rs = jd_symbol(d, act, &st);
            if (st) break;
            int run = rs >> 4; s = rs & 15;
            if (!s) {
                if (run != 15) break;
                k += 16; continue;
            }
            k += run;
            int32_t a = (int32_t)jd_bits(d, s, &st);
            if (st) break;
            if (a < (1 << (s - 1))) a -= (1 << s) - 1;
            if (k < 64) c[ZIGZAG[k]] = (int64_t)a * q[k];
            k++;
        }
        if (st) break;
        idct_islow(c, out[blk]);
    }
    if (st == JD_UNDER) { d->bp = sbp; d->cur = scur; d->nb = snb; d->dc[0] = sdc[0]; d->dc[1] = sdc[1]; d->dc[2] = sdc[2]; }
    return st;
}

// MCU mx of the strip at a as its four blocks (Y left, Y right, Cb, Cr, 64 bytes each) at a + 256 mx: the MCU order scaler
// mode 2 reads (sc_take); blk 0 = grey; stride (the strip's line length) is not used (pixhw.JpegDecoder._put)
static void jd_put(uint32_t a, uint32_t stride, uint32_t mx, uint8_t (*blk)[64]) {
    uint8_t grey[256];
    (void)stride;
    if (!blk) memset(grey, 0x80, sizeof grey);
    arm_write(a + 256 * mx, blk ? &blk[0][0] : grey, 256);
}

// channel 10's transfer into the input buffer, if it fits (pixhw.JpegDecoder._take)
static void jd_take(JpegDec *d) {
    if (!d->inp || !(io_get(JDEC) & 0x8000)) return;
    uint32_t left = d->blen - d->bp, n = d->in_len;
    if (left && (uint64_t)left + n > JDEC_IN) return;
    if (n > JDEC_IN - left) n = JDEC_IN - left;
    memmove(d->buf, d->buf + d->bp, left); d->bp = 0; d->blen = left;
    if (mem_mapped(d->in_addr, n)) arm_read(d->in_addr, d->buf + left, n); else memset(d->buf + left, 0, n);
    d->blen += n;
    d->inp = 0;
    io_set(JDEC + 0x108, io_get(JDEC + 0x108) & ~1u);
    arm_irq(13, 1);
}

// after a row: 1 = a marker other than RSTn follows (the end), 0 = data follows, -1 = not known yet (pixhw._end)
static int jd_end(const JpegDec *d) {
    if (d->marker) return 1;
    uint32_t p = d->bp;
    if (p >= d->blen) return -1;
    if (d->buf[p] != 0xff) return 0;
    if (p + 1 >= d->blen) return -1;
    return !(d->buf[p + 1] == 0 || (d->buf[p + 1] >= 0xd0 && d->buf[p + 1] <= 0xd7));
}

static void jd_step(void) {
    JpegDec *d = &M.jdec;
    for (;;) {
        jd_take(d);
        if (d->done || d->error || !(io_get(JDEC) & 0x8000) || !d->out) return;
        uint32_t per = d->out_len / 256;
        if (!per) { d->error = 1; io_set(JDEC + 4, io_get(JDEC + 4) | 1u); return; }
        if (d->mx < per) {
            uint8_t blk[4][64];
            int got = 0;
            if (!d->marker) {
                int st = jd_mcu(d, blk);
                if (st == JD_UNDER) return;             // wait for more input
                if (st == JD_MARKER) d->marker = 1; else got = 1;
            }
            jd_put(d->out_addr, d->out_len / 8, d->mx, got ? blk : 0);
            d->mx++;
            continue;
        }
        int last = jd_end(d);
        if (last < 0) return;                           // what follows the row is not there yet
        d->out = 0; d->strips++;
        io_set(JDEC + 0x118, io_get(JDEC + 0x118) & ~1u);
        if (last) { d->done = 1; d->decoded++; io_set(JDEC + 4, io_get(JDEC + 4) | 0x8000u); }
        arm_irq(14, 1);
        return;
    }
}

static void jd_wr(uint32_t a, uint32_t v) {
    JpegDec *d = &M.jdec;
    uint32_t off = a & 0xffc, old = io_get(a);
    if (off == 0x10) {                  // the quantization table port, while +0 bit 11 is set
        if (io_get(JDEC) & 0x800) { d->table[d->tpos & 127] = (uint8_t)v; d->tpos++; }
        io_set(a, v);
        return;
    }
    io_set(a, v);
    if (off == 0) {
        if ((v & 0x800) && !(old & 0x800)) d->tpos = 0;
        if ((v & 0x8000) && !(old & 0x8000)) {     // start: a new picture (the tables and counts stay)
            d->bp = d->blen = 0; d->cur = d->nb = 0; d->dc[0] = d->dc[1] = d->dc[2] = 0;
            d->marker = d->inp = d->out = 0; d->mx = 0; d->done = d->error = 0;
            io_set(JDEC + 4, io_get(JDEC + 4) & ~0x8001u);
            if (!(v & 0x1000)) { d->error = 1; io_set(JDEC + 4, io_get(JDEC + 4) | 1u); }     // 4:2:0 is not modelled
        }
    } else if (off == 0x108) {
        d->inp = (int)(v & 1);
        if (d->inp) { d->in_addr = io_get(JDEC + 0x100); d->in_len = io_get(JDEC + 0x104); }
    } else if (off == 0x118) {
        d->out = (int)(v & 1);
        if (d->out) { d->out_addr = io_get(JDEC + 0x110); d->out_len = io_get(JDEC + 0x114); d->mx = 0; }
    } else return;
    jd_step();
}

// ---------------------------------------------------------------- the power switch and the buttons

// Port 4 (0x4001C000): bit 10 up switches the power off, whichever byte of the word was written.
static void power_wr(uint32_t w, uint32_t v) {
    io_set(w, v);
    if ((v & 0x400) && M.power_on) {
        M.power_on = 0; M.power_offs++;
        arm_stop();
    }
}

// ---------------------------------------------------------------- DMA channels 0 and 1 (0x40020000, pixhw.Dma)

// +0 destination, +4 length, +8 control (bit 0 start / busy), +0xC source: a start copies at once and is done. Nothing
// kept beyond the registers (no machine state).
static void dma_wr(uint32_t a, uint32_t v) {
    uint32_t off = a & 0xffc;
    io_set(a, v);
    if ((off == 0x08 || off == 0x18) && (v & 1)) {
        uint32_t b = (a & ~0xfffu) + off - 8, dst = io_get(b), n = io_get(b + 4), src = io_get(b + 0xc);
        if (n > 0 && n <= 0x1000000 && mem_mapped(dst, n)) {
            int sok = mem_mapped(src, n);                   // pixhw: pix.mem() gives nothing -> zeros
            static uint8_t buf[4096];
            for (uint32_t i = 0; i < n; i += sizeof buf) {
                uint32_t k = n - i < sizeof buf ? n - i : (uint32_t)sizeof buf;
                if (!sok) memset(buf, 0, k); else arm_read(src + i, buf, k);
                arm_write(dst + i, buf, k);
            }
        }
        io_set(a, v & ~1u);
    }
}

// ---------------------------------------------------------------- routing (pixpc.Pix._mmio_rd / _mmio_wr)

enum { D_NONE, D_TIMER, D_I2C, D_FLASHCTL, D_CAPTURE, D_SCALER, D_ADC, D_DRAM, D_DISPLAY, D_PPU, D_SYS0, D_JPEGENC, D_DMA, D_JPEGDEC };

static int dev_of(uint32_t a, int *n) {
    uint32_t pg = a >> 12;
    *n = 0;
    if (pg >= 0x40000 && pg <= 0x40007) { *n = (int)(pg - 0x40000); return D_TIMER; }
    if (pg >= 0x40010 && pg <= 0x40012) { *n = (int)(pg - 0x40010); return D_I2C; }
    if (pg >= 0x40051 && pg <= 0x40057) { *n = (int)(pg - 0x40051); return D_PPU; }
    switch (pg) {
    case 0x40020: return D_DMA;
    case 0x40022: return D_FLASHCTL;
    case 0x40025: return D_CAPTURE;
    case 0x40026: return D_SCALER;
    case 0x40027: return D_JPEGENC;
    case 0x40028: return D_JPEGDEC;
    case 0x4003a: return D_ADC;
    case 0x40040: return D_DRAM;
    case 0x40050: return D_DISPLAY;
    case 0x45000: return D_SYS0;
    }
    return D_NONE;
}

// A block's register as a word (a = its address, word aligned); reading may have effects, as in the reference.
static uint32_t dev_rd(int d, int n, uint32_t a) {
    switch (d) {
    case D_TIMER: return timer_rd(n, a);
    case D_I2C: return i2c_rd(n, a);
    case D_ADC: return adc_rd(a);
    case D_DRAM: return io_get(a) | dram_forced(a & 0xffc);
    case D_PPU: { uint32_t v; memcpy(&v, M.ppu + 0x1000 * n + (a & 0xffc), 4); return v; }
    case D_DISPLAY: if ((a & 0xffc) == 0xb4) { extern int hw_disp_blank; return io_get(a) | (hw_disp_blank ? 2u : 0); } break;
    }
    return io_get(a);
}

static void dev_wr(int d, int n, uint32_t a, uint32_t v) {
    switch (d) {
    case D_TIMER: timer_wr(n, a, v); return;
    case D_I2C: i2c_wr(n, a, v); return;
    case D_FLASHCTL: flashctl_wr(a, v); return;
    case D_CAPTURE: cap_wr(a, v); return;
    case D_SCALER: sc_wr(a, v); return;
    case D_JPEGENC: enc_wr(a, v); return;
    case D_JPEGDEC: jd_wr(a, v); return;
    case D_ADC: adc_wr(a, v); return;
    case D_DISPLAY: display_wr(a, v); return;
    case D_DMA: dma_wr(a, v); return;
    case D_PPU: memcpy(M.ppu + 0x1000 * n + (a & 0xffc), &v, 4); pic_changed(); return;
    }
    io_set(a, v);
}

static uint32_t size_mask(uint32_t size) { return size >= 4 ? 0xffffffffu : (1u << (8 * size)) - 1; }

// A register word as read (w word aligned). The buttons (port 2, 0x4001A000, bits 0..2 high while touched) and the shutter
// (0x45000300 bit 15, low while pressed) are read live; everything else is a block's register or what was written.
static uint32_t word_rd(uint32_t w) {
    if (w == 0x4001a000u) return (io_get(w) & ~7u) | (M.down & 7);
    if (w == 0x45000300u) return (io_get(w) & ~0x8000u) | (M.shutter ? 0 : 0x8000u);
    int n, d = dev_of(w, &n);
    return d != D_NONE ? dev_rd(d, n, w) : io_get(w);
}

// Writes the bytes of `val` selected by mask (already in place) into the word w.
static void word_wr(uint32_t w, uint32_t val, uint32_t mask) {
    int n, d = dev_of(w, &n);
    if (mask != 0xffffffffu)            // a narrow write: the word with that part changed (the reference's rule)
        val = ((d != D_NONE ? dev_rd(d, n, w) : io_get(w)) & ~mask) | (val & mask);
    if (w == 0x4001c000u) power_wr(w, val);
    else if (d != D_NONE) dev_wr(d, n, w, val);
    else io_set(w, val);
}

static void note_access(uint32_t a, uint32_t size, int write) {
    uint32_t w = a & ~3u;
    int k = w == 0x4001a000u ? 0 : w == 0x45000300u ? 1 : w == 0x4001c000u ? 2 : -1;
    if (k >= 0) M.hook_count[k][write][size == 1 ? 0 : size == 2 ? 1 : 2][(a & (size - 1)) == 0]++;
    if (a & (size - 1)) { M.mmio_unaligned++; if ((a & 3) + size > 4) M.mmio_straddle++; }
}

// pixpc reads one word and shifts it, so its hooks gave whole words to narrow reads and an access across two words lost
// its upper part. Here an access gets exactly the bytes it covers. The firmware's own accesses are all aligned words or
// within one word (counted: pix_access_counts), for which both give the same.
uint32_t hw_mmio_rd(uint32_t a, uint32_t size) {
    note_access(a, size, 0);
    uint32_t w = a & ~3u, sh = 8 * (a & 3);
    uint64_t v = word_rd(w) >> sh;
    if ((a & 3) + size > 4) v |= (uint64_t)word_rd(w + 4) << (32 - sh);
    return (uint32_t)v & size_mask(size);
}

void hw_mmio_wr(uint32_t a, uint32_t size, uint32_t v) {
    note_access(a, size, 1);
    uint32_t w = a & ~3u, sh = 8 * (a & 3);
    uint64_t m = (uint64_t)size_mask(size) << sh, x = (uint64_t)v << sh;
    word_wr(w, (uint32_t)x, (uint32_t)m);
    if (m >> 32) word_wr(w + 4, (uint32_t)(x >> 32), (uint32_t)(m >> 32));
}

// ---------------------------------------------------------------- power-up

void hw_reset(void) {
    io_clear();
    io_set(0x45000004u, 16 << 4);           // system control as the boot ROM leaves it: 96 MHz (pixhw.SYS0_AT_BOOT)
    io_set(0x4500000cu, 4);
    memset(M.ppu, 0, sizeof M.ppu);
    for (int i = 0; i < 3; i++) { memset(&M.i2c[i], 0, sizeof M.i2c[i]); M.i2c[i].dev = -1; }
    memset(&M.sensor, 0, sizeof M.sensor);
    memset(&M.panel, 0, sizeof M.panel);
    memset(&M.cap, 0, sizeof M.cap);
    M.sc.inp_len = 0; M.sc.out_line = 0; M.sc.frames = 0; M.sc.pending = 0; M.sc.pend_dst = M.sc.pend_n = 0;
    M.sc.m3_in = M.sc.m3_out = 0; M.sc.m3_src = M.sc.m3_src_n = M.sc.m3_dst = M.sc.m3_dst_n = M.sc.m3_strips = 0;
    memset(&M.jpeg, 0, sizeof M.jpeg);
    memset(&M.jdec, 0, sizeof M.jdec);
    memset(M.timer, 0, sizeof M.timer);
    M.power_on = 1;
}
