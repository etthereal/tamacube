/* Tamagotchi Smart sound: the 16-channel hardware synth (SPU) of the GeneralPlus chip, registers 0x7b80..0x7bbf (control), 0x7c00..0x7dff (channels),
 * 0x7e00..0x7fff (phase). Logic ported from MAME's spg2xx_audio (BSD-3, Ryan Holtz / Segher / Dirk Best), which models the same register layout; MAME's own
 * gcm394 variant only stores the registers, so this is the first place the Smart's samples actually play. Platform independent, no allocation. */
#ifndef SMART_SPU_H
#define SMART_SPU_H
#include <stdint.h>
#include <string.h>

#define SPU_RATE 70312.5            /* output samples per second (281250 / 4) */

enum { SC_ENABLE = 0x00, SC_MAINVOL = 0x01, SC_FIQEN = 0x02, SC_FIQST = 0x03, SC_BEATBASE = 0x04, SC_BEAT = 0x05, SC_ENVCLK0 = 0x06, SC_ENVCLK0H = 0x07,
       SC_ENVCLK1 = 0x08, SC_ENVCLK1H = 0x09, SC_RAMPDOWN = 0x0a, SC_STOP = 0x0b, SC_ZC = 0x0c, SC_CONTROL = 0x0d, SC_COMP = 0x0e, SC_STATUS = 0x0f,
       SC_WAVEINL = 0x10, SC_WAVEINR = 0x11, SC_REPEAT = 0x14, SC_ENVMODE = 0x15, SC_TONEREL = 0x16 };
#define SPU_BIS 0x4000
#define SPU_BIE 0x8000

typedef struct {
    uint16_t regs[0x200], phase[0x200], ctrl[0x40];
    uint8_t shift[16]; uint32_t count[16];
    uint32_t rate_fp[16], accum_fp[16];                /* channel step per output sample, 16.16 fixed point (phase / 2) */
    uint32_t rampdown_frame[16], envclk_frame[16], env_addr[16];
    int32_t ad_sig[16]; int ad_step[16];
    struct { uint16_t remaining, header; int16_t prev[2]; } a36[16];
    uint16_t cur_beat_base;
    int mix_l[16], mix_r[16]; uint16_t mix_valid;      /* a channel standing still (phase rate 0) mixes to the same values until a register is written or its envelope ticks */
    uint16_t (*rd)(void *user, uint32_t addr); void *user;
} Spu;

static const int spu_step_tab[89] = { 7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,24623,27086,29794,32767 };
static const int spu_idx_shift[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };
static const uint32_t spu_rampdown_counts[8] = { 13*4, 13*16, 13*64, 13*256, 13*1024, 13*4096, 13*8192, 13*8192 };
static const uint32_t spu_envclk_counts[16] = { 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 8192, 8192, 8192, 8192 };

/* channel register accessors: ch*16 + reg (regs[]), phase[] likewise */
#define R(s, ch, r) ((s)->regs[((ch) << 4) | (r)])
#define P(s, ch, r) ((s)->phase[((ch) << 4) | (r)])
static inline uint32_t spu_wave_addr(Spu *s, int ch) { return ((uint32_t)(R(s, ch, 1) & 0x3f) << 16) | R(s, ch, 0); }
static inline void spu_set_wave_addr(Spu *s, int ch, uint32_t a) { R(s, ch, 1) = (R(s, ch, 1) & ~0x3f) | ((a >> 16) & 0x3f); R(s, ch, 0) = (uint16_t)a; }
static inline uint32_t spu_loop_addr(Spu *s, int ch) { return ((uint32_t)((R(s, ch, 1) & 0x0fc0) >> 6) << 16) | R(s, ch, 2); }
static inline int spu_tone_mode(Spu *s, int ch) { return (R(s, ch, 1) & 0x3000) >> 12; }
static inline int spu_16bit(Spu *s, int ch) { return (R(s, ch, 1) & 0x4000) != 0; }
static inline int spu_adpcm(Spu *s, int ch) { return (R(s, ch, 1) & 0x8000) != 0; }
static inline int spu_adpcm36(Spu *s, int ch) { return (R(s, ch, 0xd) & 0x8000) != 0; }
static inline int spu_edd(Spu *s, int ch) { return R(s, ch, 5) & 0x7f; }
static inline void spu_set_edd(Spu *s, int ch, int v) { R(s, ch, 5) = (R(s, ch, 5) & ~0x7f) | (v & 0x7f); }
static inline int spu_env_count(Spu *s, int ch) { return (R(s, ch, 5) & 0xff00) >> 8; }
static inline void spu_set_env_count(Spu *s, int ch, int c) { R(s, ch, 5) = (uint16_t)(spu_edd(s, ch) | (c << 8)); }
static inline uint32_t spu_env_addr(Spu *s, int ch) { return ((uint32_t)(R(s, ch, 7) & 0x3f) << 16) | R(s, ch, 8); }
static inline uint32_t spu_phase_rate(Spu *s, int ch) { uint32_t ph = ((uint32_t)(P(s, ch, 0) & 7) << 16) | P(s, ch, 4); return ph >> 1; }   /* samples per output sample = phase / 2^17, in 16.16 */

