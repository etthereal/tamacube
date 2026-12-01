/* Tamagotchi Smart emulator as a library (DLL) for the Windows player: the harness' memory/peripheral model (smart_pc.c) with a resumable run loop.
 * Build: python -m ziglang cc -O2 -shared -target x86_64-windows-gnu -o smart_win.dll smart_lib.c unsp_core.c */
#define main smart_pc_main
#include "smart_pc.h"
#undef main

#ifdef _WIN32
#define EXPORT __declspec(dllexport)
#else
#define EXPORT
#endif

#ifdef SM_NOW
static uint32_t prof_run, prof_ev, prof_spu;
#endif
static UnspCore LC; static uint64_t ev_frame, ev_t10, ev_t00, ev_t08, ev_rtc; static unsigned live_mask;
#ifndef SM_SLICE
#define SM_SLICE 1200                            /* cycles between event-loop passes (translated code runs until then; the interpreter stops after the same budget) */
#endif
#ifndef SM_SPU_BATCH_SHIFT
#define SM_SPU_BATCH_SHIFT 6                     /* sound is produced 64 samples (0.9 ms) at a time: every event-loop pass (28,000 a second) cost 10-15% of the board's time, even in silence */
#endif
#ifndef AUDIO_RING
#define AUDIO_RING (1 << 18)
#endif
#ifndef SM_ALLOC
#define SM_ALLOC(n) malloc(n)
#endif
static uint64_t spu_next_fp, spu_step_fp, out_step_fp, aacc_fp, spu_rate_fp; static int32_t mixl_i, mixr_i, an_i;
static int16_t *aring; static unsigned aw, ar; static double aacc, an; static double out_rate = 44100.0; static double mixl, mixr;
static uint64_t cyc_frame, cyc_t10, cyc_t00, cyc_t08, cyc_rtc, touch_next;
/* The frame interrupt comes 34.6 times a second on a real toy: the game takes one step per frame (animations, sound effects, timed messages),
 * and the "Welcome to Tama Work!" bubble (300 frames) stays 8.67 s, measured by the user with a stopwatch; at 60 it stayed 4.97 s. The pet's
 * needs follow the clock chip, not the frames (the same values at 34.6 and 60 over two hours), so the menu's "Fast" (60) only speeds up the rest. */
static double frame_hz = 34.6;



/* ---- idle skipping: the firmware sits in one of two "wait for the next frame" loops ([0x061d] == [0x061e]) most of the time. Instead of running those instructions, jump the clock to the
 * next hardware event (timer / frame / timebase / chip tick / touch sample); the sound samples in between are produced in bulk by the event loop. ---- */
#ifdef SM_PROFPC
static uint32_t pcb[0x8000];
EXPORT uint32_t sm_pcbucket(int i) { return pcb[i & 0x7fff]; }
#endif
static int sleeping; static uint64_t halt_end;
#define SLEEPING_CYCLES ((uint64_t)(cpu_hz / 2.0))   /* the game running this long since its last halt is awake */
static int irq2_always = -1;
static inline int irq2_on(void) { if (irq2_always < 0) irq2_always = getenv("IRQ2ALWAYS") != NULL; return shake_on || irq2_always; }
static uint64_t idle_skips, idle_cycles;
static uint32_t frame_irqs, frame_waits, touch_reads; static uint16_t wait_61d;     /* serial 'Q': frame interrupts raised, frames the game waited for, its touch reads */
static uint64_t next_event_cycles(void)
{
    uint64_t t = ev_frame;
    if (ev_t10 < t) t = ev_t10; if (ev_t00 < t) t = ev_t00; if (ev_t08 < t) t = ev_t08; if (irq2_on() && ev_rtc < t) t = ev_rtc; if (half_next < t) t = half_next;
    if (tb_period && tb_next < t) t = tb_next; if (adc_period && adc_next < t) t = adc_next; if (touch_pending && touch_due < t) t = touch_due;
    return t;
}
/* ---- replacing small firmware library functions by host code. SMVERIFY=1 runs the original function as well and compares the results (a self test on real call data). ---- */
extern uint64_t unsp_n_interp; static inline void hook_add(UnspCore *c, uint32_t a) { c->hookmask[a & 0xff] = 1; c->hookhi[((a >> 8) ^ (a >> 16)) & 0xff] = 1; }
static int quiet_off; static int fast_entries; static int tr_entries; static int smverify; static uint64_t ver_ok, ver_bad;
static struct { int active; uint32_t pc, sp; uint16_t exp[4]; int nret; uint32_t fn; } ver;
static int ver_check(UnspCore *c, uint32_t lpc)
{
    if (!ver.active || lpc != ver.pc || (c->r[U_SP] & 0xffff) != ver.sp) return 0;
    int bad = 0; for (int i = 0; i < ver.nret; i++) if ((uint16_t)c->r[1 + i] != ver.exp[i]) bad = 1;
    if (bad) { ver_bad++; if (ver_bad < 6) fprintf(stderr, "HLE MISMATCH fn %06x: got %04x %04x %04x %04x expected %04x %04x %04x %04x%c", ver.fn, c->r[1] & 0xffff, c->r[2] & 0xffff, c->r[3] & 0xffff, c->r[4] & 0xffff, ver.exp[0], ver.exp[1], ver.exp[2], ver.exp[3], 10); } else ver_ok++;
    ver.active = 0; return 0;
}
/* finish a replaced function: put the results in r1..r4 and return to the caller (or, when verifying, arm the check on the original's return) */
static int hle_finish(UnspCore *c, uint32_t fn, const uint16_t *res, int nret)
{
    if (smverify) {
        uint32_t sp = c->r[U_SP] & 0xffff; ver.active = 1; ver.fn = fn; ver.nret = nret; ver.sp = (sp + 2) & 0xffff; for (int i = 0; i < nret; i++) ver.exp[i] = res[i];
        ver.pc = (((uint32_t)RAM((sp + 1) & 0xffff) & 0x3f) << 16) | RAM((sp + 2) & 0xffff); hook_add(c, ver.pc);
        return 0;
    }
    for (int i = 0; i < nret; i++) c->r[1 + i] = res[i];
    unsp_host_retf(c); return 1;
}
static inline uint64_t arg64(uint32_t sp, int word) { return (uint64_t)RAM((sp + (uint32_t)word) & 0xffff) | ((uint64_t)RAM((sp + word + 1) & 0xffff) << 16) | ((uint64_t)RAM((sp + word + 2) & 0xffff) << 32) | ((uint64_t)RAM((sp + word + 3) & 0xffff) << 48); }
static uint64_t hle_batt, hle_delay_iters, hle_div; static unsigned hle_off;   /* bit mask of skips switched off (env NOHLE: 1 battery, 2 divide, 4 sleep delay, 8 delay_ms, 16 frame wait, 32 other delays, 128 the menu routines, 256 the pet's place at home, 512 the card download's loops) */
/* The pet's place at home. The home room starts one controller script by the pet's condition, and that script spawns the pet's
 * animation at a place counted from the room's middle. Most conditions use x 0 at floor height; four put the pet to the right, so it
 * stood in the lower-right quarter: script 0x16f (normal: "a810 01ab 0026 0038" at ROM 0x37b67f), 0x171 (happy, with its hearts),
 * 0x174 (speech bubble) and 0x16e (crying, at x 30). The owner wants it in the middle. tools/smart/centre_pet_rom.py makes a ROM with
 * those six x words set to 0; this does the same to an unpatched ROM as the game reads them: 0x01abaa is in the script interpreter,
 * just after it has stored a command's x operand in [bp+8]; [bp+3..4] points behind the word it came from. Only those six words are
 * touched: the room, the poop, the pet on the sofa (0x170) and every other scene keep their places, and so do the touch zones. */
static __attribute__((noinline)) void pet_spot(UnspCore *c)
{
    uint32_t bp = c->r[U_BP] & 0xffff;
    if ((hle_off & 256) || RAM((bp + 4) & 0xffff) != 0x0037) return;
    uint16_t at = (uint16_t)(RAM((bp + 3) & 0xffff) - 1), x = RAM((bp + 8) & 0xffff);
    if (at == 0xb681 || at == 0xb699 || at == 0xb69e || at == 0xb71b) { if (x == 38) RAM((bp + 8) & 0xffff) = 0; }
    else if (at == 0xb66b || at == 0xb676) { if (x == 30) RAM((bp + 8) & 0xffff) = 0; }
}
/* a counting loop that does nothing else: how many iterations can be skipped before the next hardware event? The cost of one iteration is learnt as the shortest pass seen
 * (an interrupt landing inside a pass only makes it longer). */
