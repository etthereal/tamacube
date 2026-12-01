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

/* Four plain loops the toy grinds through an instruction at a time, which the board ran eleven times too slowly (2026-11-23; done natively at
 * the toy's pace by meets_core.c native_loop). Each is in every one of the 12 builds exactly once, and counts only if found once:
 *  - the LCD clear of every cold start (so of every wake-up): command 0x2C, then 0x4000 passes that each call the panel's data-byte write
 *    twice with 0: 557,000 instructions, 25 ms on the toy and 290 here, most of the time before the first picture after a key;
 *  - the halfword fill (cmp r2,#0; bxeq lr; strh r0,[r1],#2; subs r2,#2; bne; bx lr);
 *  - the delay function's two inner loops (nops counted down in a byte): the Bluetooth driver's waits;
 *  - a 65535-pass wait that polls a halfword and goes round whatever it reads (Thumb; the visit's code).
 * And (2026-11-25) the clock change's settling waits: ldr r3,=5000; subs r3,r3,#1; bne, twice in every change of the CPU clock (two or three
 * copies in each of the 12 builds, nothing else in their code has that loop). The hatching and an evolution change the clock four times;
 * 80,000 instructions of their busiest ticks at the board's 1,200 a tick, some of them with interrupts off. All of them count (up to four). */
