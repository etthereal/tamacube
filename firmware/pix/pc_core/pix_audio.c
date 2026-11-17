// The toy's sound: a port of pixhw.Speaker (README "Sound"). The firmware plays a note by programming timer 6; PWM
// channel 1 drives the speaker as a square wave. Writes to timer 6 that change the wave are noted as events (a few per
// note, nothing per instruction); pix_audio() turns them into samples when the host asks.
//
// A sample is the pin's mean level over the sample's cycles, less the note's own mean (period - switch) / period, times
// AMP: the same quantity Speaker.take() computes in floating point. Here it is exact: a sample that one state covers is
// a fraction N / (cycles x P) rounded half to even (numpy's rule) from its exact remainder; a sample in which the state
// changes (rare: once per change) adds its parts with 32 fraction bits before rounding.
#include <string.h>
#include "pix_internal.h"

#define AMP 16000               // pixhw.Speaker.AMP: sample value for the pin fully high (less the mean)
#define T6 0x40006000u
#define CH 1                    // the PWM channel the speaker hangs on

void snd_reset(void) {          // power-up: a new Speaker (what it had not given out is gone, as in the reference)
    Sound *s = &M.snd;
    s->on = s->cur_on = 0;
    s->pos = 0;
    s->head = s->count = 0;
}

static void push(uint64_t t, int on, uint64_t P, uint64_t S, uint64_t Z);

// pixhw.Speaker.write, after the timer has taken the write. v as written, was_running = +0 bit 0 before it.
void snd_timer6_write(uint32_t off, uint32_t v, int was_running) {
    Sound *s = &M.snd;
    if (off != 0 && off != 8 && off != 0x14 && off != 0x18 + 4 * CH && off != 0x24 && off != 0x34) return;
    uint64_t now = arm_cycles(), zero = s->on ? s->Z : now;
    if (off == 0 && ((v & 2) || ((v & 1) && !was_running))) zero = now;     // the count starts again from 0
    uint64_t k = (uint64_t)io_get(T6 + 8) + 1;
    uint64_t period = io_get(T6 + 0x24) * k, sw = io_get(T6 + 0x18 + 4 * CH) * k;
    int on = (io_get(T6) & 1) && (io_get(T6 + 0x34) & (1u << CH)) && period;
    if (sw > period) sw = period;
    if (on == s->on && (!on || (period == s->P && sw == s->S && zero == s->Z))) return;
    if (on && (!s->on || s->P != period || s->S != sw)) s->notes++;
    s->on = on; s->P = on ? period : 0; s->S = on ? sw : 0; s->Z = on ? zero : 0;
    push(now, on, s->P, s->S, s->Z);
}

// ---------------------------------------------------------------- turning events into samples

static uint64_t rate(void) { return M.audio_rate; }

static void apply(const SndEvent *e) {
    Sound *s = &M.snd;
    s->cur_on = e->on; s->cP = e->P; s->cS = e->S; s->cZ = e->Z;
}

// Cycles the pin has been high from the wave's zero up to x (Speaker._high). The position of the last call (its whole
// periods n and the rest r) is kept: a sample's start is the last sample's end, and its end is less than a period on as
// a rule, so a sounding sample takes no division here (one only when the wave or the position jumps). Exact either way.
static struct { uint64_t P, S, Z, x, n, r; int ok; } hc;
static uint64_t high(uint64_t P, uint64_t S, uint64_t Z, uint64_t x) {
    uint64_t n, r;
    if (hc.ok && hc.P == P && hc.S == S && hc.Z == Z && x >= hc.x && x - hc.x < P) {
        n = hc.n; r = hc.r + (x - hc.x);
        if (r >= P) { r -= P; n++; }
    } else {
        uint64_t d = x - Z; n = d / P; r = d - n * P;
    }
    hc.P = P; hc.S = S; hc.Z = Z; hc.x = x; hc.n = n; hc.r = r; hc.ok = 1;
    return n * (P - S) + (r > S ? r - S : 0);
}

static int64_t fdiv(int64_t a, int64_t b, int64_t *r) {         // floor division, b > 0
    int64_t q = a / b, m = a % b;
    if (m < 0) { q--; m += b; }
    *r = m;
    return q;
}
// The same for a quotient known to be small (a sample's part: |q| at most about AMP): estimated in single precision (the
// board's floating-point unit), then made exact from the remainder by whole steps; no 64-bit division.
static int64_t fdiv_small(int64_t a, int64_t b, int64_t *r) {
    float e = (float)a / (float)b;
    if (!(e > -1048576.0f && e < 1048576.0f)) return fdiv(a, b, r);
    int64_t q = (int64_t)e, m = a - q * b;
    while (m < 0) { q--; m += b; }
    while (m >= b) { q++; m -= b; }
    *r = m;
    return q;
}
// A part with 32 fraction bits (for samples of several parts: rare)
static int64_t part32(int64_t q, int64_t r, int64_t den) {
    int64_t f = (int64_t)(((uint64_t)r << 16) / (uint64_t)den);
    int64_t r2 = (int64_t)(((uint64_t)r << 16) % (uint64_t)den);
    f = f << 16 | (int64_t)(((uint64_t)r2 << 16) / (uint64_t)den);
    return q * 4294967296LL + f;
}