typedef struct { uint64_t lc, lpos, cpi; } LoopSkip;
static uint64_t loop_k(UnspCore *c, LoopSkip *ls, uint64_t pos, uint64_t remain)
{
    if (ls->lc && pos == ls->lpos + 1 && c->cycles > ls->lc) { uint64_t d = c->cycles - ls->lc; if (!ls->cpi || d < ls->cpi) ls->cpi = d; }
    ls->lc = c->cycles; ls->lpos = pos;
    if (!ls->cpi || remain <= 16) return 0;
    uint64_t t = next_event_cycles(); if (t <= c->cycles) return 0;
    uint64_t k = (t - c->cycles) / ls->cpi; if (k > remain - 8) k = remain - 8;
    if (k < 8) return 0;
    c->cycles += k * ls->cpi; ls->lc = c->cycles; ls->lpos = pos + k; hle_delay_iters += k; c->stop = 1;
    return k;
}
/* ---- native versions of small firmware routines that are busy in the menus; SMVERIFY compares them with the originals on real data ---- */
static inline int32_t rom_i32(uint32_t a) { return (int32_t)((uint32_t)FL_RD(a - 0x9000u) | ((uint32_t)FL_RD(a + 1 - 0x9000u) << 16)); }
/* the table search behind the game's angle maths: the index (0..0x400) whose table value is nearest to |x|; 0x800 - index for a negative x */
static uint32_t hle_table_search(int32_t x)
{
    const uint32_t tbl = 0x092a2eu; int32_t v = x < 0 ? (int32_t)(0u - (uint32_t)x) : x, lo = 0, hi = 0x400, mid = 0x200;
    for (;;) {
        int32_t t = rom_i32(tbl + 2u * (uint32_t)mid);
        if (t == v) break;
        if (t > v) hi = mid - 1; else lo = mid + 1;
        mid = (int32_t)(((int64_t)lo + hi) >> 1);
        if (hi - lo <= 0) break;
    }
    int32_t t = rom_i32(tbl + 2u * (uint32_t)mid);
    if (t != v) {
        int32_t e1 = (int32_t)((uint32_t)v - (uint32_t)t), c = t < v ? mid + 1 : mid - 1, e2 = (int32_t)((uint32_t)v - (uint32_t)rom_i32(tbl + 2u * (uint32_t)c));
        if (e1 < 0) e1 = (int32_t)(0u - (uint32_t)e1);
        if (e2 < 0) e2 = (int32_t)(0u - (uint32_t)e2);
        if (e1 > e2) mid = c;
    }
    return x < 0 ? (uint32_t)(0x800 - mid) : (uint32_t)mid;
}
/* integer square root by repeated division, in 24.8 */
static uint32_t hle_sqrt(int32_t n)
{
    if (n == 0) return 0;
    int32_t x = n, y;
    do {
        y = x;
        int neg = ((n ^ y) & 0x80000000u) != 0; uint32_t ua = n < 0 ? 0u - (uint32_t)n : (uint32_t)n, ub = y < 0 ? 0u - (uint32_t)y : (uint32_t)y, q;
        if (ub == 0) q = neg ? 0x80000000u : 0x7fffffffu; else { q = ua / ub; if (neg) q = 0u - q; }
        x = (int32_t)(q + (uint32_t)y) >> 1;
    } while (x < y);
    return (uint32_t)y << 8;
}
/* which of the 16 sprite slots of a set holds the 4-word key at [0x0b23]: (set << 8) | slot, or -1 */
static uint16_t hle_find_slot(uint16_t set)
{
    uint32_t p = 0x620u + (uint32_t)((int32_t)(int16_t)set * 0x141);
    for (unsigned i = 0; i < 16; i++, p += 4) {
        unsigned k = 0;
        while (k < 4 && RAM((p + k) & 0xffff) == RAM(0x0b23 + k)) k++;
        if (k == 4) return (uint16_t)((set << 8) | i);
    }
    return 0xffff;
}
/* 0x060157: a free slot of the set for that key: mark it in the set's bitmap and copy the key in. 16, 16, 4 or 1 slots by the key's format, each 16 / slots entries wide. */
static uint16_t hle_alloc_slot(uint16_t set)
{
    uint16_t format = RAM(0x0b23) >> 11, slots = FL_RD(0x0957fau + format - 0x9000u);
    uint32_t bitmap = 0x061fu + (uint32_t)((int32_t)(int16_t)set * 0x141);
    for (uint16_t i = 0; (int16_t)i < (int16_t)slots; i++) {
        uint16_t bit = FL_RD(0x0957bau + ((uint32_t)format << 4) + i - 0x9000u), bits = RAM(bitmap & 0xffff);
        if (bits & bit) continue;
        RAM(bitmap & 0xffff) = (uint16_t)(bits | bit);
        uint16_t entry = (uint16_t)(i * (16 / slots));
        for (unsigned k = 0; k < 4; k++) RAM((bitmap + 1 + ((uint32_t)entry << 2) + k) & 0xffff) = RAM(0x0b23 + k);
        return (uint16_t)(entry | (set << 8));
    }
    return 0xffff;
}
/* 0x0600c0: the slot for the key at [0x0b23], found or new. The sprite routine's key always has bit 0 clear, which means sets 1 and 3. */
static uint16_t hle_slot(void)
{
    for (uint16_t set = 1; set <= 3; set += 2) {
        uint16_t r = hle_find_slot(set);
        if (r != 0xffff) return r;
        r = hle_alloc_slot(set);
        if (r != 0xffff) return r;
    }
    return 0x100;
}
/* The game's sprite submit routine, 0x0451c9: packs each cel of a sprite into the tables at 0x0b35 and 0x0cb5. It reads the sprite (o) and frame (f) records wherever they are, RAM or flash. */
static inline uint16_t hle_w(uint32_t p) { uint32_t a = (((p >> 16) & 0x3f) << 16) | (p & 0xffff); return a < 0x9000 ? RAM(a) : FL_RD(a - 0x9000u); }
static inline uint32_t hle_l(uint32_t p) { return (uint32_t)hle_w(p) | ((uint32_t)hle_w(p + 1) << 16); }
static void hle_sprite(uint32_t o)
{
    uint16_t flags = hle_w(o + 0x0d), attr = hle_w(o + 0x0b), pal = hle_w(o + 0x0e), id = hle_w(o + 0x0c);
    if ((flags >> 12) & 1) return;
    uint32_t cels = hle_l(o);
    uint16_t dim = hle_w(cels + 1), fh = dim >> 8, fl = dim & 0xff, fr = (uint16_t)((uint32_t)(id & 0xff) * fl);
    uint32_t f = hle_l(o + 2) + ((uint32_t)(uint16_t)((uint32_t)fh * fr) << 2);
    uint16_t w3 = hle_w(f + 3);
    int16_t xs = (int16_t)(4 << ((w3 >> 4) & 3)), ys = (int16_t)(4 << ((w3 >> 6) & 3));
    int16_t n = (int16_t)((int32_t)(int16_t)fl * (int32_t)(int16_t)fh), sx = (flags & 1) ? -1 : 1, sy = (flags & 2) ? -1 : 1;
    uint16_t slot = 0xffff, m = (uint16_t)((uint32_t)(uint16_t)(((w3 & 3) + 1) << 1) * hle_w(0x095bd7u + (((w3 >> 6) & 3u) << 2) + ((w3 >> 4) & 3u)));
    uint32_t tiles = hle_l(o + 6);
    for (;;) {
        if (--n < 0) return;
        uint16_t count = RAM(0x0b32);
        if (count > 0x5f) return;
        int16_t x = (int16_t)(hle_w(o + 9) + (uint16_t)((int16_t)hle_w(f + 1) * sx) + RAM(0x0b30));
        int16_t y = (int16_t)((uint16_t)(-(int16_t)((int16_t)hle_w(f + 2) * sy)) - hle_w(o + 0x0a) + RAM(0x0b31) + 0xf0);
        int off = 0;
        if ((flags >> 9) & 1) off = x < (int16_t)(-0xa0 - xs) || x > (int16_t)(xs + 0xa0) || y < (int16_t)(ys - 0x70) || y > (int16_t)(ys + 0x7f);
        if (!off) {
            uint16_t cw = hle_w(f + 3);
            if (slot == 0xffff) {
                uint16_t k0 = (uint16_t)(RAM(0x0b23) & 0xfffe);
                k0 = (uint16_t)((k0 & ~2u) | (((flags >> 11) & 1u) << 1));
                k0 = (uint16_t)((k0 & ~4u) | (((flags >> 10) & 1u) << 2));
                k0 = (uint16_t)((k0 & 0x07ff) | ((cw & 3u) << 11));
                k0 = (uint16_t)((k0 & 0xffe7) | ((pal & 3u) << 3));
                k0 = (uint16_t)((k0 & 0xf81f) | (((pal >> 2) & 0x3fu) << 5));
                RAM(0x0b23) = k0; RAM(0x0b24) = (uint16_t)((pal & 0xff00) | (id >> 8)); RAM(0x0b25) = hle_w(o + 4); RAM(0x0b26) = hle_w(o + 5);
                slot = hle_slot();
            }
            uint32_t a = ((uint32_t)hle_w(f) * m + tiles) >> 3;
            uint16_t w18 = (uint16_t)((cw & 0xcfff) | (((attr >> 12) & 3u) << 12));
            w18 = (uint16_t)((w18 & ~0x4000u) | ((((flags >> 2) & 0x7fu) <= 0x3f ? 1u : 0u) << 14));
            w18 = (uint16_t)((w18 & ~4u) | ((flags & 1u) << 2));
            w18 = (uint16_t)((w18 & ~8u) | (((flags >> 1) & 1u) << 3));
            w18 = (uint16_t)((w18 & 0xf0ff) | ((slot & 0xfu) << 8));
            w18 = (uint16_t)((w18 & 0x7fff) | ((uint16_t)((uint16_t)((slot >> 8) - 1) >> 1) << 15));
            uint32_t d = 0x0b35u + ((uint32_t)count << 2);
            RAM(d) = (uint16_t)a; RAM(d + 1) = (uint16_t)(((uint16_t)x & 0x3ff) | (attr << 10)); RAM(d + 2) = (uint16_t)(((uint16_t)y & 0x3ff) | ((attr >> 6) << 10)); RAM(d + 3) = w18;
            RAM(0x0cb5 + count) = (uint16_t)((attr & 0xc000) | (((flags >> 2) & 0x3fu) << 8) | ((a >> 16) & 0x7f));
            RAM(0x0b32) = (uint16_t)(count + 1);
        }
        f += 4;
    }
}
#ifndef SM_NO_FILE
/* SVONLY=1 (or SMVERIFY): the native sprite routine's memory results are kept, the original runs on the state from before, and the two are compared where it returns. Use with NOTR=1 NOFAST=1. */
#define HLE_SPRITE_FROM 0x061f
#define HLE_SPRITE_MEM (0x0d15 - HLE_SPRITE_FROM)
static uint16_t sv_pre[HLE_SPRITE_MEM], sv_exp[HLE_SPRITE_MEM]; static struct { int active; uint32_t pc, sp; } sv; static uint64_t sv_ok, sv_bad; static int sv_on;
EXPORT void sm_sprite_stats(uint64_t *o) { o[0] = sv_ok; o[1] = sv_bad; }
#endif
/* A TamaSma Card download ran at 3 to 10 % of real time on the board (about 100 million interpreted instructions; the screen black for
 * 17 s, then "LOADING" for 50). More than half of them are in four loops, done here in one go, all but the last pass, which the game's own
 * code still makes (so every register and flag ends as it would):
 *   0x08f849  the card's bulk read: bp bytes from the SPI port into r3:r4, two to a word (the whole routine, as it takes no decision)
 *   0x070b96  the sum of the 0x800 words just read ([bp+0x58] counts, [bp+0x56] the sum, the buffer at [bp+0x64..0x65] + 0x8b)
 *   0x070d43  the sum of the 0x800 words just written, read back from the flash ([bp+5] counts, from [bp+2..3], into [bp+0xd..0xe] + 0x82)
 *   0x0001ef  the page program loop of the routine the game runs from RAM: bp words from [r2] to the flash chip, low byte then high
 * They take no emulated time. NOHLE=512 switches them off. No static data: the board's internal RAM has none to spare. */