static uint32_t gran_w(const uint8_t *m, uint32_t o) { uint32_t w; memcpy(&w, m + o, 4); return w; }
static void find_loops(MeetsCore *c, MeetsFw *f)
{
    static const uint32_t LCD[8] = {0xe1a00006u, 0xe1a0e00fu, 0xe12fff15u, 0xe1a00006u, 0xe1a0e00fu, 0xe12fff15u, 0xe2544001u, 0x1afffff7u};
    static const uint32_t FILL[6] = {0xe3520000u, 0x012fff1eu, 0xe0c100b2u, 0xe2522002u, 0x1afffffcu, 0xe12fff1eu};
    static const uint32_t DELAY[30] = {0xe3a01032u, 0xe3a0c000u, 0xe2402001u, 0xe20220ffu, 0xe3500000u, 0x0a000019u, 0xe1a03001u,
                                       0xe1a00000u, 0xe1a00000u, 0xe1a00000u, 0xe2433001u, 0xe21330ffu, 0x1afffff9u,
                                       0xe3520000u, 0x0a00000eu, 0xe1a0000cu,
                                       0xe1a00000u, 0xe1a00000u, 0xe1a00000u, 0xe1a00000u, 0xe1a00000u, 0xe1a00000u, 0xe1a00000u, 0xe1a00000u, 0xe1a00000u,
                                       0xe2800001u, 0xe20000ffu, 0xe1520000u, 0x1afffff2u, 0xeaffffe3u};
    static const uint8_t WAIT[16] = {0x01, 0x3b, 0x00, 0x2b, 0x04, 0xd0, 0x0a, 0x88, 0x01, 0x2a, 0xf9, 0xd1, 0xc0, 0x46, 0xf7, 0xe7};
    static const uint32_t CMP[6] = {0xe1530000u, 0x0a000008u, 0xe0d3e0d1u, 0xe1f1c0d1u, 0xe15e000cu, 0x0afffff9u};   /* the byte compare's loop: memcmp and its twin */
    static const uint32_t BLANK[5] = {0xe1530000u, 0x0a000004u, 0xe5f32001u, 0xe35200ffu, 0x0afffffau};          /* the flash driver's "is it erased": cmp r3,r0; beq; ldrb r2,[r3,#1]!; cmp r2,#0xff; beq */
    uint32_t cmp_at[2] = {0, 0}, blank_at = 0; int cmp_hits = 0, blank_hits = 0;
    static const uint32_t FN[13] = {0, 0xe5933140u, 0xe3130a02u, 0x120000ffu, 0x01a00800u, 0x01a00820u, 0, 0xe582016cu, 0xe3c330f0u, 0xe38330a1u, 0, 0xe5823140u, 0xe12fff1eu};
    uint32_t at[4] = {0, 0, 0, 0}, fn = 0; int hits[4] = {0, 0, 0, 0};
    uint32_t settle[4] = {0, 0, 0, 0}; int settle_hits = 0;
    for (uint32_t blk = 0; blk < FLASH_SCAN_SIZE; blk += MEETS_GRAN_SIZE) {
        const uint8_t *m = c->rom[blk >> MEETS_GRAN_SHIFT];
        if (!m || m == c->rom_ff) continue;
        for (uint32_t o = 0; o + 16 <= MEETS_GRAN_SIZE; o += 2) {
            if (m[o] == WAIT[0] && !memcmp(m + o, WAIT, sizeof WAIT)) { at[3] = MEETS_ROM_BASE + blk + o; hits[3]++; }
            if (o & 2) continue;
            const uint32_t w = gran_w(m, o), a = MEETS_ROM_BASE + blk + o;
            if (w == CMP[0] && o + sizeof CMP <= MEETS_GRAN_SIZE && !memcmp(m + o, CMP, sizeof CMP)) { if (cmp_hits < 2) cmp_at[cmp_hits] = a; cmp_hits++; }
            else if (w == BLANK[0] && o + sizeof BLANK <= MEETS_GRAN_SIZE && !memcmp(m + o, BLANK, sizeof BLANK)) { blank_at = a; blank_hits++; }
            else if (w == FILL[0] && o + sizeof FILL <= MEETS_GRAN_SIZE && !memcmp(m + o, FILL, sizeof FILL)) { at[1] = a + 8; hits[1]++; }
            else if (w == DELAY[0] && o + sizeof DELAY <= MEETS_GRAN_SIZE && !memcmp(m + o, DELAY, sizeof DELAY)) { at[2] = a; hits[2]++; }
            else if (w == 0xe2533001u && o >= 4 && o + 8 <= MEETS_GRAN_SIZE && gran_w(m, o + 4) == 0x1afffffdu && (gran_w(m, o - 4) & 0xFFFFF000u) == 0xe59f3000u) {
                if (settle_hits < 4) settle[settle_hits] = a;                                   /* ldr r3,=N; subs r3,r3,#1; bne (the subs) */
                settle_hits++;
            }
            else if (w == 0xe3a04901u && o + 44 <= MEETS_GRAN_SIZE && gran_w(m, o + 4) == 0xe3a06000u && (gran_w(m, o + 8) & 0xFFFFF000u) == 0xe59f5000u
                     && !memcmp(m + o + 12, LCD, sizeof LCD)) {
                const uint32_t lit = meets_rd32(c, a + 16 + (gran_w(m, o + 8) & 0xFFFu));         /* the function the loop calls: the panel's data-byte write */
                int ok = (lit >> 24) == 0x20 && !(lit & 3) && (lit & 0xFFFFFFu) < FLASH_SCAN_SIZE;
                for (int i = 0; ok && i < 13; i++) {
                    const uint32_t v = meets_rd32(c, lit + 4u * (uint32_t)i);
                    if (FN[i]) ok = v == FN[i];
                    else ok = (v & 0xFFFFF000u) == (i ? 0xe59f2000u : 0xe59f3000u) && meets_rd32(c, lit + 4u * (uint32_t)i + 8 + (v & 0xFFFu)) == 0xD0500000u;
                }
                if (ok) { at[0] = a + 12; fn = lit; hits[0]++; }
            }
        }
    }
    if (hits[0] == 1) { f->lp_lcd = at[0]; f->lp_lcd_fn = fn; }
    if (hits[1] == 1) f->lp_fill = at[1];
    if (hits[2] == 1) f->lp_delay = at[2];
    if (hits[3] == 1) f->lp_wait = at[3];
    if (cmp_hits == 1 || cmp_hits == 2) { f->lp_cmp[0] = cmp_at[0]; f->lp_cmp[1] = cmp_at[1]; }
    if (blank_hits == 1) f->lp_blank = blank_at;
    if (settle_hits <= 4) memcpy(f->lp_settle, settle, sizeof settle);
}

/* The save code's loops, in the routines the firmware copies to SRAM (2026-11-23; done at the toy's pace by meets_core.c native_loop). A
 * big save (set-up, hatching) stood the game still 2.7 times as long as on the toy: the flash driver's write was native already, the loops
 * round it were not.
 *  - the chunk writer (every build): a buffer filled with 0xFF and then with the data, a byte at a time through a counter kept on the
 *    stack (9 and 11 instructions a byte);
 *  - the halfword loop (the ten builds from v046 on): one call of write_halfword for every two bytes.
 * Each counts only if found once, the halfword loop only with write_halfword where it calls it and that function's four constants as read. */
