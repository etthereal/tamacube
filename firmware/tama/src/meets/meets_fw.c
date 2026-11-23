#include "../flavor.h"
#if TAMA_HAS_MEETS   /* the whole file: see flavor.h */
/* Where the loaded firmware build keeps what the core hooks into (see MeetsFw in meets_core.h), found by looking for the code itself:
 * no table of builds. Every Meets / On / SOME build is compiled from the same sources, so the code at each hook is the same in all of them,
 * only at another address. Each pattern below is that code in the English v058, masked where builds legitimately differ (the offset of a
 * pc-relative literal load, the target of a BL, the field offset of an ldrb into the object table) and kept as its first four masked units
 * plus a hash of the whole window: a place matches when both agree, and a pattern counts only when it matches exactly once.
 * The flash patterns are searched when the build is loaded (meets_reset), the SRAM ones once its start-up code has copied its routines
 * to SRAM (the CPU's first jump there). A pattern that is not found just leaves that shortcut off: the firmware then runs its own code.
 * gen_patterns.py makes the table from the v058 dump. */
#include "meets_core.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *name;
    uint8_t sram, arm;          /* searched in SRAM (else flash); ARM words (else Thumb halfwords) */
    uint16_t n;                 /* window length in units */
    uint16_t before;            /* bytes from the window start to the hook */
    uint32_t hash;              /* FNV-1a over the masked units */
    uint32_t head[4];           /* the first four masked units */
    uint8_t strict;             /* only pc-relative literal loads masked: the code must be the same instruction for instruction */
} Pattern;

enum { P_GATE_MAIN, P_GATE_WAIT, P_GATE_TICK, P_TIME0, P_TIME1, P_TIME2, P_FILL_G, P_FILL_PAL, P_FLASH_WRITE,
       P_NAT_SCAN, P_NAT_SAME_ID_EN, P_NAT_SAME_ID_JP, P_NAT_BIT_EN, P_NAT_BIT_JP, P_N };
static const Pattern PATTERNS[P_N] = {
    /* name           sram arm  n   before  hash         head */
    {"gate_main",   0, 0,  16, 0x00, 0xa7ae010eu, {0xb570u, 0x4b00u, 0x68dbu, 0x71bu}},          /* the main loop's pass */
    {"gate_wait",   0, 0,  16, 0x10, 0x46e0b37bu, {0x2200u, 0x4b00u, 0x701au, 0x2c04u}},         /* the key-combo wait */
    {"gate_tick",   0, 1,   8, 0x00, 0xaccb00c7u, {0xe92d4010u, 0xeb000000u, 0xe59f3000u, 0xe5934000u}},   /* get_tick */
    {"time_ret0",   0, 0,  12, 0x00, 0x19da6d28u, {0xb570u, 0xb088u, 0x15u, 0x1cu}},             /* the return addresses above the time-setting screen's frame */
    {"time_ret1",   0, 0,  10, 0x00, 0xccb0817fu, {0x4b00u, 0x6818u, 0x4b00u, 0x6058u}},
    {"time_ret2",   0, 0,  16, 0x00, 0x11c2a3fbu, {0xb510u, 0x4b00u, 0x781au, 0x4b00u}},
    {"fill_g",      1, 0,  75, 0x00, 0x48202c84u, {0xb5f0u, 0x465fu, 0x4656u, 0x464du}},        /* the compositor's two entry points */
    {"fill_pal",    1, 0, 243, 0x00, 0x3ae31a44u, {0xb5f0u, 0x465fu, 0x4656u, 0x464du}},
    {"flash_write", 1, 1,   4, 0x00, 0xa9db2f51u, {0xe92d47f0u, 0xe1a07000u, 0xe1a08001u, 0xe20040ffu}},   /* the flash driver's write */
    /* three small functions where busy ticks spend most of their time (found by Mara, done natively in meets_core.c): an image's first pixel
     * of a palette colour, an ID compare and a bit lookup. The last two are compiled two ways (the English builds load the ID table's offset,
     * the Japanese and Korean ones build it with movs / lsls), so each has a pattern from en v058 and one from jp v030. */
    {"nat_scan",       0, 0, 137, 0x00, 0x5ec29783u, {0xb5f0u, 0x465fu, 0x4656u, 0x464du}, 1},
    {"nat_same_id_en", 0, 0,  27, 0x00, 0xd373d8cau, {0xb510u, 0x7802u, 0x4b00u, 0x4900u}, 1},
    {"nat_same_id_jp", 0, 0,  28, 0x00, 0x857e560cu, {0xb510u, 0x7802u, 0x23d9u, 0x9bu}, 1},
    {"nat_bit_en",     0, 0,  23, 0x00, 0x8179a4a0u, {0xb510u, 0x2u, 0x2000u, 0x2a1du}, 1},
    {"nat_bit_jp",     0, 0,  24, 0x00, 0xc89f29a3u, {0xb510u, 0x2u, 0x2000u, 0x2a1du}, 1},
};
/* inside fill_g / fill_pal (offsets from their entry): the literal loads that name the RAM they use, the BL to the per-pixel compositor,
 * and the ldrb that reads the object count (its offset field is 8 in the 2018-early 2019 builds, 4 in the later ones) */