static __attribute__((noinline)) int card_hle(UnspCore *c, uint32_t lpc)
{
    uint32_t bp = c->r[U_BP] & 0xffff;
    if (hle_off & 512) return 0;
    if (lpc == 0x08f849) {
        uint32_t n = bp, q = ((uint32_t)(c->r[3] & 0x3f) << 16) | (c->r[4] & 0xffff);
        if (!n || smverify || !CARD_SEL() || q + (n + 1) / 2 > 0x7000) return 0;
        for (; n >= 2; n -= 2) { uint16_t lo, hi; card_tx(0); lo = card_reg(0x7944, 0); card_tx(0); hi = card_reg(0x7944, 0); RAM(q) = (uint16_t)(lo | (hi << 8)); q++; }
        if (n) { card_tx(0); RAM(q) = card_reg(0x7944, 0); }
        c->r[U_SR] = (c->r[U_SR] & 0x03ff) | ((c->r[3] & 0x3f) << 10);                /* the routine leaves ds = r3 */
        { uint16_t r[1] = { 0 }; return hle_finish(c, lpc, r, 1); }
    }
    if (lpc == 0x070b96) {
        uint32_t i = RAM((bp + 0x58) & 0xffff), q = ((uint32_t)RAM((bp + 0x64) & 0xffff) | ((uint32_t)RAM((bp + 0x65) & 0xffff) << 16)) + 0x8b;
        if (i < 0x7ff && q + 0x800 <= 0x7000) { uint16_t sum = RAM((bp + 0x56) & 0xffff); for (; i < 0x7ff; i++) sum = (uint16_t)(sum + RAM(q + i)); RAM((bp + 0x56) & 0xffff) = sum; RAM((bp + 0x58) & 0xffff) = (uint16_t)i; }
    } else if (lpc == 0x070d43) {
        uint32_t i = RAM((bp + 5) & 0xffff), from = (uint32_t)RAM((bp + 2) & 0xffff) | ((uint32_t)RAM((bp + 3) & 0xffff) << 16);
        uint32_t q = ((uint32_t)RAM((bp + 0xd) & 0xffff) | ((uint32_t)RAM((bp + 0xe) & 0xffff) << 16)) + 0x82;
        if (i < 0x7ff && q < 0x7000 && from >= 0x9000) { uint16_t sum = RAM(q); for (; i < 0x7ff; i++) sum = (uint16_t)(sum + hle_w(from + i)); RAM(q) = sum; RAM((bp + 5) & 0xffff) = (uint16_t)i; }
    } else if (RAM(0x1ef) == 0x92c2 && RAM(0x1f0) == 0xd319 && RAM(0x1f1) == 0x7b45 && RAM(0x209) == 0x2a41 && RAM(0x20a) == 0x4e5c) {   /* 0x0001ef, and that routine is what is in RAM */
        uint32_t n = bp, q = c->r[2] & 0xffff;
        if (n > 1 && q + n <= 0x7000) {
            for (; n > 1; n--, q++) { uint16_t w = RAM(q); c->wr(c, 0x7b45, w); c->wr(c, 0x7b45, (uint16_t)(w >> 8)); }   /* through the pointer: a second direct call would stop the compiler folding io_write into wr, which moves 1.4 KB of the board's instruction RAM about */
            c->r[2] = (c->r[2] & ~0xffffu) | q; c->r[U_BP] = (c->r[U_BP] & ~0xffffu) | 1;
        }
    }
    return 0;
}
/* Connect > SPEAK / LISTEN starts by timing the chip: at 0x07403b it waits for 384 TimeBase C ticks, at 0x0739bd three times for 129 more
 * (RAM 0x61a counts them in the interrupt), and in between it does nothing but kick the watchdog: 45 million instructions on the toy, 20
 * seconds of the board for three quarters of a second of the game. While the count is short of its mark the time goes to the next
 * hardware event, as in the frame wait. The LISTEN side also sits in the delay of its microphone set-up (0x0917a0: r2 counts 20,000 down,
 * 150 times over, 6 million instructions), skipped like the other counting loops. Only where the code is the one this was read from. A
 * function of its own, not inlined: idle_hook is called for every hooked address and must stay small. Returns 1 when time was skipped. */