static void spu_reset(Spu *s)
{
    uint16_t (*rd)(void *, uint32_t) = s->rd; void *u = s->user;
    memset(s, 0, sizeof *s); s->rd = rd; s->user = u;
    for (int i = 0; i < 16; i++) s->envclk_frame[i] = 0x04040404;
    s->ctrl[SC_REPEAT] = 0x3f; s->ctrl[SC_ENVMODE] = 0x3f;
}
static inline uint32_t spu_envclk(Spu *s, int ch)
{
    if (ch < 4) return (s->ctrl[SC_ENVCLK0] >> (ch << 2)) & 0xf; if (ch < 8) return (s->ctrl[SC_ENVCLK0H] >> ((ch - 4) << 2)) & 0xf;
    if (ch < 12) return (s->ctrl[SC_ENVCLK1] >> ((ch - 8) << 2)) & 0xf; return (s->ctrl[SC_ENVCLK1H] >> ((ch - 12) << 2)) & 0xf;
}
static void spu_start(Spu *s, int ch)
{
    s->ctrl[SC_STATUS] |= 1u << ch; s->env_addr[ch] = spu_env_addr(s, ch);
    spu_set_env_count(s, ch, R(s, ch, 6) & 0xff);
    s->ad_sig[ch] = 0; s->ad_step[ch] = 0; s->shift[ch] = 0; s->count[ch] = 0;
    if (spu_adpcm36(s, ch)) memset(&s->a36[ch], 0, sizeof s->a36[ch]);
}
static void spu_stop(Spu *s, int ch)
{
    s->ctrl[SC_STATUS] &= ~(1u << ch); R(s, ch, 1) &= ~0x8000; s->ctrl[SC_TONEREL] &= ~(1u << ch); s->ctrl[SC_RAMPDOWN] &= ~(1u << ch);
}
static uint32_t spu_beats;   /* beat interrupts raised (serial 'Q') */
static void spu_check_beat_irq(Spu *s) { (void)s; }
static inline int spu_beat_irq(const Spu *s) { return (s->ctrl[SC_BEAT] & (SPU_BIS | SPU_BIE)) == (SPU_BIS | SPU_BIE); }