// The sample from cycle b0 to b1 (cps = its length as Speaker.take sees it). Moves through the events in it.
static int16_t sample(uint64_t b0, uint64_t b1, uint64_t cps) {
    Sound *s = &M.snd;
    if (!s->cur_on && (!s->count || s->ev[s->head].t >= b1)) return 0;
    int parts = 0;
    int64_t q1 = 0, r1 = 0, d1 = 1;     // a single part, exactly
    int64_t acc = 0;                    // all parts, 32 fraction bits
    uint64_t s0 = b0;
    for (;;) {
        int last = !s->count || s->ev[s->head].t >= b1;
        uint64_t s1 = last ? b1 : s->ev[s->head].t;
        if (s->cur_on && s1 > s0 && s->cP < (1ull << 31)) {
            uint64_t P = s->cP, S = s->cS, dc = s1 - s0;
            uint64_t h0 = high(P, S, s->cZ, s0), h1 = high(P, S, s->cZ, s1);
            int64_t dh = (int64_t)(h1 - h0);
            // AMP / cps x (dh - dc (P - S) / P) = AMP (P dh - dc (P - S)) / (cps P)
            int64_t num = (int64_t)AMP * ((int64_t)P * dh - (int64_t)(dc * (P - S))), den = (int64_t)(cps * P), r;
            int64_t q = fdiv_small(num, den, &r);
            if (parts == 1) acc = part32(q1, r1, d1);          // a second part: the first one's fraction now
            if (parts >= 1) acc += part32(q, r, den);
            q1 = q; r1 = r; d1 = den;
            parts++;
        }
        if (last) break;
        apply(&s->ev[s->head]);
        s->head = (s->head + 1) % SND_EVENTS; s->count--;
        s0 = s1;
    }
    int64_t v;
    if (parts <= 1) {                   // exact: round half to even from the remainder
        v = q1;
        if (2 * r1 > d1 || (2 * r1 == d1 && (q1 & 1))) v++;
    } else {
        s->multi++;
        int64_t f, q = fdiv(acc, 4294967296LL, &f);
        v = q;
        if (f > 2147483648LL || (f == 2147483648LL && (q & 1))) v++;
    }
    return (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v);
}

// Up to n samples from the CPU's time: Speaker.take, out may be 0 (then they are only skipped). Returns how many.
static uint64_t synth(int16_t *out, uint64_t n) {
    Sound *s = &M.snd;
    uint64_t hz = hw_cpu_hz(), R = rate(), now = arm_cycles() * R;
    if (now <= s->pos) return 0;
    uint64_t avail = (now - s->pos) / hz;
    if (n > avail) n = avail;
    uint64_t cps = hz / R;              // cycles a sample (as a whole number when the rate divides the clock)
    if (out && !s->cur_on && !s->count) {   // silent and nothing to come in it: zeros, no work a sample
        memset(out, 0, (size_t)n * sizeof *out);
        s->pos += n * hz;
        return n;
    }
    // b0 = pos / R and b1 = (pos + hz) / R for each sample, kept as quotient and remainder (one divide a call, not two a
    // sample): pos + hz has quotient q + hz / R, plus 1 when the remainders carry.
    uint64_t hq = hz / R, hr = hz % R, q = s->pos / R, rem = s->pos % R;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t b0 = q, r1 = rem + hr, b1 = q + hq + (r1 >= R);
        if (r1 >= R) r1 -= R;
        if (out) out[i] = sample(b0, b1, hr ? b1 - b0 : cps);
        else {
            while (s->count && s->ev[s->head].t < b1) { apply(&s->ev[s->head]); s->head = (s->head + 1) % SND_EVENTS; s->count--; }
        }
        s->pos += hz; q = b1; rem = r1;
    }
    return n;
}

static void push(uint64_t t, int on, uint64_t P, uint64_t S, uint64_t Z) {
    Sound *s = &M.snd;
    while (s->count == SND_EVENTS) {    // full: give up the samples up to the oldest event
        uint64_t hz = hw_cpu_hz(), R = rate(), want = (s->ev[s->head].t + 1) * R, k = want > s->pos ? (want - s->pos + hz - 1) / hz : 1;
        s->dropped += synth(0, k);
        if (s->count == SND_EVENTS) { apply(&s->ev[s->head]); s->head = (s->head + 1) % SND_EVENTS; s->count--; }
    }
    SndEvent *e = &s->ev[(s->head + s->count) % SND_EVENTS];
    e->t = t; e->on = on; e->P = P; e->S = S; e->Z = Z;
    s->count++;
}

void snd_frame_off(void) {              // sound_test.py: RATE // FPS samples of silence for a frame the toy is off
    Sound *s = &M.snd;
    s->sil_acc += (uint32_t)rate();
    s->silence += s->sil_acc / FPS;
    s->sil_acc %= FPS;
    if (s->silence > rate()) { s->dropped += s->silence - rate(); s->silence = rate(); }
}

void snd_trim(void) {                   // more than a second waiting: keep the last half second
    Sound *s = &M.snd;
    uint64_t hz = hw_cpu_hz(), R = rate(), now = arm_cycles() * R;
    if (now <= s->pos || (now - s->pos) / hz <= R) return;
    s->dropped += synth(0, (now - s->pos) / hz - R / 2);
}

int pix_audio(int16_t *out, int max) {
    Sound *s = &M.snd;
    int k = 0;
    if (M.power_on) {                   // silence of the frames it was off comes before what it plays now
        while (s->silence && k < max) { out[k++] = 0; s->silence--; }
        k += (int)synth(out + k, (uint64_t)(max - k));
    } else {                            // the last sounds before it switched off, then silence
        k += (int)synth(out + k, (uint64_t)(max - k));
        while (s->silence && k < max) { out[k++] = 0; s->silence--; }
    }
    return k;
}