static __attribute__((noinline)) int connect_wait(UnspCore *c, uint32_t lpc)
{
    static LoopSkip ls_mic;
    if (lpc == 0x0917a3) {
        uint32_t r2 = c->r[2] & 0xffff;
        if ((hle_off & 32) || mem24(0x0917a3) != 0x2441 || mem24(0x0917a4) != 0x4e42 || r2 <= 20) return 0;
        uint64_t k = loop_k(c, &ls_mic, 0x10000u - r2, r2 - 1);
        if (k) c->r[2] = (c->r[2] & ~0xffffu) | (uint16_t)(r2 - k);
        return k != 0;
    }
    const int mark = lpc == 0x07403b ? 0x17f : 0x80; const uint32_t cmp = lpc == 0x07403b ? 0x07403fu : 0x0739c1u;
    if ((hle_off & 16) || (int16_t)RAM(0x61a) > mark || mem24(cmp) != 0x490c || mem24(cmp + 1) != (uint16_t)mark) return 0;
    if (mem24(lpc) != 0xfe00 || mem24(lpc + 1) != 0x990c || mem24(lpc + 2) != 0x061a) return 0;
    uint64_t t = next_event_cycles();
    if (t <= c->cycles + 40) return 0;
    idle_skips++; idle_cycles += t - c->cycles; c->cycles = t; c->stop = 1;
    return 1;
}
static int restart_pending;
static uint32_t chip_restarts, restart_why[6];   /* restarts the firmware asked for; at the last one: sp, then the stack's top words (who called it) and the game state */
static int idle_hook(UnspCore *c, uint32_t lpc)
{
    static LoopSkip ls_sleep, ls_ms, ls_ram, ls_n, ls_32;
    if (lpc == 0x020047) { touch_reads++; RAM(0x0f1d) = (uint16_t)((live_mask & 0xf) << 8); return 0; }   /* the game reading the touch channels once a step: the firmware's filter (timer interrupt, up to 2000 times a second) overwrites [0x0f1d] with its own slow result, so the board's touch is put there just before the read */
    if (lpc == 0x091892) {
        uint32_t sp = c->r[U_SP] & 0xffff; restart_why[0] = sp;
        for (int k = 1; k <= 4; k++) restart_why[k] = RAM((sp + k) & 0xffff);
        restart_why[5] = RAM(0x494); restart_pending = 1; c->stop = 1; return 1;
    }       /* the firmware restarts the chip: it clears a port bit and spins here (0x091857). It does this when a lookup fails, too. */
    if (lpc == 0x091496 && !(hle_off & 2)) {                       /* signed 32-bit divide (software, ~450 instructions): args [sp+3..4] / [sp+5..6], result r1:r2 */
        uint32_t sp = c->r[U_SP] & 0xffff;
        int32_t a = (int32_t)((uint32_t)RAM((sp + 3) & 0xffff) | ((uint32_t)RAM((sp + 4) & 0xffff) << 16)), b = (int32_t)((uint32_t)RAM((sp + 5) & 0xffff) | ((uint32_t)RAM((sp + 6) & 0xffff) << 16));
        int neg = ((a ^ b) & 0x80000000) != 0; uint32_t ua = a < 0 ? 0u - (uint32_t)a : (uint32_t)a, ub = b < 0 ? 0u - (uint32_t)b : (uint32_t)b, q;
        if (ub == 0) q = neg ? 0x80000000u : 0x7fffffffu; else { q = ua / ub; if (neg) q = 0u - q; }
        uint16_t r[2] = { (uint16_t)q, (uint16_t)(q >> 16) }; hle_div++;
        return hle_finish(c, lpc, r, 2);
    }
#ifndef SM_NO_FILE
    if (sv_on && sv.active && lpc == sv.pc && (c->r[U_SP] & 0xffff) == sv.sp) {
        int bad = -1; sv.active = 0;
        for (int i = 0; i < HLE_SPRITE_MEM; i++) if (RAM(HLE_SPRITE_FROM + i) != sv_exp[i]) { bad = i; break; }
        if (bad < 0) sv_ok++; else { sv_bad++; if (sv_bad < 8) fprintf(stderr, "SPRITE MISMATCH at %04x: original %04x native %04x (returning to %06x)\n", HLE_SPRITE_FROM + bad, RAM(HLE_SPRITE_FROM + bad), sv_exp[bad], lpc); }
    }
#endif
    if (smverify && ver_check(c, lpc)) return 0;
    if (lpc == 0x01abaa) { pet_spot(c); return 0; }
    if (lpc == 0x08f849 || lpc == 0x070b96 || lpc == 0x070d43 || lpc == 0x0001ef) return card_hle(c, lpc);
    if (lpc == 0x0451c9 && !(hle_off & 128)) {
        uint32_t sp = c->r[U_SP] & 0xffff, o = (uint32_t)RAM((sp + 3) & 0xffff) | ((uint32_t)RAM((sp + 4) & 0xffff) << 16);
#ifndef SM_NO_FILE
        if (sv_on) {
            if (sv.active) return 0;
            for (int i = 0; i < HLE_SPRITE_MEM; i++) sv_pre[i] = RAM(HLE_SPRITE_FROM + i);
            hle_sprite(o);
            for (int i = 0; i < HLE_SPRITE_MEM; i++) { sv_exp[i] = RAM(HLE_SPRITE_FROM + i); RAM(HLE_SPRITE_FROM + i) = sv_pre[i]; }
            sv.active = 1; sv.sp = (sp + 2) & 0xffff; sv.pc = (((uint32_t)RAM((sp + 1) & 0xffff) & 0x3f) << 16) | RAM((sp + 2) & 0xffff); hook_add(c, sv.pc);
            return 0;
        }
#endif
        hle_sprite(o); unsp_host_retf(c); return 1;
    }
    if (lpc == 0x06010f && !(hle_off & 128)) { uint32_t sp = c->r[U_SP] & 0xffff; uint16_t r[1] = { hle_find_slot(RAM((sp + 3) & 0xffff)) }; return hle_finish(c, lpc, r, 1); }
    if (lpc == 0x078261 && !(hle_off & 128)) { uint32_t sp = c->r[U_SP] & 0xffff; uint32_t q = hle_table_search((int32_t)((uint32_t)RAM((sp + 3) & 0xffff) | ((uint32_t)RAM((sp + 4) & 0xffff) << 16))); uint16_t r[2] = { (uint16_t)q, (uint16_t)(q >> 16) }; return hle_finish(c, lpc, r, 2); }
    if (lpc == 0x07818b && !(hle_off & 128)) { uint32_t sp = c->r[U_SP] & 0xffff; uint32_t q = hle_sqrt((int32_t)((uint32_t)RAM((sp + 3) & 0xffff) | ((uint32_t)RAM((sp + 4) & 0xffff) << 16))); uint16_t r[2] = { (uint16_t)q, (uint16_t)(q >> 16) }; return hle_finish(c, lpc, r, 2); }
    if (lpc == 0x09224f && !(hle_off & 64)) {                       /* 64-bit multiply (low 64 bits): args [sp+3..6] x [sp+7..10] -> r1..r4 */
        uint32_t sp = c->r[U_SP] & 0xffff; uint64_t p = arg64(sp, 3) * arg64(sp, 7); uint16_t r[4] = { (uint16_t)p, (uint16_t)(p >> 16), (uint16_t)(p >> 32), (uint16_t)(p >> 48) };
        return hle_finish(c, lpc, r, 4);
    }
    if (lpc == 0x092436 && !(hle_off & 64)) {                       /* 64-bit arithmetic shift right: value [sp+3..6], count [sp+7] & 0x3f */
        uint32_t sp = c->r[U_SP] & 0xffff; int64_t v = (int64_t)arg64(sp, 3); unsigned n = RAM((sp + 7) & 0xffff) & 0x3f; int64_t q = v >> n; uint64_t u = (uint64_t)q;
        uint16_t r[4] = { (uint16_t)u, (uint16_t)(u >> 16), (uint16_t)(u >> 32), (uint16_t)(u >> 48) };
        return hle_finish(c, lpc, r, 4);
    }
    if (lpc == 0x092470 && !(hle_off & 64)) {                       /* 64-bit shift left: value [sp+3..6], count [sp+7] & 0x3f */
        uint32_t sp = c->r[U_SP] & 0xffff; uint64_t v = arg64(sp, 3); unsigned n = RAM((sp + 7) & 0xffff) & 0x3f; uint64_t u = v << n;
        uint16_t r[4] = { (uint16_t)u, (uint16_t)(u >> 16), (uint16_t)(u >> 32), (uint16_t)(u >> 48) };
        return hle_finish(c, lpc, r, 4);
    }
    if (lpc == 0x08b5af && !(hle_off & 1)) {                       /* the battery level calculation (90 averaged reads + software double maths, every frame): answer with the current level */
        RAM(0x5ea) = 0x0a81; RAM(0x5eb) = 0x40a8;   /* the routine also leaves the voltage here as a float: 5.25, what it works out from this model's reading once its 90 samples are in. A card download refuses below 3.6 V ("CHARGE BATTERY", 0x00cef9), and without this the value stayed at what the set-up routine (0x08b72a) made of its first reading after a cold start, 3.33, or at 0 */
        uint16_t r[1] = { RAM(0x5f0) }; hle_batt++; if (smverify) return 0; return hle_finish(c, lpc, r, 1);
    }
    if (unsp_irq_takeable(c)) goto normal;
    if (lpc == 0x000000 && !(hle_off & 32)) {                       /* the delay routine copied into RAM at boot: nop x8, r1 -= 1, jne 0 */
        uint32_t r1 = c->r[1] & 0xffff;
        if (r1 > 20) { uint64_t k = loop_k(c, &ls_ram, 0x10000u - r1, r1 - 1); if (k) { c->r[1] = (c->r[1] & ~0xffffu) | (uint16_t)(r1 - k); return 1; } }
        goto normal;
    }
    if (lpc == 0x077969 && !(hle_off & 32)) {                       /* delay: [bp+1] counts up to [bp+0] */
        uint32_t bp = c->r[U_BP] & 0xffff, cnt = RAM((bp + 1) & 0xffff), lim = RAM(bp);
        if (lim > cnt + 20) { uint64_t k = loop_k(c, &ls_n, cnt, lim - cnt); if (k) { RAM((bp + 1) & 0xffff) = (uint16_t)(cnt + k); return 1; } }
        goto normal;
    }
    if (lpc == 0x07798b && !(hle_off & 32)) {                       /* delay: 32-bit counter [bp+2..3] counts up to [bp+0..1] */
        uint32_t bp = c->r[U_BP] & 0xffff;
        uint32_t cnt = (uint32_t)RAM((bp + 2) & 0xffff) | ((uint32_t)RAM((bp + 3) & 0xffff) << 16), lim = (uint32_t)RAM(bp) | ((uint32_t)RAM((bp + 1) & 0xffff) << 16);
        if (lim > cnt + 20) { uint64_t k = loop_k(c, &ls_32, cnt, lim - cnt); if (k) { cnt += (uint32_t)k; RAM((bp + 2) & 0xffff) = (uint16_t)cnt; RAM((bp + 3) & 0xffff) = (uint16_t)(cnt >> 16); return 1; } }
        goto normal;
    }
    if (lpc == 0x077cab && !(hle_off & 8)) {                        /* delay_ms(): inner counter [bp+1] counts to 0xc1b kicking the watchdog */
        uint32_t bp = c->r[U_BP] & 0xffff, cnt = RAM((bp + 1) & 0xffff);
        if (cnt < 0xc1c) { uint64_t k = loop_k(c, &ls_ms, cnt, 0xc1cu - cnt); if (k) { RAM((bp + 1) & 0xffff) = (uint16_t)(cnt + k); return 1; } }
        goto normal;
    }
    if (lpc == 0x091a32 && !(hle_off & 4)) {                        /* the "going to sleep" delay: a 32-bit counter [bp+0..1] counted up to 0xf423f, doing nothing */
        uint32_t bp = c->r[U_BP] & 0xffff, cnt = (uint32_t)RAM(bp) | ((uint32_t)RAM((bp + 1) & 0xffff) << 16);
        if (cnt < 0xf4240u) { uint64_t k = loop_k(c, &ls_sleep, cnt, 0xf4240u - cnt); if (k) { cnt += (uint32_t)k; RAM(bp) = (uint16_t)cnt; RAM((bp + 1) & 0xffff) = (uint16_t)(cnt >> 16); return 1; } }
        goto normal;
    }
    if (lpc == 0x07403b || lpc == 0x0739bd || lpc == 0x0917a3) { if (connect_wait(c, lpc)) return 1; goto normal; }   /* Connect's waits */
    if ((lpc == 0x08ae9f || lpc == 0x08aeb7) && !(hle_off & 16) && RAM(0x61d) == RAM(0x61e)) {   /* waiting for the next frame: jump to the next hardware event */
        if (RAM(0x61d) != wait_61d) { wait_61d = RAM(0x61d); frame_waits++; }
        uint64_t t = next_event_cycles();
        if (t > c->cycles + 40) { idle_skips++; idle_cycles += t - c->cycles; c->cycles = t; c->stop = 1; return 1; }
    }
normal:
    return 0;
}