static uint16_t spu_read(Spu *s, uint32_t a)
{
    if (a >= 0x7b80 && a < 0x7bc0) return s->ctrl[a - 0x7b80];
    if (a >= 0x7c00 && a < 0x7e00) return s->regs[a - 0x7c00];
    if (a >= 0x7e00 && a < 0x8000) return s->phase[a - 0x7e00];
    return 0;
}
static void spu_ctrl_write(Spu *s, int off, uint16_t d)
{
    uint16_t old;
    switch (off) {
    case SC_ENABLE: old = s->ctrl[off]; s->ctrl[off] = d;
        for (int ch = 0; ch < 16; ch++) { uint16_t m = 1u << ch; if (!((old ^ d) & m)) continue;
            if (d & m) { if (s->ctrl[SC_STOP] & m) continue; if (!(s->ctrl[SC_STATUS] & m)) spu_start(s, ch); }
            else if (s->ctrl[SC_STATUS] & m) spu_stop(s, ch); }
        break;
    case SC_MAINVOL: s->ctrl[off] = d & 0x7f; break;
    case SC_FIQST: s->ctrl[off] &= ~d; break;
    case SC_BEATBASE: s->ctrl[off] = d & 0x7ff; s->cur_beat_base = s->ctrl[off]; break;
    case SC_BEAT: s->ctrl[off] &= ~(d & SPU_BIS); s->ctrl[off] &= SPU_BIS; s->ctrl[off] |= d & ~SPU_BIS; break;
    case SC_ENVCLK0: case SC_ENVCLK1: { old = s->ctrl[off]; s->ctrl[off] = d; int base = off == SC_ENVCLK0 ? 0 : 8;
        for (int k = 0; k < 4; k++) if ((old ^ d) & (0xf << (k << 2))) s->envclk_frame[k + base] = spu_envclk_counts[spu_envclk(s, k + base)]; break; }
    case SC_ENVCLK0H: case SC_ENVCLK1H: { old = s->ctrl[off]; s->ctrl[off] = d; int base = off == SC_ENVCLK0H ? 0 : 8;
        for (int k = 0; k < 4; k++) if ((old ^ d) & (0xf << (k << 2))) s->envclk_frame[k + base + 4] = spu_envclk_counts[spu_envclk(s, k + base)]; break; }
    case SC_RAMPDOWN: old = s->ctrl[off]; s->ctrl[off] = d & s->ctrl[SC_STATUS];
        for (int ch = 0; ch < 16; ch++) { uint16_t m = 1u << ch; if (((old ^ s->ctrl[off]) & m) && (d & m)) s->rampdown_frame[ch] = spu_rampdown_counts[P(s, ch, 3) & 7]; }
        break;
    case SC_STOP: old = s->ctrl[off]; s->ctrl[off] &= ~d;
        for (int ch = 0; ch < 16; ch++) { uint16_t m = 1u << ch; if (!((old ^ s->ctrl[off]) & m)) continue; if (!(s->ctrl[SC_ENABLE] & m)) continue; if (!(s->ctrl[SC_STATUS] & m)) spu_start(s, ch); }
        break;
    case SC_CONTROL: s->ctrl[off] = d & 0x9fe8; break;
    case SC_STATUS: break;
    default: s->ctrl[off] = d; break;
    }
}
static void spu_write(Spu *s, uint32_t a, uint16_t d)
{
    s->mix_valid = 0;
    if (a >= 0x7b80 && a < 0x7bc0) { int off = a - 0x7b80; if (off < 0x20) spu_ctrl_write(s, off, d); else s->ctrl[off] = d; return; }
    if (a >= 0x7c00 && a < 0x7e00) {
        int off = a - 0x7c00; int ch = (off & 0x1f0) >> 4;
        switch (off & 0xf0f) { case 3: s->regs[off] = d & 0x7f7f; break; case 5: s->regs[off] = d & 0xff7f; break; case 0xd: s->regs[off] = d & 0xfe00 | (d & 0x8000); break; default: s->regs[off] = d; }
        (void)ch; return; }
    if (a >= 0x7e00 && a < 0x8000) {
        int off = a - 0x7e00; int ch = (off & 0x1f0) >> 4;
        switch (off & 0xf0f) {
        case 0: s->phase[off] = d & 7; s->rate_fp[ch] = spu_phase_rate(s, ch); s->accum_fp[ch] = 0; break;
        case 1: case 2: case 3: s->phase[off] = d & 7; break;
        case 4: s->phase[off] = d; s->rate_fp[ch] = spu_phase_rate(s, ch); s->accum_fp[ch] = 0; break;
        default: s->phase[off] = d; }
    }
}