static uint32_t sram_find(const MeetsCore *c, const void *pat, uint32_t n, uint32_t align)
{
    uint32_t at = 0; int hits = 0; const uint8_t first = *(const uint8_t *)pat;
    for (uint32_t o = 0; o + n <= MEETS_SRAM_SIZE; o += align)
        if (c->sram[o] == first && !memcmp(c->sram + o, pat, n)) { at = MEETS_SRAM_BASE + o; hits++; }
    return hits == 1 ? at : 0;
}
static void find_save_loops(MeetsCore *c, MeetsFw *f)
{
    static const uint32_t FF[9] = {0xe59d3014u, 0xe7c41003u, 0xe59d3014u, 0xe2833001u, 0xe58d3014u, 0xe59d2014u, 0xe59d3004u, 0xe1520003u, 0x3afffff6u};
    static const uint32_t COPY[11] = {0xe59d3010u, 0xe59d2010u, 0xe7d12002u, 0xe7c42003u, 0xe59d3010u, 0xe2833001u, 0xe58d3010u, 0xe59d2010u, 0xe59d3004u,
                                      0xe1520003u, 0x3afffff4u};
    static const uint8_t HW[24] = {0x39, 0x5b, 0x80, 0x22, 0x92, 0x05, 0x20, 0x00, 0xff, 0xf7, 0xa7, 0xff, 0x06, 0x1e, 0x0f, 0xd1, 0x02, 0x34, 0x01, 0x35,
                                   0xa9, 0x45, 0xf3, 0xd1};
    static const uint8_t WRAP[46] = {0x00, 0xb5, 0x83, 0xb0, 0x0b, 0x4b, 0x03, 0x40, 0x0b, 0x4a, 0x94, 0x46, 0x63, 0x44, 0x0a, 0x4a, 0x93, 0x42, 0x0b, 0xd8,
                                     0x01, 0xab, 0x19, 0x70, 0x09, 0x0a, 0x59, 0x70, 0x02, 0x22, 0x19, 0x00, 0x07, 0x4b, 0x00, 0xf0, 0x0e, 0xf8, 0x03, 0xb0,
                                     0x02, 0xbc, 0x08, 0x47, 0x01, 0x20};
    f->lp_save_ff = sram_find(c, FF, sizeof FF, 4);
    f->lp_save_copy = sram_find(c, COPY, sizeof COPY, 4);
    const uint32_t hw = sram_find(c, HW, sizeof HW, 2), wrap = hw - 0xA6u;      /* (the bl in the loop goes 0xA6 back) */
    if (hw && wrap - MEETS_SRAM_BASE < MEETS_SRAM_SIZE - 0x48u && !memcmp(c->sram + (wrap - MEETS_SRAM_BASE), WRAP, sizeof WRAP) && f->flash_write
        && meets_rd32(c, wrap + 0x32) == 0xDFFFFFFFu && meets_rd32(c, wrap + 0x36) == 0xFFA90000u && meets_rd32(c, wrap + 0x3A) == 0x0028FFFFu
        && meets_rd32(c, wrap + 0x3E) == f->flash_write) {
        f->lp_save_hw = hw; f->lp_save_hw_ret = (wrap + 0x26u) | 1u;            /* where the flash driver's write returns to in write_halfword */
    }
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
    find_loops(c, f);
    f->flash_scanned = 1;
}

/* The toy's screen timeout (2026-11-28, PC run of the board's core with the owner's save, en v058): the timer interrupt counts the seconds since
 * the last key in a byte and, above 30, sets the sleep state; the main loop then puts the backlight out and cuts the power, about 31 s after the
 * key. The interrupt code is copied to SRAM at start-up:
 *   ldr r2,=base; ldrb r3,[r2,#k]; adds r3,#1; lsls r3,#24; lsrs r3,#24; strb r3,[r2,#k]; ldrb r3,[r2,#k]; cmp r3,#limit; bhi ...;
 *   b ...; movs r2,#2; ldr r3,=state; strb r2,[r3]
 * The counter is base + k. The menu's "Always on" keeps it low while the toy's backlight is lit (meets.cpp). Counts only if found once. */