/* everything except loading the ROM (the Windows player reads a file; the ESP32 build attaches its SD-card page cache first) */
EXPORT int sm_boot(double hz)
{
    if (hz > 0) cpu_hz = hz;
    if (!aring) aring = (int16_t *)SM_ALLOC(AUDIO_RING * sizeof(int16_t));
    if (!cd) { cd = (SmCard *)SM_ALLOC(sizeof(SmCard)); memset(cd, 0, sizeof(SmCard)); }      /* the card slot, empty: see SmCard */
    spu.rd = spu_mem; spu_reset(&spu); RAM_CLEAR();
    spu_step_fp = (uint64_t)(cpu_hz / SPU_RATE * 65536.0); spu_next_fp = spu_step_fp; out_step_fp = (uint64_t)(out_rate * 65536.0); spu_rate_fp = (uint64_t)(SPU_RATE * 65536.0); aacc_fp = 0; mixl_i = mixr_i = an_i = 0;
    memset(&LC, 0, sizeof LC); LC.rd = rd; LC.wr = wr; LC.vectorbase = 0xfff0;
#ifdef SM_HOOKS
    LC.hook = hook; memset(LC.hookmask, 1, sizeof LC.hookmask); memset(LC.hookhi, 1, sizeof LC.hookhi);       /* per-instruction debug hook (PCDUMP / CALLLOG / PROF): slow, off by default */
#else
    smverify = getenv("SMVERIFY") != NULL;
#ifndef SM_NO_FILE
    sv_on = smverify || getenv("SVONLY") != NULL;
#endif
    hle_off = getenv("NOHLE") ? (unsigned)strtoul(getenv("NOHLE"), 0, 0) : 0;
    if (!getenv("NOIDLE")) { LC.hook = idle_hook; static const uint32_t hooked[] = { 0x08ae9f, 0x08aeb7, 0x08b5af, 0x091496, 0x077cab, 0x000000, 0x077969, 0x07798b, 0x09224f, 0x092436, 0x092470, 0x091a32, 0x091892, 0x06010f, 0x078261, 0x07818b, 0x0451c9, 0x020047, 0x01abaa, 0x08f849, 0x070b96, 0x070d43, 0x0001ef, 0x07403b, 0x0739bd, 0x0917a3 }; for (unsigned i = 0; i < sizeof hooked / sizeof hooked[0]; i++) hook_add(&LC, hooked[i]); }
#endif
    quiet_off = getenv("NOQUIET") != NULL; unsp_reset(&LC); tr_entries = (getenv("NOTR") || smverify) ? 0 : unsp_tr_init(&LC, 1); fast_entries = (getenv("NOFAST") || smverify) ? 0 : unsp_fast_init(&LC, 1); LC.r[U_PC] = 0x918e; LC.r[U_SR] = (LC.r[U_SR] & ~0x3f);
    cyc_frame = (uint64_t)(cpu_hz / frame_hz); cyc_t10 = (uint64_t)(cpu_hz / 2000.0); cyc_t00 = cyc_t10 * 10; cyc_t08 = cyc_t10 * 100; cyc_rtc = (uint64_t)(cpu_hz / 3.0);
    half_next = (uint64_t)(cpu_hz / 2.0); half_n = 0; sbus_reg[0x40] = 0; tb_next = 0; tb_period = 0; ev_frame = cyc_frame; ev_t10 = cyc_t10; ev_t00 = cyc_t00; ev_t08 = cyc_t08; ev_rtc = cyc_rtc; touch_next = 0;
    return 0;
}
#ifndef SM_NO_FILE
EXPORT int sm_init(const char *rom, const char *save_path, double hz)
{
    FILE *f = fopen(rom, "rb"); if (!f) return 1;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    flash = (uint16_t *)malloc(sz); if (fread(flash, 1, sz, f) != (size_t)sz) return 2; fclose(f); flash_words = sz / 2;
    if (save_path) { FILE *s = fopen(save_path, "rb"); if (s) { fseek(s, 0, SEEK_END); long ss = ftell(s); fseek(s, 0, SEEK_SET); if (ss == sz) { if (fread(flash, 1, sz, s) != (size_t)sz) return 3; } fclose(s); } }
    return sm_boot(hz);
}
#endif
/* bit 0..3 = touch channels (0 = bottom-right, 1 = top-right, 2 = top-left, 3 = bottom-left), bit 4 = the middle button.
 * The channels go straight into [0x0f1d], the result of the firmware's touch filter: the filter takes 350 ms to see a touch and 480 ms to see it end, too slow for its own swipe detection (a swipe stays 50..200 ms in a zone). */