static int spu_ima(Spu *s, int ch, int nib)
{
    int step = spu_step_tab[s->ad_step[ch]];
    int diff = ((2 * (nib & 7) + 1) * step) >> 3; if (nib & 8) diff = -diff;
    s->ad_sig[ch] += diff; if (s->ad_sig[ch] > 32767) s->ad_sig[ch] = 32767; if (s->ad_sig[ch] < -32768) s->ad_sig[ch] = -32768;
    s->ad_step[ch] += spu_idx_shift[nib & 7]; if (s->ad_step[ch] < 0) s->ad_step[ch] = 0; if (s->ad_step[ch] > 88) s->ad_step[ch] = 88;
    return s->ad_sig[ch];
}
static uint16_t spu_adpcm36_nyb(Spu *s, int ch, uint8_t d)
{
    int shift = s->a36[ch].header & 0xf; int filter = (s->a36[ch].header & 0x3f0) >> 4; int f0 = filter | ((filter & 0x20) ? ~0x3f : 0);
    int16_t sd = (int16_t)(d << 12); sd = (int16_t)((sd >> shift) + (((s->a36[ch].prev[0] * f0) + 32) >> 12));
    s->a36[ch].prev[1] = s->a36[ch].prev[0]; s->a36[ch].prev[0] = sd; return (uint16_t)sd ^ 0x8000;
}
static void spu_loop(Spu *s, int ch) { spu_set_wave_addr(s, ch, spu_loop_addr(s, ch)); s->shift[ch] = 0; }
static int spu_fetch(Spu *s, int ch)
{
    R(s, ch, 9) = R(s, ch, 0xb);
    int tm = spu_tone_mode(s, ch);
    if (spu_adpcm36(s, ch) && tm != 0 && s->a36[ch].remaining == 0) { s->a36[ch].header = s->rd(s->user, spu_wave_addr(s, ch)); s->a36[ch].remaining = 8; spu_set_wave_addr(s, ch, spu_wave_addr(s, ch) + 1); }
    uint16_t raw = tm ? s->rd(s->user, spu_wave_addr(s, ch)) : R(s, ch, 0xb);
    if (spu_adpcm(s, ch) || spu_adpcm36(s, ch)) {
        if (tm != 0 && raw == 0xffff) {
            s->count[ch] = 0;
            if (tm == 1) { s->ctrl[SC_STOP] |= 1u << ch; spu_stop(s, ch); return 0; }
            spu_loop(s, ch); R(s, ch, 1) &= ~0x8000;
        } else {
            uint16_t w = raw >> s->shift[ch]; uint8_t nib = w & 0xf;
            R(s, ch, 0xb) = spu_adpcm36(s, ch) ? spu_adpcm36_nyb(s, ch, nib) : (uint16_t)(spu_ima(s, ch, nib)) ^ 0x8000;
        }
        s->count[ch]++;
    } else if (spu_16bit(s, ch)) {
        if (tm != 0) {
            if (raw == 0xffff) { s->count[ch] = 0; if (tm == 1) { s->ctrl[SC_STOP] |= 1u << ch; spu_stop(s, ch); return 0; } spu_loop(s, ch); }
            else R(s, ch, 0xb) = raw;
        } else R(s, ch, 0xb) = raw;
        s->count[ch]++;
    } else {
        if (tm != 0) {
            if (s->shift[ch]) raw &= 0xff00; else raw <<= 8;
            raw |= raw >> 8;
            if (raw == 0xffff) { s->count[ch] = 0; if (tm == 1) { s->ctrl[SC_STOP] |= 1u << ch; spu_stop(s, ch); return 0; } spu_loop(s, ch); }
            else R(s, ch, 0xb) = raw;
        }
        s->count[ch]++;
    }
    return 1;
}
static int spu_advance(Spu *s, int ch)
{
    s->accum_fp[ch] += s->rate_fp[ch];
    uint32_t n = s->accum_fp[ch] >> 16; s->accum_fp[ch] &= 0xffff;
    if (!n) return 1;
    int playing = 1;
    for (uint32_t i = 0; i < n; i++) {
        playing = spu_fetch(s, ch); if (!playing) break;
        if (spu_adpcm(s, ch) || spu_adpcm36(s, ch)) { s->shift[ch] += 4; if (s->shift[ch] >= 16) { s->shift[ch] = 0; spu_set_wave_addr(s, ch, spu_wave_addr(s, ch) + 1); if (spu_adpcm36(s, ch)) s->a36[ch].remaining--; } }
        else if (spu_16bit(s, ch)) spu_set_wave_addr(s, ch, spu_wave_addr(s, ch) + 1);
        else { s->shift[ch] += 8; if (s->shift[ch] >= 16) { s->shift[ch] = 0; spu_set_wave_addr(s, ch, spu_wave_addr(s, ch) + 1); } }
    }
    return playing;
}
static void spu_rampdown_tick(Spu *s, int ch)
{
    int old = spu_edd(s, ch); int off = (R(s, ch, 0xa) & 0xfe00) >> 9; int ne = (uint8_t)(old - off); if (ne > old) ne = 0;
    if (ne) { spu_set_edd(s, ch, ne); s->rampdown_frame[ch] = spu_rampdown_counts[P(s, ch, 3) & 7]; }
    else { s->ctrl[SC_STOP] |= 1u << ch; spu_stop(s, ch); }
}
static void spu_env_tick(Spu *s, int ch)
{
    int nc = spu_env_count(s, ch); int cur = spu_edd(s, ch);
    if (nc > 0) { nc--; spu_set_env_count(s, ch, nc); }
    if (nc == 0) {
        int target = (R(s, ch, 4) & 0x7f00) >> 8; int ne = cur; int inc = R(s, ch, 4) & 0x7f;
        if (ne != target) {
            if (R(s, ch, 4) & 0x80) { ne -= inc; if (ne < 0) ne = 0; else if (ne < target) ne = target; if (ne == 0) { s->ctrl[SC_STOP] |= 1u << ch; spu_stop(s, ch); return; } }
            else { ne += inc; if (ne >= target) ne = target; }
        }
        if (ne == target) {
            if (R(s, ch, 6) & 0x100) {
                int rc = ((R(s, ch, 6) & 0xfe00) >> 9) - 1;
                if (rc == 0) {
                    R(s, ch, 4) = s->rd(s->user, s->env_addr[ch]); R(s, ch, 6) = s->rd(s->user, s->env_addr[ch] + 1); R(s, ch, 0xa) = s->rd(s->user, s->env_addr[ch] + 2);
                    s->env_addr[ch] = spu_env_addr(s, ch) + (R(s, ch, 0xa) & 0x1ff);
                } else R(s, ch, 6) = (R(s, ch, 6) & ~0xfe00) | ((rc << 9) & 0xfe00);
            } else { R(s, ch, 4) = s->rd(s->user, s->env_addr[ch]); R(s, ch, 6) = s->rd(s->user, s->env_addr[ch] + 1); s->env_addr[ch] += 2; }
            spu_set_env_count(s, ch, R(s, ch, 6) & 0xff);
        } else spu_set_env_count(s, ch, R(s, ch, 6) & 0xff);
        spu_set_edd(s, ch, ne);
    }
}