#define FG_FBPTR   0x30u
#define FP_PAL_R   0x46u
#define FP_PAL_G   0x4Au
#define FP_PAL_B   0xCAu
#define FP_PAL_LO  0xD6u
#define FP_PAL_HI  0xE2u
#define FP_G_CALL  0xB0u
#define FP_COUNT   0xBCu
#define FLASH_SCAN_SIZE 0x300000u                    /* the code is in the first 2 MB of every build; pictures and the save follow */

static inline uint32_t mask_t(uint32_t h) { return (h >= 0x4800u && h <= 0x4FFFu) ? 0xFF00u : h >= 0xF000u ? 0xF800u : (h & 0xF800u) == 0x7800u ? 0xF83Fu : 0xFFFFu; }
static inline uint32_t mask_a(uint32_t w) { return (w & 0x0F7F0000u) == 0x051F0000u ? 0xFFFFF000u : ((w >> 24) & 0xFu) >= 0xAu ? 0xFF000000u : 0xFFFFFFFFu; }
static inline uint32_t mask_ts(uint32_t h) { return (h >= 0x4800u && h <= 0x4FFFu) ? 0xFF00u : 0xFFFFu; }   /* strict: literal loads only */
static inline uint32_t mask_p(const Pattern *p, uint32_t h) { return p->strict ? mask_ts(h) : mask_t(h); }

static uint32_t unit(MeetsCore *c, const Pattern *p, uint32_t a)
{
    if (p->arm) { const uint32_t w = meets_rd32(c, a); return w & mask_a(w); }
    const uint32_t h = (uint32_t)meets_rd8(c, a) | (uint32_t)meets_rd8(c, a + 1) << 8;
    return h & mask_p(p, h);
}
static int matches(MeetsCore *c, const Pattern *p, uint32_t a)
{
    const uint32_t step = p->arm ? 4u : 2u;
    for (int i = 1; i < 4; i++) if (unit(c, p, a + step * i) != p->head[i]) return 0;
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < p->n; i++) h = (h ^ unit(c, p, a + step * i)) * 16777619u;
    return h == p->hash;
}