EXPORT void sm_input(unsigned mask) { if ((mask & 16) && (io[0x86f] & 4)) { io[0x8ab] |= 0x400; io[0x81f] |= 0x80; sleeping = 0; } live_mask = mask; touches[0].lo = 0; touches[0].hi = ~0ull; touches[0].mask = mask; ntouches = 1; RAM(0x0f1d) = (uint16_t)((mask & 0xf) << 8); }

/* everything starts again except the flash and the clock chip (its counter and its registers: the game checks its marker, register 0x02 = 0x5a,
 * and sets the default date when it is missing); emulated time goes on, so the host's pacing does not notice */
static void chip_restart(void)
{
    uint64_t now = LC.cycles;
    halted = 0; sleeping = 0; chip_restarts++;
    sm_boot(0);
    LC.cycles = now; ev_frame += now; ev_t10 += now; ev_t00 += now; ev_t08 += now; ev_rtc += now; half_next += now; spu_next_fp += now << 16; last_cycles = now;
}
/* The frame snapshot (see ppu_regs in smart_ppu.h). The display asks for one (sm_frame_snap_request); the game's core takes it at the next frame
 * interrupt, before the game's handler runs, when the last frame's picture is complete; the display then draws from it (sm_picture565_snap).
 * Drawing from live memory caught the game between writing a sprite and writing its palette: black lines. 7 KB, from SM_ALLOC (PSRAM on the board). */
static uint16_t *snap_buf;                                 /* registers 0x7000..0x71ff, then the palette, then the sprites */
static volatile int snap_want, snap_ready;
static __attribute__((noinline)) void snap_take(void)
{
    memcpy(snap_buf, RAMP(0x7000), PPU_SNAP_REGS * sizeof(uint16_t));
    memcpy(snap_buf + PPU_SNAP_REGS, palram, sizeof palram);
    memcpy(snap_buf + PPU_SNAP_REGS + 1024, spram, sizeof spram);
    snap_want = 0;
    __atomic_store_n(&snap_ready, 1, __ATOMIC_RELEASE);
}
EXPORT UNSP_HOT void sm_run(uint64_t target_cycles)
{
    while (LC.cycles < target_cycles) {
#ifdef SM_NOW
        uint32_t p0 = SM_NOW();
#endif
        if (halted) {                                      /* nothing runs until the next half second; the sound chip's time goes by without making samples */
            uint64_t t = half_next < target_cycles ? half_next : target_cycles;
            if (t > LC.cycles) { spu_next_fp += (t - LC.cycles) << 16; LC.cycles = t; }
        }
        cur_instr = LC.cycles;                             /* the touch model and hooks use "cur_instr" as a clock: with ntouches == 1 / window forever it is only a counter */
        if (!halted) { uint64_t lim = LC.cycles + SM_SLICE, ne = next_event_cycles(); if (ne > LC.cycles && ne < lim) lim = ne; unsp_run_lim(&LC, 1u << 20, lim); if (halted) sleeping = 1; else if (sleeping && LC.cycles - halt_end > SLEEPING_CYCLES) sleeping = 0; }          /* a slice ends at the latest when the next hardware event is due: polling loops must not spin past it */
        if (restart_pending) { restart_pending = 0; chip_restart(); return; }
#ifdef SM_PROFPC
        pcb[(unsp_lpc(&LC) >> 7) & 0x7fff]++;
#endif
#ifdef SM_NOW
        { uint32_t p1 = SM_NOW(); prof_run += p1 - p0; p0 = p1; }
#endif
        uint64_t cy = LC.cycles;
        while (cy >= ev_frame) { if (snap_want) snap_take(); io[0x8a0] |= 0x2000; RAM(0x7063) |= 1; ev_frame += cyc_frame; frame_irqs++; }
        while (cy >= ev_t10) { if (io[0xa10] & 0x2000) io[0xa10] |= 0x8000; ev_t10 += cyc_t10; }          /* a timer only fires when enabled: the game turns 0x7a00 off at boot, and its interrupt would tick the sound driver through a stale pointer and overwrite scene memory */
        while (cy >= ev_t00) { if (io[0xa00] & 0x2000) io[0xa00] |= 0x8000; ev_t00 += cyc_t00; }
        while (cy >= ev_t08) { if (io[0xa08] & 0x2000) io[0xa08] |= 0x8000; ev_t08 += cyc_t08; }
        if (irq2_on()) { while (cy >= ev_rtc) { io[0x8a0] |= 0x0001; ev_rtc += cyc_rtc; } } else ev_rtc = cy + cyc_rtc;       /* IRQ2 = the motion sensor's interrupt: only while the device is shaken */
        io[0x8a2] = (uint16_t)(((io[0xa00] & 0x8000) ? 0x100 : 0) | ((io[0xa08] & 0x8000) ? 0x200 : 0) | ((io[0xa10] & 0x8000) ? 0x400 : 0));
        unsp_irq_line(&LC, 5, io[0x8a2] != 0 || spu_beat_irq(&spu));
        unsp_irq_line(&LC, 3, (io[0x8a0] & 0x0001) != 0);
        if (adc_period) { while (cy >= adc_next) { adc_next += adc_period; io[0x9b3] |= 0x8000; } unsp_irq_line(&LC, 2, (io[0x9b3] & 0xc000) == 0xc000); }   /* the microphone's samples (IRQ1) */
        unsp_irq_line(&LC, 6, (io[0x8a0] & 0x2000) != 0);
        if (touch_pending && LC.cycles >= touch_due) { touch_pending = 0; io[0x8a1] |= 0x80; }
        while (cy >= half_next) { half_next += (uint64_t)(cpu_hz / 2.0); half_n++; sbus_reg[0x40] |= 0x01; if (!(half_n & 1)) sbus_reg[0x40] |= 0x02; if (!(half_n % 120)) sbus_reg[0x40] |= 0x04; if (halted && (io[0x88d] & 0x40)) io[0x8a0] |= 0x0001; }   /* its line on, the motion sensor's FIFO reaches its mark every half second (25 samples at 50 Hz), moving or not: the sleeping game's heartbeat */
        if (halted && ((io[0x8ab] & 0x400) || (io[0x8a0] & 0x0001) || (sbus_reg[0x40] & sbus_reg[0x50] & 0x0f))) { halted = 0; halt_end = LC.cycles; }
        unsp_irq_line(&LC, 8, (sbus_reg[0x40] & 0x0f) != 0);
        last_cycles = cy; while (tb_period && cy >= tb_next) { tb_next += tb_period; io[0xb2] |= 0x8000; }                 /* TimeBase C tick (IRQ6) */
        unsp_irq_line(&LC, 7, (io[0x8a1] & 0x80) != 0 || (io[0xb2] & 0x8000) != 0);
#ifdef SM_NOW
        { uint32_t p1 = SM_NOW(); prof_ev += p1 - p0; p0 = p1; }
#endif
        while (((uint64_t)cy << 16) >= spu_next_fp + (spu_step_fp << SM_SPU_BATCH_SHIFT)) {                                                /* one sound step (70312.5 Hz); whole-number maths only: the ESP32 has no double-precision hardware */
            int l, r;
            uint64_t diff = ((uint64_t)cy << 16) - spu_next_fp; uint32_t due = diff < 0xffffffffull ? (uint32_t)diff / (uint32_t)spu_step_fp + 1 : 4096;        /* 32-bit division: a 64-bit one is a slow library call on the ESP32 */
            int kq = !quiet_off ? spu_quiet_run(&spu, due > 4096 ? 4096 : (int)due, &l, &r) : 0;
            if (kq > 0) {                                                                              /* a stretch of identical samples (idle channels): mix them in one go */
                spu_next_fp += (uint64_t)kq * spu_step_fp;
                for (int i = 0; i < kq; i++) {
                    mixl_i += l; mixr_i += r; an_i += 1; aacc_fp += out_step_fp;
                    if (aacc_fp >= spu_rate_fp) { aacc_fp -= spu_rate_fp; int32_t sum = mixl_i + mixr_i; int32_t m = (an_i == 1 ? sum / 2 : (an_i == 2 ? sum / 4 : sum / (2 * an_i))) * 4; if (m > 32767) m = 32767; if (m < -32768) m = -32768;
                        aring[aw++ & (AUDIO_RING - 1)] = (int16_t)m; mixl_i = mixr_i = 0; an_i = 0; }
                }
                continue;
            }
            spu_sample(&spu, &l, &r);
            spu_next_fp += spu_step_fp;
            mixl_i += l; mixr_i += r; an_i += 1; aacc_fp += out_step_fp;
            if (aacc_fp >= spu_rate_fp) { aacc_fp -= spu_rate_fp; int32_t sum = mixl_i + mixr_i; int32_t m = (an_i == 1 ? sum / 2 : (an_i == 2 ? sum / 4 : sum / (2 * an_i))) * 4; if (m > 32767) m = 32767; if (m < -32768) m = -32768;
                aring[aw++ & (AUDIO_RING - 1)] = (int16_t)m; mixl_i = mixr_i = 0; an_i = 0; }
        }
#ifdef SM_NOW
        prof_spu += SM_NOW() - p0;
#endif
    }
}
EXPORT uint64_t sm_cycles(void) { return LC.cycles; }
EXPORT int sm_audio_pop(int16_t *out, int max)
{
    int n = 0; while (ar != aw && n < max) { out[n++] = aring[ar++ & (AUDIO_RING - 1)]; }
    if ((unsigned)(aw - ar) > AUDIO_RING / 2) ar = aw;
    return n;
}
EXPORT void sm_set_audio_rate(double hz) { out_rate = hz; out_step_fp = (uint64_t)(out_rate * 65536.0); }
EXPORT const uint8_t *sm_picture(void)             /* 128x128 RGB (the LCD's window inside the PPU's 320x240 canvas) */
{
    static uint8_t *full, *crop; if (!full) { full = (uint8_t *)SM_ALLOC(320 * 240 * 3); crop = (uint8_t *)SM_ALLOC(128 * 128 * 3); }
    ppu_render(full, 320, 240);
    for (int y = 0; y < 128; y++) memcpy(crop + y * 128 * 3, full + (y * 320 + 96) * 3, 128 * 3);
    return crop;
}
EXPORT int sm_save(const char *path)
{
    FILE *o = fopen(path, "wb"); if (!o) return 1; fwrite(flash, 2, flash_words, o); fclose(o); return 0;
}