/* one channel's stereo contribution (envelope, volume, pan) from its current sample registers */
static inline void spu_mix_ch(Spu *s, int ch, int *lt, int *rt)
{
    int32_t smp = (int16_t)(R(s, ch, 0xb) ^ 0x8000);
    if (!(s->ctrl[SC_CONTROL] & 0x200)) {
        int32_t prev = (int16_t)(R(s, ch, 9) ^ 0x8000); int lerp = (int)((s->accum_fp[ch] & 0xffff) >> 8);
        smp = ((smp * lerp) >> 8) + ((prev * (0x100 - lerp)) >> 8);
    }
    smp = (smp * spu_edd(s, ch)) >> 7;
    int vol = R(s, ch, 3) & 0x7f, pan = (R(s, ch, 3) & 0x7f00) >> 8, pl, pr;
    if (pan < 0x40) { pl = 0x7f * vol; pr = pan * 2 * vol; } else { pl = (0x7f - pan) * 2 * vol; pr = 0x7f * vol; }
    *lt += ((int16_t)smp * (int16_t)pl) >> 14; *rt += ((int16_t)smp * (int16_t)pr) >> 14;
}
static inline void spu_final(Spu *s, int lt, int rt, int *l, int *r)
{
    switch ((s->ctrl[SC_CONTROL] & 0xc0) >> 6) { case 0: lt >>= 4; rt >>= 4; break; default: lt >>= 2; rt >>= 2; break; }
    *l = (int16_t)((lt * (int16_t)s->ctrl[SC_MAINVOL]) >> 7); *r = (int16_t)((rt * (int16_t)s->ctrl[SC_MAINVOL]) >> 7);
}
/* one output sample (70312.5 Hz): advances the beat counter, every playing channel and returns stereo in l/r (16-bit scale) */
static void spu_sample(Spu *s, int *l, int *r)
{
    /* beat counter */
    if (s->cur_beat_base > 0) s->cur_beat_base--;
    if (s->cur_beat_base == 0) {
        s->cur_beat_base = s->ctrl[SC_BEATBASE];
        uint16_t bc = s->ctrl[SC_BEAT] & 0x3fff;
        if (bc > 0) { bc--; s->ctrl[SC_BEAT] = (s->ctrl[SC_BEAT] & ~0x3fff) | bc; }
        if (bc == 0 && (s->ctrl[SC_BEAT] & SPU_BIE)) { if (!(s->ctrl[SC_BEAT] & SPU_BIS)) spu_beats++; s->ctrl[SC_BEAT] |= SPU_BIS; }
    }
    int lt = 0, rt = 0;
    for (int ch = 0; ch < 16; ch++) {
        uint16_t m = 1u << ch;
        if (!(s->ctrl[SC_STATUS] & m)) continue;
        if (s->rate_fp[ch] == 0) {
            if (!(s->mix_valid & m)) { s->mix_l[ch] = s->mix_r[ch] = 0; spu_mix_ch(s, ch, &s->mix_l[ch], &s->mix_r[ch]); s->mix_valid |= m; }
            lt += s->mix_l[ch]; rt += s->mix_r[ch];
        } else {
            if (!spu_advance(s, ch)) continue;
            spu_mix_ch(s, ch, &lt, &rt);
        }
        if (s->ctrl[SC_RAMPDOWN] & m) { if (s->rampdown_frame[ch] > 0) s->rampdown_frame[ch]--; if (s->rampdown_frame[ch] == 0) { spu_rampdown_tick(s, ch); s->mix_valid &= ~m; } }
        else if (!(s->ctrl[SC_ENVMODE] & m)) { if (s->envclk_frame[ch] > 0) s->envclk_frame[ch]--; if (s->envclk_frame[ch] == 0) { spu_env_tick(s, ch); s->envclk_frame[ch] = spu_envclk_counts[spu_envclk(s, ch)]; s->mix_valid &= ~m; } }
    }
    spu_final(s, lt, rt, l, r);
}
/* Quiet stretch: every playing channel stands still (phase rate 0) and nothing ticks for a while, so the next samples are all the same. Skips up to maxn of them in one go (advancing
 * the envelope / ramp / beat counters by the skipped amount) and returns how many (0 = no, do a normal sample); l / r = the constant output. Bit-exact with calling spu_sample that often. */