/* One pass over a memory block for every pattern of one kind: res[i] = the hook address, 0 if not found or found more than once. */
static void scan(MeetsCore *c, int sram, uint32_t *res)
{
    uint32_t hits[P_N] = {0};
    for (int i = 0; i < P_N; i++) res[i] = 0;
    const uint32_t base = sram ? MEETS_SRAM_BASE : MEETS_ROM_BASE, size = sram ? MEETS_SRAM_SIZE : FLASH_SCAN_SIZE;
    /* which halfwords can start a pattern (a bit per value): almost every place is passed over after one lookup (the ESP32 took 1.8 s without it) */
    uint8_t *first = (uint8_t *)calloc(1, 0x2000);
    if (first) {
        for (int i = 0; i < P_N; i++) {
            const Pattern *p = &PATTERNS[i];
            if (p->sram != sram) continue;
            if (p->arm && mask_a(p->head[0]) != 0xFFFFFFFFu) { free(first); first = NULL; break; }        /* its low half may vary: no filter */
            if (p->arm) { first[(p->head[0] & 0xFFFFu) >> 3] |= (uint8_t)(1u << (p->head[0] & 7)); continue; }
            for (uint32_t h = 0; h < 0x10000u; h++) if ((h & mask_p(p, h)) == p->head[0]) first[h >> 3] |= (uint8_t)(1u << (h & 7));
        }
    }
    for (uint32_t blk = 0; blk < size; blk += MEETS_GRAN_SIZE) {
        const uint8_t *m = sram ? c->sram + blk : c->rom[blk >> MEETS_GRAN_SHIFT];
        if (!m || (!sram && m == c->rom_ff)) continue;                             /* erased */
        for (uint32_t o = 0; o + 4 <= MEETS_GRAN_SIZE; o += 2) {
            const uint32_t h = (uint32_t)m[o] | (uint32_t)m[o + 1] << 8;
            if (first && !(first[h >> 3] & (1u << (h & 7)))) continue;
            const uint32_t ht = h & mask_t(h), hs = h & mask_ts(h);
            const uint32_t w = (o & 2) ? 0 : (h | (uint32_t)m[o + 2] << 16 | (uint32_t)m[o + 3] << 24), wa = w & mask_a(w);
            for (int i = 0; i < P_N; i++) {
                const Pattern *p = &PATTERNS[i];
                if (p->sram != sram || (p->arm ? ((o & 2) || wa != p->head[0]) : (p->strict ? hs : ht) != p->head[0])) continue;
                const uint32_t a = base + blk + o;
                if (matches(c, p, a) && hits[i]++ == 0) res[i] = a + p->before;
            }
        }
    }
    free(first);
    for (int i = 0; i < P_N; i++) if (hits[i] != 1) res[i] = 0;
}

static uint32_t literal(MeetsCore *c, uint32_t a)        /* the value a Thumb ldr rX,[pc,#imm] at a loads (0: not such a load) */
{
    const uint32_t h = (uint32_t)meets_rd8(c, a) | (uint32_t)meets_rd8(c, a + 1) << 8;
    if (h < 0x4800u || h > 0x4FFFu) return 0;
    return meets_rd32(c, ((a + 4) & ~3u) + (h & 0xFFu) * 4);
}
static int in_sram(uint32_t a) { return a - MEETS_SRAM_BASE < MEETS_SRAM_SIZE; }

/* The long countdown (2026-11-22): ldr rX,=N; mov r8,r8; subs rX,#1; cmp rX,#0; bne back, with N of a million or more. The English Fairy,
 * Magic and Wonder Garden builds have exactly one (N = 0xFFFFFF, run when DOWNLOAD at the top of the connection list is chosen; keys do
 * nothing while it counts); the Japanese builds have none. The short ones (90,000 and 24,000) are left alone. Counts only if found once. */
#define COUNTDOWN_MIN 0x100000u
static void find_countdown(MeetsCore *c, MeetsFw *f)
{
    uint32_t at = 0; int hits = 0; uint8_t reg = 0;
    for (uint32_t blk = 0; blk < FLASH_SCAN_SIZE; blk += MEETS_GRAN_SIZE) {
        const uint8_t *m = c->rom[blk >> MEETS_GRAN_SHIFT];
        if (!m || m == c->rom_ff) continue;
        for (uint32_t o = 2; o + 8 <= MEETS_GRAN_SIZE; o += 2) {
            if (m[o] != 0xC0 || m[o + 1] != 0x46 || m[o + 6] != 0xFB || m[o + 7] != 0xD1) continue;   /* mov r8,r8 ... bne back to it */
            const uint32_t ld = (uint32_t)m[o - 2] | (uint32_t)m[o - 1] << 8, r = (ld >> 8) & 7;
            if ((ld >> 11) != 9u) continue;                                                             /* ldr rX,[pc,#imm] */
            if (((uint32_t)m[o + 2] | (uint32_t)m[o + 3] << 8) != (0x3801u | r << 8)) continue;         /* subs rX,#1 */
            if (((uint32_t)m[o + 4] | (uint32_t)m[o + 5] << 8) != (0x2800u | r << 8)) continue;         /* cmp rX,#0 */
            if (literal(c, MEETS_ROM_BASE + blk + o - 2) < COUNTDOWN_MIN) continue;
            at = MEETS_ROM_BASE + blk + o; reg = (uint8_t)r; hits++;
        }
    }
    if (hits == 1) { f->countdown = at; f->countdown_reg = reg; }
}