EXPORT void sm_shake(int on) { shake_on = on; }
EXPORT int sm_peek(int a) { return a >= 0 && a < 0x9000 ? RAM(a) : -1; }
EXPORT uint16_t sm_mem(uint32_t a) { return mem24(a & 0x3fffff); }   /* a word as the picture chip and DMA see it: RAM, then the flash image from 0x9000 (diagnostics) */
EXPORT uint16_t sm_io(int a) { return io[a & 0xfff]; }   /* a peripheral register as last written (diagnostics) */

EXPORT uint64_t sm_instr(void) { return LC.instr; }
EXPORT void sm_picture565(uint16_t *out)           /* 128x128 RGB565 of the LCD window (rendered directly: no 320x240 buffer) */
{
    if (render_lock) render_lock(1);
    ppu_render_win(out, 96, 0, 128, 128);
    if (render_lock) render_lock(0);
}
EXPORT void sm_set_render_lock(void (*lock)(int take)) { render_lock = lock; }   /* see render_lock */
EXPORT int sm_frame_snap_request(void)              /* asks for a snapshot at the next frame interrupt; 0 if there is no memory for one */
{
    if (!snap_buf) snap_buf = (uint16_t *)SM_ALLOC((PPU_SNAP_REGS + 1024 + 0x800) * sizeof(uint16_t));
    if (!snap_buf) return 0;
    __atomic_store_n(&snap_ready, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&snap_want, 1, __ATOMIC_RELEASE);
    return 1;
}
EXPORT int sm_frame_snap_ready(void) { return __atomic_load_n(&snap_ready, __ATOMIC_ACQUIRE); }
EXPORT void sm_picture565_snap(uint16_t *out)      /* as sm_picture565, from the snapshot: only once sm_frame_snap_ready() says it is there */
{
    if (render_lock) render_lock(1);
    ppu_regs = snap_buf; ppu_pal = snap_buf + PPU_SNAP_REGS; ppu_spr = snap_buf + PPU_SNAP_REGS + 1024;
    ppu_render_win(out, 96, 0, 128, 128);
    ppu_regs = NULL; ppu_pal = palram; ppu_spr = spram;
    if (render_lock) render_lock(0);
}
EXPORT void sm_set_flash_words(uint32_t n) { flash_words = n; }

#ifdef SM_NOW
EXPORT void sm_prof(uint32_t *o) { o[0] = prof_run; o[1] = prof_ev; o[2] = prof_spu; prof_run = prof_ev = prof_spu = 0; }
#endif

EXPORT void sm_idle_stats(uint64_t *o) { o[0] = idle_skips; o[1] = idle_cycles; }
EXPORT void sm_rate_stats(uint64_t *o) { o[0] = frame_irqs; o[1] = frame_waits; o[2] = spu_beats; o[3] = spu.ctrl[SC_BEATBASE]; o[4] = spu.ctrl[SC_BEAT]; o[5] = touch_reads; }

/* ---- micro benchmark helpers (ESP32 speed work): write code into memory and run it ---- */
EXPORT void sm_poke(int a, uint16_t v) { wr(&LC, (uint32_t)a, v); }
EXPORT uint64_t sm_exec(uint32_t pc, uint32_t n)       /* run n instructions from pc (no events, no interrupts); returns the emulated cycles used */
{
    uint64_t c0 = LC.cycles; LC.r[U_PC] = pc & 0xffff; LC.r[U_SR] = (LC.r[U_SR] & ~0x3fu) | ((pc >> 16) & 0x3f); LC.sirq = 0; unsp_run(&LC, n); return LC.cycles - c0;
}
EXPORT uint32_t sm_bench_rd(uint32_t n)             /* time of n calls to the memory read (fast RAM path); returns a checksum so the compiler keeps the loop */
{
    uint32_t s = 0; for (uint32_t i = 0; i < n; i++) s += rd(&LC, 0x1000 + (i & 0x3ff)); return s;
}
EXPORT uint32_t sm_bench_run(uint32_t n)            /* the same through unsp_run with count = n on NOP-filled RAM */
{
    LC.r[U_PC] = 0x1000; LC.r[U_SR] &= ~0x3fu; LC.sirq = 0; unsp_run(&LC, n); return (uint32_t)LC.cycles;
}

/* the chip clock (seconds counter): read / set it so the host can keep it across restarts */
EXPORT double sm_chip_counter(void) { double t = chip_base + SM_NOWSEC(&LC); return t < 0 ? 0 : t; }
EXPORT void sm_chip_set_counter(double v) { chip_base = v - SM_NOWSEC(&LC); }
/* the real-time clock on the I2C bus (its 24-bit seconds counter, regs 0x28..0x2d): the same, so the game's date survives a restart */
EXPORT double sm_rtc_counter(void) { double t = rtc_base + SM_NOWSEC(&LC); return t < 0 ? 0 : t; }
EXPORT void sm_rtc_set_counter(double v) { rtc_base = v - SM_NOWSEC(&LC); }
EXPORT void sm_chip_regs(uint16_t *out) { memcpy(out, sbus_reg, sizeof sbus_reg); }          /* the clock chip's 256 registers (its marker, alarms, ...) */
EXPORT void sm_chip_set_regs(const uint16_t *in) { memcpy(sbus_reg, in, sizeof sbus_reg); sbus_reg[0x40] = 0; }   /* without the tick flags it had raised */
EXPORT int sm_iolog_start(unsigned n)                /* log the next n flash-chip commands and DMA transfers (diagnostics) */
{
    if (!iolog2) { iolog2 = (IoLog *)SM_ALLOC(n * sizeof(IoLog)); if (!iolog2) return 0; io2_n = n; }
    io2_w = io2_r = 0; io2_left = n; return 1;
}
EXPORT int sm_iolog_take(char *kind, unsigned *b, uint32_t *x, uint32_t *y, uint32_t *z, uint32_t *pc)   /* oldest first; 0: none */
{
    if (!iolog2 || io2_r == io2_w) return 0;
    IoLog *e = &iolog2[io2_r++ % io2_n]; *kind = (char)e->kind; *b = e->b; *x = e->x; *y = e->y; *z = e->z; *pc = e->pc; return 1;
}
EXPORT void sm_rtc_regs(uint8_t *out) { memcpy(out, i2c.regs, sizeof i2c.regs); }           /* its other registers, 256 bytes: a real one keeps them on its battery */
EXPORT void sm_rtc_set_regs(const uint8_t *in) { memcpy(i2c.regs, in, sizeof i2c.regs); }