static int spu_quiet_run(Spu *s, int maxn, int *l, int *r)
{
    int k = maxn;
    if (s->cur_beat_base > 0) { if (s->cur_beat_base - 1 < k) k = s->cur_beat_base - 1; }
    else if (s->ctrl[SC_BEATBASE] != 0 || (s->ctrl[SC_BEAT] & 0x3fff) != 0 || ((s->ctrl[SC_BEAT] & SPU_BIE) && !(s->ctrl[SC_BEAT] & SPU_BIS))) return 0;      /* the beat counter would count / raise its flag */
    if (k <= 0) return 0;
    uint16_t st = s->ctrl[SC_STATUS];
    for (int ch = 0; ch < 16 && k > 0; ch++) {
        if (!(st & (1u << ch))) continue;
        if (s->rate_fp[ch] != 0) return 0;
        uint16_t m = 1u << ch; int c;
        if (s->ctrl[SC_RAMPDOWN] & m) c = s->rampdown_frame[ch];
        else if (!(s->ctrl[SC_ENVMODE] & m)) c = s->envclk_frame[ch];
        else continue;
        if (c - 1 < k) k = c - 1;
    }
    if (k <= 0) return 0;
    int lt = 0, rt = 0;
    for (int ch = 0; ch < 16; ch++) {
        if (!(st & (1u << ch))) continue;
        spu_mix_ch(s, ch, &lt, &rt);
        uint16_t m = 1u << ch;
        if (s->ctrl[SC_RAMPDOWN] & m) s->rampdown_frame[ch] -= k; else if (!(s->ctrl[SC_ENVMODE] & m)) s->envclk_frame[ch] -= k;
    }
    if (s->cur_beat_base > 0) s->cur_beat_base -= k;
    spu_final(s, lt, rt, l, r);
    return k;
}
#undef R
#undef P
#endif