void meets_fw_scan_flash(MeetsCore *c)
{
    MeetsFw *f = &c->fw_found; uint32_t r[P_N];
    scan(c, 0, r);
    f->gate_main = r[P_GATE_MAIN]; f->gate_wait = r[P_GATE_WAIT]; f->gate_tick = r[P_GATE_TICK];
    if (r[P_TIME0] && r[P_TIME1] && r[P_TIME2]) for (int i = 0; i < 3; i++) f->time_sig[i] = r[P_TIME0 + i] | 1u;   /* Thumb return addresses */
    /* the hot functions and the ID table the last two read: base + offset as each variant loads them, and both must name the same table */
    const uint32_t se = r[P_NAT_SAME_ID_EN], sj = r[P_NAT_SAME_ID_JP], be = r[P_NAT_BIT_EN], bj = r[P_NAT_BIT_JP];
    const uint32_t s = se ? se : sj, b = be ? be : bj;
    const uint32_t ids = se ? literal(c, se + 6) + literal(c, se + 4) : sj ? literal(c, sj + 8) + 0x364u : 0;
    const uint32_t idb = be ? literal(c, be + 0x14) + literal(c, be + 0x18) : bj ? literal(c, bj + 0x14) + 0x364u : 0;
    f->nat_scan = r[P_NAT_SCAN];
    if (s && b && ids == idb && in_sram(ids)) { f->nat_same_id = s; f->nat_bit = b; f->nat_id = ids; f->nat_jp = sj != 0; }
    find_countdown(c, f);
    f->flash_scanned = 1;
}

void meets_fw_scan_sram(MeetsCore *c)
{
    MeetsFw *f = &c->fw_found; uint32_t r[P_N];
    scan(c, 1, r);
    f->flash_write = r[P_FLASH_WRITE];
    f->sram_scanned = 1;
    const uint32_t g = r[P_FILL_G], p = r[P_FILL_PAL];
    if (!g || !p) return;
    /* the compositor fill_pal calls: the first RAM address it loads is the object table */
    const uint32_t h1 = (uint32_t)meets_rd8(c, p + FP_G_CALL) | (uint32_t)meets_rd8(c, p + FP_G_CALL + 1) << 8;
    const uint32_t h2 = (uint32_t)meets_rd8(c, p + FP_G_CALL + 2) | (uint32_t)meets_rd8(c, p + FP_G_CALL + 3) << 8;
    uint32_t objt = 0;
    if ((h1 >> 11) == 30 && (h2 >> 11) == 31) {
        int32_t off = (int32_t)(((h1 & 0x7FFu) << 12) | ((h2 & 0x7FFu) << 1));
        if (off & 0x400000) off -= 0x800000;
        const uint32_t comp = p + FP_G_CALL + 4 + (uint32_t)off;
        for (uint32_t a = comp; a < comp + 0x30 && !objt; a += 2) { const uint32_t v = literal(c, a); if (in_sram(v)) objt = v; }
    }
    const uint32_t count = (((uint32_t)meets_rd8(c, p + FP_COUNT) | (uint32_t)meets_rd8(c, p + FP_COUNT + 1) << 8) >> 6) & 31;
    const uint32_t fb = literal(c, g + FG_FBPTR), pr = literal(c, p + FP_PAL_R), pg = literal(c, p + FP_PAL_G), pb = literal(c, p + FP_PAL_B);
    const uint32_t lo = literal(c, p + FP_PAL_LO), hi = literal(c, p + FP_PAL_HI);
    if (fb != literal(c, p + 0x6Eu) || !in_sram(fb) || !in_sram(objt) || !in_sram(pr) || !in_sram(pg) || !in_sram(pb) || !in_sram(lo) || hi != lo + 1 || (count != 8 && count != 4))
        return;                                                                     /* not the code the native renderer was written for: leave it off */
    f->fill_g = g; f->fill_pal = p; f->fbptr = fb; f->objt = objt;
    f->pal_r = pr; f->pal_g = pg; f->pal_b = pb; f->pal_lo = lo; f->layout = count == 4;
}