/* The machine as the game left it, so that it can go on after the board restarts (an app switch): RAM, the I/O registers, the
 * picture and sound chips, the CPU and every timer. Not what sm_boot() sets up (callbacks, predecoded code, the hooks), not the
 * frame rate or the audio rate (the host's settings), and not the clock chip (sm_chip_set_counter). Load it right after sm_boot(). */
#include <stddef.h>
#define SM_STATE_MAGIC 0x32545353u   /* "SST2": change it when the list below changes (2: RAM 0x2800..0x6fff added) */
#ifdef SM_RAMSPLIT
#define SM_STATE_RAM(X) X(ram_lo, sizeof ram_lo) X(ram_hi, RAM_HI_WORDS * sizeof(uint16_t)) X(&ram_dummy, sizeof ram_dummy)
#else
#define SM_STATE_RAM(X) X(ram, 0x10000 * sizeof(uint16_t))
#endif
#define SM_STATE_PARTS(X) SM_STATE_RAM(X) \
    X(io, sizeof io) X(palram, sizeof palram) X(spram, sizeof spram) X(&spu, offsetof(Spu, rd)) X(&LC, offsetof(UnspCore, rd)) \
    X(sbus_reg, sizeof sbus_reg) X(&i2c, sizeof i2c) X(&nor_cmd, sizeof nor_cmd) X(&nor_pos, sizeof nor_pos) X(&nor_wel, sizeof nor_wel) \
    X(&nor_prog_on, sizeof nor_prog_on) X(&nor_prog_addr, sizeof nor_prog_addr) X(&nor_rx, sizeof nor_rx) \
    X(&rtc_base, sizeof rtc_base) X(&half_next, sizeof half_next) X(&half_n, sizeof half_n) X(&shake_on, sizeof shake_on) \
    X(&tb_next, sizeof tb_next) X(&tb_period, sizeof tb_period) X(&last_cycles, sizeof last_cycles) \
    X(&ev_frame, sizeof ev_frame) X(&ev_t10, sizeof ev_t10) X(&ev_t00, sizeof ev_t00) X(&ev_t08, sizeof ev_t08) X(&ev_rtc, sizeof ev_rtc) \
    X(&touch_next, sizeof touch_next) X(&live_mask, sizeof live_mask) X(touches, sizeof touches) X(&ntouches, sizeof ntouches) \
    X(&touch_pending, sizeof touch_pending) X(&spu_next_fp, sizeof spu_next_fp) X(&aacc_fp, sizeof aacc_fp) \
    X(&mixl_i, sizeof mixl_i) X(&mixr_i, sizeof mixr_i) X(&an_i, sizeof an_i) \
    X(&sleeping, sizeof sleeping) X(&halt_end, sizeof halt_end) X(&halted, sizeof halted) X(&restart_pending, sizeof restart_pending)
#define SM_STATE_SIZE_OF(p, n) + (n)
#define SM_STATE_SAVE(p, n) memcpy(o, (const void *)(p), (n)); o += (n);
#define SM_STATE_LOAD(p, n) memcpy((void *)(p), i, (n)); i += (n);
EXPORT size_t sm_state_size(void) { return 8 SM_STATE_PARTS(SM_STATE_SIZE_OF); }
EXPORT void sm_state_save(uint8_t *out)
{
    uint8_t *o = out; const uint32_t head[2] = { SM_STATE_MAGIC, (uint32_t)sm_state_size() };
    memcpy(o, head, 8); o += 8;
    SM_STATE_PARTS(SM_STATE_SAVE)
}
EXPORT int sm_state_load(const uint8_t *in, size_t n)       /* 0: loaded; else nothing was changed (not a state of this build) */
{
    uint32_t head[2]; if (n != sm_state_size()) return 1;
    memcpy(head, in, 8); if (head[0] != SM_STATE_MAGIC || head[1] != n) return 2;
    const uint8_t *i = in + 8;
    SM_STATE_PARTS(SM_STATE_LOAD)
    aw = ar = 0;                                          /* the host's sound queue starts empty */
    adc_period = 0; adc_set();                            /* the microphone's timing is not in the state: from the registers */
    return 0;
}

/* the game has gone to sleep: halted now, or awake for just the moment it needs to check on the pet. An alert or the button ends it */
/* The TamaSma Card slot (SmCard in the machine model). sm_card_insert puts a card in: bytes is its size (0x20000 or more, a power of
 * two) and page(n) the host's function for its n-th 4 KB; sm_card_insert(0, 0) takes it out. sm_card_stats: bytes the game has read
 * from the card and writes it has made since the card went in. */
EXPORT void sm_card_insert(uint8_t *(*page)(uint32_t n), uint32_t bytes) { memset(cd, 0, sizeof(SmCard)); if (page && bytes) { cd->bytes = bytes; cd->page = page; } }
EXPORT int sm_card_in(void) { return cd && cd->page != 0; }
EXPORT void sm_card_stats(uint32_t *o) { o[0] = cd->reads; o[1] = cd->writes; }
EXPORT int sm_halted(void) { return halted; }
EXPORT uint32_t sm_chip_restarts(uint32_t *why) { for (int k = 0; k < 6; k++) why[k] = restart_why[k]; return chip_restarts; }   /* see restart_why */
EXPORT uint32_t sm_pc(void) { return unsp_lpc(&LC); }
EXPORT double sm_cpu_hz(void) { return cpu_hz; }
EXPORT uint64_t sm_frame_cycles(void) { return cyc_frame; }
EXPORT void sm_set_frame_hz(double hz) { frame_hz = hz; cyc_frame = (uint64_t)(cpu_hz / hz); }   /* takes effect from the next frame; kept across chip restarts */   /* where the game is (serial 'q' trace) */
EXPORT int sm_sleeping(void) { return sleeping; }
EXPORT uint64_t sm_cycles_to_tick(void) { return half_next > LC.cycles ? half_next - LC.cycles : 0; }

EXPORT void sm_ver_stats(uint64_t *o) { o[0] = ver_ok; o[1] = ver_bad; }

#ifdef UNSP_COV
extern uint32_t unsp_cov[1 << 22];
EXPORT const uint32_t *sm_cov(void) { return unsp_cov; }
#endif

EXPORT int sm_tr_info(uint64_t *o) { o[0] = unsp_tr_calls; o[1] = unsp_tr_verified; o[2] = unsp_tr_bad; o[3] = unsp_tr_skipped; o[4] = unsp_n_interp; return tr_entries; }
EXPORT unsigned sm_spu_status(void) { return spu.ctrl[SC_STATUS]; }
EXPORT void sm_spu_dbg(int ch, unsigned *o) { o[0] = (spu.ctrl[SC_STATUS] >> ch) & 1; o[1] = spu_edd(&spu, ch); o[2] = spu_phase_rate(&spu, ch); o[3] = spu_tone_mode(&spu, ch); o[4] = spu_adpcm(&spu, ch); o[5] = spu_adpcm36(&spu, ch); o[6] = spu_16bit(&spu, ch); o[7] = (spu.ctrl[SC_ENVMODE] >> ch) & 1; o[8] = spu.regs[(ch << 4) | 0xb]; o[9] = spu.regs[(ch << 4) | 9]; o[10] = spu.envclk_frame[ch]; o[11] = spu.rampdown_frame[ch]; o[12] = (spu.ctrl[SC_RAMPDOWN] >> ch) & 1; o[13] = spu.ctrl[SC_BEATBASE]; o[14] = spu.cur_beat_base; o[15] = spu.ctrl[SC_BEAT]; }

#ifdef UNSP_PROF
EXPORT void sm_prof2(uint32_t *o) { o[0] = unsp_prof_tr; o[1] = unsp_prof_int; o[2] = unsp_prof_nint; o[3] = prof_rdf_n; o[4] = prof_rdf_c; o[5] = prof_rdo_n; o[6] = prof_rdo_c; unsp_prof_tr = unsp_prof_int = unsp_prof_nint = prof_rdf_n = prof_rdf_c = prof_rdo_n = prof_rdo_c = 0; }
#endif

#ifdef UNSP_FASTPROF
extern uint32_t fast_hist[]; EXPORT const uint32_t *sm_fasthist(void) { return fast_hist; }
#endif