static void find_idle_timer(MeetsCore *c, MeetsFw *f)
{
    uint32_t at = 0; int hits = 0;
    for (uint32_t a = MEETS_SRAM_BASE; a + 32 <= MEETS_SRAM_BASE + MEETS_SRAM_SIZE; a += 2) {
        const uint8_t *m = c->sram + (a - MEETS_SRAM_BASE);
        uint16_t h[13];
        for (int i = 0; i < 13; i++) h[i] = (uint16_t)(m[2 * i] | m[2 * i + 1] << 8);
        if ((h[0] & 0xFF00u) != 0x4A00u) continue;                                    /* ldr r2,[pc,#imm] */
        if ((h[1] & 0xF83Fu) != 0x7813u || h[2] != 0x3301u || h[3] != 0x061Bu || h[4] != 0x0E1Bu) continue;   /* ldrb r3,[r2,#k]; adds; lsls; lsrs */
        const uint32_t k = (h[1] >> 6) & 31u;
        if (h[5] != (0x7013u | k << 6) || h[6] != h[1]) continue;                    /* strb r3,[r2,#k]; ldrb r3,[r2,#k] */
        if ((h[7] & 0xFF00u) != 0x2B00u || (h[8] & 0xFF00u) != 0xD800u) continue;    /* cmp r3,#limit; bhi */
        if (h[10] != 0x2202u || (h[11] & 0xFF00u) != 0x4B00u || h[12] != 0x701Au) continue;   /* movs r2,#2; ldr r3,=state; strb r2,[r3] */
        const uint32_t base = literal(c, a);
        if (!in_sram(base + k)) continue;
        at = base + k; f->idle_limit = (uint8_t)(h[7] & 0xFFu); hits++;
    }
    if (hits == 1 && f->idle_limit >= 10) f->idle_secs = at;
}

void meets_fw_scan_sram(MeetsCore *c)
{
    MeetsFw *f = &c->fw_found; uint32_t r[P_N];
    scan(c, 1, r);
    f->flash_write = r[P_FLASH_WRITE];
    f->sram_scanned = 1;
    find_save_loops(c, f);
    find_idle_timer(c, f);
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
    /* The third caller of the compositor (meets_hle_fill_b) stands 0x200 after fill_pal in all twelve builds, the same code but for the
     * offset it adds to its buffer (0x4c, and 0x48 in the builds whose object records are 4 bytes shorter): 76 halfwords, checked by their
     * hash; its call at +0x4c must go to the compositor fill_pal calls. */
    f->fill_b = 0; f->fill_b_dst = 0;
    if ((h1 >> 11) == 30 && (h2 >> 11) == 31) {
        const uint32_t b = p + 0x200u; uint32_t h = 2166136261u;
        for (uint32_t i = 0; i < 76; i++) { const uint32_t u = (uint32_t)meets_rd8(c, b + 2 * i) | (uint32_t)meets_rd8(c, b + 2 * i + 1) << 8; h = (h ^ (u & mask_t(u))) * 16777619u; }
        const uint32_t add = meets_rd8(c, b + 0x36u), buf = literal(c, b + 0x32u);
        const uint32_t c1 = (uint32_t)meets_rd8(c, b + 0x4Cu) | (uint32_t)meets_rd8(c, b + 0x4Du) << 8, c2 = (uint32_t)meets_rd8(c, b + 0x4Eu) | (uint32_t)meets_rd8(c, b + 0x4Fu) << 8;
        int32_t boff = (int32_t)(((c1 & 0x7FFu) << 12) | ((c2 & 0x7FFu) << 1)), goff = (int32_t)(((h1 & 0x7FFu) << 12) | ((h2 & 0x7FFu) << 1));
        if (boff & 0x400000) boff -= 0x800000;
        if (goff & 0x400000) goff -= 0x800000;
        const int known = (h == 0x844c1f2fu && add == 0x4Cu && !f->layout) || (h == 0xcd5c3133u && add == 0x48u && f->layout);
        if (known && (c1 >> 11) == 30 && (c2 >> 11) == 31 && b + 0x4Cu + 4u + (uint32_t)boff == p + FP_G_CALL + 4u + (uint32_t)goff && in_sram(buf) && in_sram(buf + add + 0xFFFFu)) {
            f->fill_b = b; f->fill_b_dst = buf + add;
        }
    }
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
int meets_time_screen_open(MeetsCore *c) { return c->fw && time_frame(c) != 0; }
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