/* The time-setting screen of a fresh save (see meets_time_prefill in meets_core.h). Its month, day, hour and minute are four words in the stack frame of the
 * screen's function, so a frame is only touched when the build's own three return addresses sit in the frames above it and the fields hold the fresh defaults. The screen
 * draws a field when the cursor reaches or leaves it: after the real time is written, three virtual B presses walk the cursor month > day > hour > minute,
 * the player ends on the minute and presses B once to confirm. While the screen stays untouched the hour and minute follow the clock.
 * Where the frame sits is found on the stack the first time the screen is open (the same place every time in a build). */
enum { TP_WATCH = 0, TP_WALK, TP_DONE, TP_PLAYER };
#define TP_B_PIN 0x40u
static int time_frame_ok(MeetsCore *c, uint32_t m)
{
    const MeetsFw *fw = c->fw;
    return in_sram(m) && in_sram(m + 144) && meets_rd32(c, m + 44) == fw->time_sig[0] && meets_rd32(c, m + 52) == fw->time_sig[1] && meets_rd32(c, m + 144) == fw->time_sig[2];
}
static uint32_t time_frame(MeetsCore *c)
{
    MeetsFw *f = &c->fw_found;
    if (!f->time_sig[0]) return 0;
    if (f->time_edit) return time_frame_ok(c, f->time_edit) ? f->time_edit : 0;
    const uint32_t sps[3] = {c->r[13], c->r13b[0], c->r13b[3]};                    /* the stacks the screen can be running on: the live one, user/system, supervisor */
    for (int s = 0; s < 3; s++) {
        const uint32_t sp = sps[s] & ~3u;
        if (!in_sram(sp)) continue;
        for (uint32_t a = sp; a < sp + 0x800 && in_sram(a + 100); a += 4)
            if (meets_rd32(c, a) == f->time_sig[0] && time_frame_ok(c, a - 44)) return f->time_edit = a - 44;
    }
    return 0;
}
void meets_time_prefill(MeetsCore *c, int month, int day, int hour, int minute)
{
    c->time_keys = 0;
    if (!c->fw || month < 1 || month > 12 || day < 1 || day > 31 || hour < 0 || hour > 23 || minute < 0 || minute > 59) { c->time_st = TP_WATCH; return; }
    const uint32_t m = time_frame(c);
    if (!m) { c->time_st = TP_WATCH; return; }
    const uint32_t v[4] = {meets_rd32(c, m), meets_rd32(c, m + 4), meets_rd32(c, m + 8), meets_rd32(c, m + 12)};
    const uint32_t now[4] = {(uint32_t)month, (uint32_t)day, (uint32_t)hour, (uint32_t)minute};
    switch (c->time_st) {
    case TP_WATCH:
        if (v[0] == 1 && v[1] == 1 && v[2] == 0 && v[3] == 0) {
            for (int i = 0; i < 4; i++) { meets_wr32(c, m + 4 * i, now[i]); c->time_w[i] = now[i]; }
            c->time_st = TP_WALK; c->time_step = 0; c->time_next = (uint32_t)c->tick_n + 400;
        }
        break;
    case TP_WALK:                                /* three presses, each held 120 ms and followed by 500 ms */
        if ((uint32_t)c->tick_n >= c->time_next) {
            if (c->time_step & 1) { c->time_step++; c->time_next = (uint32_t)c->tick_n + 500; }          /* release */
            else if (c->time_step >= 6) c->time_st = TP_DONE;
            else { c->time_step++; c->time_next = (uint32_t)c->tick_n + 120; }                           /* press */
        }
        if (c->time_st == TP_WALK && (c->time_step & 1)) c->time_keys = TP_B_PIN;
        break;
    case TP_DONE:
        for (int i = 0; i < 4; i++) if (v[i] != c->time_w[i]) { c->time_st = TP_PLAYER; return; }       /* the player changed a field: leave it alone */
        if (now[2] != c->time_w[2] || now[3] != c->time_w[3]) {
            for (int i = 2; i < 4; i++) { meets_wr32(c, m + 4 * i, now[i]); c->time_w[i] = now[i]; }
        }
        break;
    default:
        break;
    }
}
#endif  /* TAMA_HAS_MEETS */
