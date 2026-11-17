// The picture unit's picture, a port of ppu.py with the same results, a line at a time.
//
// Two ways to a line, both with per-row loops (one per bits-per-pixel and flip, the palette turned into the line's format
// once a picture, sprite rows read through one pointer resolved per row).
// * RGB565 (line565): every line that no blending sprite covers. A colour from RGB555 (the palette) or RGB565 (background,
//   bitmap) comes out exactly as ppu.py's 8-bit value turned into RGB565 would; a fade is applied to each 8-bit channel
//   value before that cut, so with a fade the palette, the background and the bitmap's pixels go through small tables
//   (fade of the widened value, then the cut) and the line is still made in RGB565.
// * 8-bit RGB (line888): the lines a blending sprite covers, and every line of pix_picture888. One 32-bit word a pixel
//   (0x00RRGGBB); the palette widened once a picture (pal888, bit 31 = clear); blending on two channels at once (red and
//   blue in one word, green in another: no sum exceeds 12 bits, so nothing carries between them) as ppu.py's
//   (t * level + o * (16 - level)) // 16 (a shift: the values are never negative); the fade the same way at the end of the
//   line, then the cut to RGB565.
// A blending sprite at level 0 leaves every pixel as it is (it is skipped) and at level 16 is drawn as a plain one.
// Rotated / zoomed sprites and the rare rest (6 bits a pixel, a row across a page boundary) are turned into palette
// indexes a row at a time (row_generic: the matrix stepped across the row, no multiply per pixel), then drawn the same way.
// For the board: ppu_picture (line565, line888, pixel, u16at are inlined into it) is where the time goes; span, row_ptr,
// row_generic, decode and armmem_lookup are called per sprite row or per sprite (README "The C machine", the renderer).
#include <string.h>
#include "pix_internal.h"

#define LINE_ATTR 0x0000        // offsets in the unit's memory (0x40051000 = 0); see ppu.py
#define LINE_LOW 0x0800
#define PALETTE 0x3800
#define SPRITES 0x5800
#define MATRICES 0x6000
#define DISP 0x40050000u

static const int BOX_SHIFT[4] = {0, 1, 3, 2};

// The unit's memory a picture is made from: the picture's copy (ppu_prepare) or the memory itself (ppu_row565).
static const uint8_t *PM;
static int u16at(int off) { return PM[off] | PM[off + 1] << 8; }
static int s16at(int off) { return (int16_t)u16at(off); }

typedef PpuSprite Spr;

// x * 255 / 31 and x * 255 / 63: ppu.py's widening of 5 and 6 bits
static const uint8_t W5[32] = {0, 8, 16, 24, 32, 41, 49, 57, 65, 74, 82, 90, 98, 106, 115, 123, 131, 139, 148, 156, 164,
                               172, 180, 189, 197, 205, 213, 222, 230, 238, 246, 255};
static const uint8_t W6[64] = {0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 44, 48, 52, 56, 60, 64, 68, 72, 76, 80, 85, 89, 93,
                               97, 101, 105, 109, 113, 117, 121, 125, 129, 133, 137, 141, 145, 149, 153, 157, 161, 165, 170,
                               174, 178, 182, 186, 190, 194, 198, 202, 206, 210, 214, 218, 222, 226, 230, 234, 238, 242, 246,
                               250, 255};

// A reader of the program's memory that keeps the page it last used (for what is not read through a row pointer).
typedef struct { uint32_t page; const uint8_t *p; int zero; } Rd;
static int rd_byte(Rd *r, uint32_t a) {
    uint32_t pg = a & ~0xfffu;
    if (pg != r->page) {
        int kind, area;
        r->page = pg;
        pic_note(pg);
        r->p = armmem_lookup(pg, &kind, &area);
        r->zero = !r->p;
    }
    return r->zero ? 0 : r->p[a & 0xfff];
}

static const uint8_t zeros[4096];
// n bytes at a as one pointer, when they lie in one page (a page that does not exist reads as zeros); else 0.
static const uint8_t *span(uint32_t a, uint32_t n) {
    if ((a & 0xfff) + n > 4096) return 0;
    int kind, area;
    pic_note(a & ~0xfffu);
    const uint8_t *p = armmem_lookup(a & ~0xfffu, &kind, &area);
    return p ? p + (a & 0xfff) : kind == ARMMEM_ZERO ? zeros : 0;
}

// decodes the sprite table into M.spr; returns how many entries to look at, and whether any visible sprite blends.
// level: the blend level. At 0 a blending sprite changes nothing and is left out; at 16 it is drawn as a plain sprite.
static int decode(uint32_t seg, int level, int *blend_any) {
    int nspr = 0;
    *blend_any = 0;
    if (!seg) return 0;
    for (int n = 0; n < 256; n++) {
        int o = SPRITES + 8 * n, tile = u16at(o), sx = u16at(o + 2), sy = u16at(o + 4), attr = u16at(o + 6);
        Spr *s = &M.spr[n];
        s->on = 0;
        if (!(attr & 0x8000)) continue;
        if ((attr & 0x4000) && level == 0) continue;
        s->w = 8 << (sy >> 10 & 7); s->h = 8 << (sy >> 13 & 7);
        s->bpp = ((attr & 3) + 1) * 2;
        int x = (sx & 0x3ff) - ((attr & 0x40) ? 0x400 : 0);
        int y = sy & 0x3ff; if (y & 0x200) y -= 0x400;
        s->affine = attr & 0x80;
        if (s->affine) {
            int sh = BOX_SHIFT[attr >> 4 & 3], m = MATRICES + 16 * (sx >> 10);
            s->bw = s->w << sh; s->bh = s->h << sh;
            s->pa = s16at(m); s->pb = s16at(m + 2); s->pc = s16at(m + 4); s->pd = s16at(m + 6);
            s->ox = (int32_t)(uint32_t)(u16at(m + 8) | u16at(m + 10) << 16);
            s->oy = (int32_t)(uint32_t)(u16at(m + 12) | u16at(m + 14) << 16);
        } else { s->bw = s->w; s->bh = s->h; }
        s->left = PIX_W / 2 + x - s->bw / 2; s->top = PIX_H / 2 - y - s->bh / 2;
        if (s->left >= PIX_W || s->top >= PIX_H || s->left + s->bw <= 0 || s->top + s->bh <= 0) continue;
        s->size = (uint32_t)(s->w * s->h * s->bpp / 8);
        s->data = seg + (uint32_t)tile * s->size;
        if (!mem_mapped(s->data, s->size)) continue;     // ppu.py: pix.mem() gives nothing
        s->palbase = (attr >> 8 & 15) * (s->bpp == 8 ? 256 : 16);  // 8 bits: 256-colour banks (README "Cooking")
        s->flipx = attr & 4; s->flipy = attr & 8;
        s->half = s->w * s->bpp == 16;      // a row of 16 bits: the unit reads 32-bit words and takes the upper half first
        s->blend = (attr & 0x4000) && level < 16;
        if (s->blend) *blend_any = 1;
        s->on = 1;
        nspr = n + 1;
    }
    return nspr;
}

// The palette index of sprite pixel (tx, ty), as ppu.py reads it. rp: the sprite's row ty' (ty ^ 1 for half rows) and
// the byte after it, or 0 to read through rd.
static inline int pixel(const Spr *s, const uint8_t *rp, uint32_t rowbyte, int tx, Rd *rd) {
    uint32_t bit = (uint32_t)(tx * s->bpp), byte = rowbyte + (bit >> 3);
    int v;
    if (rp) {
        v = rp[bit >> 3];
        if (byte + 1 < s->size) v |= rp[(bit >> 3) + 1] << 8;
    } else {
        v = rd_byte(rd, s->data + byte);
        if (byte + 1 < s->size) v |= rd_byte(rd, s->data + byte + 1) << 8;
    }
    return (v >> (bit & 7)) & ((1 << s->bpp) - 1);
}

// The pointer to a sprite row (and the byte after it when that is still in the sprite), or 0.
static const uint8_t *row_ptr(const Spr *s, int ty, uint32_t *rowbyte) {
    int r = s->half ? ty ^ 1 : ty;
    uint32_t rb = (uint32_t)(r * s->w * s->bpp) >> 3, n = (uint32_t)(s->w * s->bpp) >> 3;
    if (rb + n < s->size) n++;
    *rowbyte = rb;
    return span(s->data + rb, n);
}

// The palette indexes (palbase + pixel) of box pixels bx0..bx1-1 of box row by into ix[0..], -1 where nothing is drawn:
// for rotated / zoomed sprites and for rows without a row loop (6 bits a pixel, a row across a page boundary).
static void row_generic(const Spr *s, int by, int bx0, int bx1, int16_t *ix, Rd *rd) {
    if (!s->affine) {
        uint32_t rb;
        const uint8_t *rp = row_ptr(s, s->flipy ? s->h - 1 - by : by, &rb);
        for (int bx = bx0; bx < bx1; bx++) ix[bx - bx0] = (int16_t)(s->palbase + pixel(s, rp, rb, s->flipx ? s->w - 1 - bx : bx, rd));
        return;
    }
    // the matrix maps a pixel of the box to a pixel of the sprite, in 1/256ths: (fx, fy), stepped by (pa, pc) along the
    // row. The sprite pixel is (floor(fx / 256), floor(fy / 256)) when 0 <= fx < 256 w and 0 <= fy < 256 h, else none.
    const uint8_t *dp = span(s->data, s->size);
    int64_t fx = (int64_t)s->pa * bx0 + (int64_t)s->pb * by + s->ox, fy = (int64_t)s->pc * bx0 + (int64_t)s->pd * by + s->oy;
    int64_t wl = (int64_t)s->w << 8, hl = (int64_t)s->h << 8;
    for (int bx = bx0; bx < bx1; bx++, fx += s->pa, fy += s->pc) {
        if (fx < 0 || fx >= wl || fy < 0 || fy >= hl) { ix[bx - bx0] = -1; continue; }
        int tx = (int)(fx >> 8), ty = (int)(fy >> 8);
        if (s->flipx) tx = s->w - 1 - tx;
        if (s->flipy) ty = s->h - 1 - ty;
        uint32_t rb = (uint32_t)((s->half ? ty ^ 1 : ty) * s->w * s->bpp) >> 3;
        ix[bx - bx0] = (int16_t)(s->palbase + pixel(s, dp ? dp + rb : 0, rb, tx, rd));
    }
}

// What a picture needs, read once.
typedef struct {
    uint32_t bg565, bg888;
    int bitmap, level, lv, to, nspr, any888;
    uint32_t rows[PIX_H / 32];          // the lines a blending sprite shows on (made in 8-bit RGB for RGB565 output too)
    uint16_t first[PIX_H];              // the line starts at sprite first - 1 (0: background, bitmap, every sprite)
    uint8_t r5[32], g5[32], g6[64];     // 5 bits (red, blue), 5 bits of green, 6 bits of green -> widened, faded, cut
    uint32_t banks;                     // the 256-colour stretches of the palette the sprites on can reach (bit n: n * 256..)
} Pic;

// Does every pixel of the sprite (not rotated, not blending) have a colour? (Its palette bank has no clear entry.)
static int solid(const Spr *s) {
    for (int i = 0; i < 1 << s->bpp; i++) if (u16at(PALETTE + 2 * ((s->palbase + i) & 0xfff)) & 0x8000) return 0;
    return 1;
}

// Reads the registers and the sprite table. Returns 0 when the fade is complete (every pixel is the fade colour).
static int setup(Pic *P) {
    uint32_t bg = io_get(DISP + 0x70) & 0xffff;
    uint32_t ctrl = io_get(DISP + 0x10);
    P->bitmap = (ctrl & 8) && (ctrl & 1) && (io_get(DISP + 0x00) & 1);
    int level = (int)(io_get(DISP + 0x6c) & 0x1f);
    P->level = level > 16 ? 16 : level;
    uint32_t fade = io_get(DISP + 0x74);
    P->lv = 0; P->to = 0;
    if (fade & 0x80) { P->lv = (int)(fade & 0x1f); if (P->lv > 16) P->lv = 16; P->to = (fade & 0x20) ? 0 : 255; }
    if (P->lv == 16) return 0;          // (c * 0 + to * 16) // 16 = to
    int blend_any;
    P->nspr = decode(io_get(DISP + 0x4c), P->level, &blend_any);
    P->banks = 0;
    for (int n = 0; n < P->nspr; n++) {
        const Spr *s = &M.spr[n];
        if (s->on) P->banks |= 1u << (s->palbase >> 8) | 1u << ((s->palbase + (1 << s->bpp) - 1) >> 8 & 15);
    }
    // A sprite that is solid over the whole width of a line hides everything drawn on it before (an exact shortcut).
    memset(P->first, 0, sizeof P->first);
    for (int n = 0; n < P->nspr; n++) {
        const Spr *s = &M.spr[n];
        if (!s->on || s->affine || s->blend || s->left > 0 || s->left + s->bw < PIX_W || !solid(s)) continue;
        for (int y = s->top < 0 ? 0 : s->top, y1 = s->top + s->bh < PIX_H ? s->top + s->bh : PIX_H; y < y1; y++)
            P->first[y] = (uint16_t)(n + 1);
    }
    memset(P->rows, 0, sizeof P->rows);
    P->any888 = 0;
    if (blend_any)
        for (int n = 0; n < P->nspr; n++) {
            const Spr *s = &M.spr[n];
            if (!s->on || !s->blend) continue;
            for (int y = s->top < 0 ? 0 : s->top, y1 = s->top + s->bh < PIX_H ? s->top + s->bh : PIX_H; y < y1; y++)
                if (n >= P->first[y]) { P->rows[y >> 5] |= 1u << (y & 31); P->any888 = 1; }
        }
    int lv = P->lv, tl = P->to * lv;
    for (int x = 0; x < 64; x++) {
        if (x < 32) {
            int f = (W5[x] * (16 - lv) + tl) >> 4;      // lv 0: W5[x]
            P->r5[x] = (uint8_t)(f >> 3); P->g5[x] = (uint8_t)(f >> 2);
        }
        P->g6[x] = (uint8_t)(((W6[x] * (16 - lv) + tl) >> 4) >> 2);
    }
    P->bg565 = (uint32_t)(P->r5[bg >> 11] << 11 | P->g6[bg >> 5 & 63] << 5 | P->r5[bg & 31]);
    P->bg888 = (uint32_t)(W5[bg >> 11] << 16 | W6[bg >> 5 & 63] << 8 | W5[bg & 31]);
    return 1;
}
static int in888(const Pic *P, int py) { return P->rows[py >> 5] >> (py & 31) & 1; }

// The palette in the line's format: pal565 in RGB565 with the fade applied, PAL_CLEAR for a clear entry; pal888 widened to 8
// bits a channel (0x00RRGGBB), no fade, CLR888 for a clear one. Made per picture, only the 256-entry stretches a sprite on can
// reach (P->banks: 16-colour banks lie in the first, or the first two for 6 bits; an 8-bit sprite's bank is a stretch of its own).
#define PAL_CLEAR 0x10000u
#define CLR888 0x80000000u
#ifdef PIX_PAL_PTR          // a host that gives the two tables' memory itself: 2 * 4096 words at pix_pal_mem, set before the first
uint32_t *pix_pal_mem;      // picture (the board: PSRAM; 32 KB of internal RAM is more than it has to spare)
#define pal565 pix_pal_mem
#define pal888 (pix_pal_mem + 4096)
#else
static uint32_t pal565[4096];
static uint32_t pal888[4096];
#endif
static void make_pal565(const Pic *P) {
    for (int i = 0; i < 4096; i++) {
        if (!(P->banks >> (i >> 8) & 1)) { i |= 255; continue; }
        int c = u16at(PALETTE + 2 * i);
        pal565[i] = (c & 0x8000) ? PAL_CLEAR : (uint32_t)(P->r5[c >> 10 & 31] << 11 | P->g5[c >> 5 & 31] << 5 | P->r5[c & 31]);
    }
}
static void make_pal888(const Pic *P) {
    for (int i = 0; i < 4096; i++) {
        if (!(P->banks >> (i >> 8) & 1)) { i |= 255; continue; }
        int c = u16at(PALETTE + 2 * i);
        pal888[i] = (c & 0x8000) ? CLR888 : (uint32_t)(W5[c >> 10 & 31] << 16 | W5[c >> 5 & 31] << 8 | W5[c & 31]);
    }
}

// The bitmap layer's line py: its address in RAM, or 0 when ppu.py's pix.mem() gives nothing.
static uint32_t bitmap_line(int py) {
    uint32_t lo = (uint32_t)u16at(LINE_LOW + 2 * py), hi = ((uint32_t)u16at(LINE_ATTR + 2 * (py / 2)) >> (8 * (py & 1))) & 0xff;
    uint32_t a = 0x30000000u + (hi << 16 | lo);
    return mem_mapped(a, 2 * PIX_W) ? a : 0;
}

// (t * level + o * (16 - level)) // 16 on each 8-bit channel of 0x00RRGGBB words
#define MIX(t, o, l, il) (((((t) & 0xff00ffu) * (l) + ((o) & 0xff00ffu) * (il)) >> 4 & 0xff00ffu) | \
                          ((((t) & 0xff00u) * (l) + ((o) & 0xff00u) * (il)) >> 4 & 0xff00u))

// (v * k + t) // 16 on each 8-bit channel, trb = t << 16 | t, tg = t << 8: the fade, k = 16 - level, t = fade colour * level
#define FADE(v, k, trb, tg) (((((v) & 0xff00ffu) * (k) + (trb)) >> 4 & 0xff00ffu) | ((((v) & 0xff00u) * (k) + (tg)) >> 4 & 0xff00u))

// Draws pixels tx..tx1-1 of a sprite row read through one pointer rp, 2, 4 or 8 bits a pixel (a pixel never straddles
// two bytes, the lowest bits first), to d, d + step, ... (step -1 for a row flipped in x). pl: the sprite's palette bank;
// when its colour 0 is clear, a byte of zeros is skipped whole. PUT(p) draws palette entry c (index k) at p.
#define DEF_ROW(NAME, T, CLR, PUT, PARAMS, INIT)                                                                         \
static void NAME(const uint8_t *rp, int bpp, int tx, int tx1, T *d, int step, const uint32_t *pl PARAMS) {               \
    INIT                                                                                                                 \
    int z = (pl[0] & CLR) != 0;                                                                                          \
    uint32_t c, k;                                                                                                       \
    if (bpp == 8) { for (; tx < tx1; tx++, d += step) { c = pl[k = rp[tx]]; PUT(d); } return; }                              \
    if (bpp == 4) {                                                                                                      \
        if ((tx & 1) && tx < tx1) { c = pl[k = rp[tx >> 1] >> 4]; PUT(d); tx++; d += step; }                                 \
        for (; tx + 1 < tx1; tx += 2, d += 2 * step) {                                                                   \
            uint32_t b = rp[tx >> 1];                                                                                    \
            if (!b && z) continue;                                                                                       \
            c = pl[k = b & 15]; PUT(d); c = pl[k = b >> 4]; PUT(d + step);                                                       \
        }                                                                                                                \
        if (tx < tx1) { c = pl[k = rp[tx >> 1] & 15]; PUT(d); }                                                              \
        return;                                                                                                          \
    }                                                                                                                    \
    for (; tx < tx1 && (tx & 3); tx++, d += step) { c = pl[k = rp[tx >> 2] >> (2 * (tx & 3)) & 3]; PUT(d); }               \
    for (; tx + 3 < tx1; tx += 4, d += 4 * step) {                                                                       \
        uint32_t b = rp[tx >> 2];                                                                                        \
        if (!b && z) continue;                                                                                           \
        c = pl[k = b & 3]; PUT(d); c = pl[k = b >> 2 & 3]; PUT(d + step);                                                        \
        c = pl[k = b >> 4 & 3]; PUT(d + 2 * step); c = pl[k = b >> 6]; PUT(d + 3 * step);                                       \
    }                                                                                                                    \
    for (; tx < tx1; tx++, d += step) { c = pl[k = rp[tx >> 2] >> (2 * (tx & 3)) & 3]; PUT(d); }                            \
}
#define COMMA ,
#define PUT565(p)if (!(c & PAL_CLEAR)) *(p) = (uint16_t)c;
#define PUT888(p) if (!(c & CLR888)) *(p) = c;
// A blend. A colour over itself stays; the last blend is kept, as neighbouring pixels are often the same pair.
#define PUTMIX(p) if (!(c & CLR888)) { uint32_t ov = *(p); if (ov != c) { if (c != lt || ov != lo) { lt = c; lo = ov;          \
    lr = MIX(c, ov, l, il); } *(p) = lr; } }
DEF_ROW(row565, uint16_t, PAL_CLEAR, PUT565, , )
DEF_ROW(row888, uint32_t, CLR888, PUT888, , )
DEF_ROW(rowmix, uint32_t, CLR888, PUTMIX, COMMA uint32_t l, uint32_t lt = CLR888 COMMA lo = 0 COMMA lr = 0 COMMA il = 16 - l;)
// A rotated / zoomed sprite's box row the quick way: when the whole sprite lies in one page, 2, 4 or 8 bits a pixel, and
// the matrix's coordinates along the row all fit 32 bits (they change linearly, so the row's ends tell). Gives the sprite
// data and the coordinates (in 1/256ths) of box pixel bx0, or 0 for row_generic.
static const uint8_t *aff_fast(const Spr *s, int by, int bx0, int bx1, int32_t *x, int32_t *y) {
    if (s->bpp == 6) return 0;
    int64_t fx = (int64_t)s->pa * bx0 + (int64_t)s->pb * by + s->ox, fy = (int64_t)s->pc * bx0 + (int64_t)s->pd * by + s->oy;
    int64_t fxe = fx + (int64_t)s->pa * (bx1 - 1 - bx0), fye = fy + (int64_t)s->pc * (bx1 - 1 - bx0);
    if (fx != (int32_t)fx || fy != (int32_t)fy || fxe != (int32_t)fxe || fye != (int32_t)fye) return 0;
    *x = (int32_t)fx; *y = (int32_t)fy;
    return span(s->data, s->size);
}

// Draws n box pixels of a rotated / zoomed sprite from aff_fast's (x, y) on, to d[0..n-1]; as DEF_ROW. The sprite pixel
// is (x >> 8, y >> 8) while 0 <= x < 256 w and 0 <= y < 256 h; (x, y) steps by (pa, pc). With pc 0 (a zoom) the sprite
// row is the same all along.
#define DEF_AFF(NAME, T, CLR, PUT, PARAMS, INIT)                                                                         \
static void NAME(const Spr *s, const uint8_t *dp, int32_t x, int32_t y, int n, T *d, const uint32_t *pl PARAMS) {        \
    INIT                                                                                                                 \
    int32_t pa = s->pa, pc = s->pc;                                                                                      \
    uint32_t uw = (uint32_t)s->w << 8, uh = (uint32_t)s->h << 8, c, k;                                                   \
    int bpp = s->bpp, mask = (1 << bpp) - 1, rowbytes = s->w * bpp >> 3, w1 = s->w - 1, h1 = s->h - 1;                   \
    int fxp = s->flipx, fyp = s->flipy, half = s->half;                                                                  \
    if (!pc) {                                                                                                           \
        if ((uint32_t)y >= uh) return;                                                                                   \
        int ty = y >> 8;                                                                                                 \
        if (fyp) ty = h1 - ty;                                                                                           \
        const uint8_t *rp = dp + (half ? ty ^ 1 : ty) * rowbytes;                                                        \
        for (int i = 0; i < n; i++, x += pa) {                                                                           \
            if ((uint32_t)x >= uw) continue;                                                                             \
            int tx = x >> 8, bit = (fxp ? w1 - tx : tx) * bpp;                                                           \
            c = pl[k = rp[bit >> 3] >> (bit & 7) & mask]; PUT(d + i)                                                     \
        }                                                                                                                \
        return;                                                                                                          \
    }                                                                                                                    \
    for (int i = 0; i < n; i++, x += pa, y += pc) {                                                                      \
        if ((uint32_t)x >= uw || (uint32_t)y >= uh) continue;                                                            \
        int tx = x >> 8, ty = y >> 8;                                                                                    \
        if (fyp) ty = h1 - ty;                                                                                           \
        int bit = (fxp ? w1 - tx : tx) * bpp;                                                                            \
        c = pl[k = dp[(half ? ty ^ 1 : ty) * rowbytes + (bit >> 3)] >> (bit & 7) & mask]; PUT(d + i)                     \
    }                                                                                                                    \
}
DEF_AFF(aff565, uint16_t, PAL_CLEAR, PUT565, , )
DEF_AFF(aff888, uint32_t, CLR888, PUT888, , )
DEF_AFF(affmix, uint32_t, CLR888, PUTMIX, COMMA uint32_t l, uint32_t lt = CLR888 COMMA lo = 0 COMMA lr = 0 COMMA il = 16 - l;)
// a rotated / zoomed sprite's box row bx0..bx1-1 to o + bx the quick way; 0 when it cannot (kept out of the line loops)
__attribute__((noinline)) static int aff_row565(const Spr *s, int by, int bx0, int bx1, uint16_t *o) {
    int32_t x, y;
    const uint8_t *dp = aff_fast(s, by, bx0, bx1, &x, &y);
    if (dp) aff565(s, dp, x, y, bx1 - bx0, o + bx0, pal565 + s->palbase);
    return dp != 0;
}
__attribute__((noinline)) static int aff_row888(const Spr *s, int by, int bx0, int bx1, uint32_t *o, uint32_t l) {
    int32_t x, y;
    const uint8_t *dp = aff_fast(s, by, bx0, bx1, &x, &y);
    if (dp && s->blend) affmix(s, dp, x, y, bx1 - bx0, o + bx0, pal888 + s->palbase, l);
    else if (dp) aff888(s, dp, x, y, bx1 - bx0, o + bx0, pal888 + s->palbase);
    return dp != 0;
}
// a sprite row's pixels bx0..bx1-1 at o + bx: where they come from in the row (tx..tx1-1), where the first goes, the step
#define ROW_ARGS(s, bx0, bx1, o) (s)->flipx ? (s)->w - (bx1) : (bx0), (s)->flipx ? (s)->w - (bx0) : (bx1), \
                                 (s)->flipx ? (o) + (bx1) - 1 : (o) + (bx0), (s)->flipx ? -1 : 1

// A line in RGB565 (no blending sprite on it; the fade is in the palette and the tables).
static void line565(int py, uint16_t *out, const Pic *P, Rd *rd) {
    int n = P->first[py];
    uint32_t a = 0;
    if (!n && !(P->bitmap && (a = bitmap_line(py)))) for (int x = 0; x < PIX_W; x++) out[x] = (uint16_t)P->bg565;
    if (n) n--;
    else if (a) {               // the bitmap line covers the whole line
        const uint8_t *p = span(a, 2 * PIX_W);
        for (int x = 0; x < PIX_W; x++) {
            uint32_t v = p ? (uint32_t)(p[2 * x] | p[2 * x + 1] << 8) : (uint32_t)(rd_byte(rd, a + 2 * x) | rd_byte(rd, a + 2 * x + 1) << 8);
            out[x] = P->lv ? (uint16_t)(P->r5[v >> 11] << 11 | P->g6[v >> 5 & 63] << 5 | P->r5[v & 31]) : (uint16_t)v;
        }
    }
    for (; n < P->nspr; n++) {
        const Spr *s = &M.spr[n];
        if (!s->on) continue;
        int by = py - s->top;
        if (by < 0 || by >= s->bh) continue;
        int bx0 = s->left < 0 ? -s->left : 0, bx1 = PIX_W - s->left < s->bw ? PIX_W - s->left : s->bw;
        uint16_t *o = out + s->left;
        if (!s->affine && s->bpp != 6) {
            uint32_t rb;
            const uint8_t *rp = row_ptr(s, s->flipy ? s->h - 1 - by : by, &rb);
            if (rp) { row565(rp, s->bpp, ROW_ARGS(s, bx0, bx1, o), pal565 + s->palbase); continue; }
        } else if (s->affine && aff_row565(s, by, bx0, bx1, o)) continue;
        int16_t ix[PIX_W];          // the visible part of a box row is at most the picture's width
        row_generic(s, by, bx0, bx1, ix, rd);
        for (int bx = bx0; bx < bx1; bx++) {
            int i = ix[bx - bx0];
            if (i < 0) continue;
            uint32_t c = pal565[i];
            if (!(c & PAL_CLEAR)) o[bx] = (uint16_t)c;
        }
    }
}

// A line in 8-bit RGB, one 0x00RRGGBB word a pixel, as ppu.py (fade included).
static void line888(int py, uint32_t *line, const Pic *P, Rd *rd) {
    int n = P->first[py];
    uint32_t a = 0;
    if (!n && !(P->bitmap && (a = bitmap_line(py)))) for (int x = 0; x < PIX_W; x++) line[x] = P->bg888;
    if (n) n--;
    else if (a) {               // the bitmap line covers the whole line
        const uint8_t *p = span(a, 2 * PIX_W);
        uint32_t lv = 0x10000, lc = 0;          // the last pixel's: neighbours are often the same
        for (int x = 0; x < PIX_W; x++) {
            uint32_t v = p ? (uint32_t)(p[2 * x] | p[2 * x + 1] << 8) : (uint32_t)(rd_byte(rd, a + 2 * x) | rd_byte(rd, a + 2 * x + 1) << 8);
            if (v != lv) { lv = v; lc = (uint32_t)(W5[v >> 11] << 16 | W6[v >> 5 & 63] << 8 | W5[v & 31]); }
            line[x] = lc;
        }
    }
    uint32_t l = (uint32_t)P->level, il = 16 - l;
    for (; n < P->nspr; n++) {
        const Spr *s = &M.spr[n];
        if (!s->on) continue;
        int by = py - s->top;
        if (by < 0 || by >= s->bh) continue;
        int bx0 = s->left < 0 ? -s->left : 0, bx1 = PIX_W - s->left < s->bw ? PIX_W - s->left : s->bw;
        uint32_t *o = line + s->left;
        if (!s->affine && s->bpp != 6) {
            uint32_t rb;
            const uint8_t *rp = row_ptr(s, s->flipy ? s->h - 1 - by : by, &rb);
            if (rp) {
                if (s->blend) rowmix(rp, s->bpp, ROW_ARGS(s, bx0, bx1, o), pal888 + s->palbase, l);
                else row888(rp, s->bpp, ROW_ARGS(s, bx0, bx1, o), pal888 + s->palbase);
                continue;
            }
        } else if (s->affine && aff_row888(s, by, bx0, bx1, o, l)) continue;
        int16_t ix[PIX_W];
        row_generic(s, by, bx0, bx1, ix, rd);
        for (int bx = bx0; bx < bx1; bx++) {
            int i = ix[bx - bx0];
            if (i < 0) continue;
            uint32_t c = pal888[i];
            if (c & CLR888) continue;
            o[bx] = s->blend ? MIX(c, o[bx], l, il) : c;
        }
    }
    if (P->lv) {                // (c * (16 - lv) + to * lv) // 16 on each channel
        uint32_t k = 16 - (uint32_t)P->lv, t = (uint32_t)(P->to * P->lv), trb = t << 16 | t, tg = t << 8;
        for (int x = 0; x < PIX_W; x++) {
            uint32_t v = line[x];
            line[x] = FADE(v, k, trb, tg);
        }
    }
}

static void cut565(const uint32_t *line, uint16_t *out) {
    uint32_t lv = 0, lc = 0;    // the last pixel's: neighbours are often the same
    for (int x = 0; x < PIX_W; x++) {
        uint32_t v = line[x];
        if (v != lv) { lv = v; lc = (v >> 8 & 0xf800) | (v >> 5 & 0x07e0) | (v >> 3 & 0x1f); }
        out[x] = (uint16_t)lc;
    }
}

// One row of the picture in RGB565, as ppu_picture makes it (the panel's memory read back, pixhw.Panel.read: ppu.py's
// picture cut to RGB565). From the unit's memory as it is now, not from a picture's copy of it.
void ppu_row565(int py, uint16_t *out) {
    pic_wait();                 // a picture begun and not drawn yet uses the same scratch (M.spr, the palettes)
    PM = M.ppu;
    Pic P;
    if (!setup(&P)) { for (int x = 0; x < PIX_W; x++) out[x] = P.to ? 0xffff : 0; return; }
    Rd rd = {1, 0, 1};
    if (!in888(&P, py)) { make_pal565(&P); line565(py, out, &P, &rd); return; }
    uint32_t line[PIX_W];
    make_pal888(&P);
    line888(py, line, &P, &rd);
    cut565(line, out);
}

// The picture, in two steps (pix_machine.c "a picture in two steps"). ppu_prepare, on the machine's thread: reads the
// registers and the sprite table (from the picture's copy of the unit's memory, M.pic_ppu) and notes every page of the
// program's memory the drawing can read: the whole data of every sprite that is on, and the bitmap's lines. Looking them
// up here also has the flash's pages loaded. ppu_render, on any thread: draws from that, the copy and those pages, and
// changes nothing of the machine's.
static Pic PP;
static int PP_some;

static void note_range(uint32_t a, uint32_t n) {
    for (uint32_t pg = a & ~0xfffu; pg < a || pg - a < n; pg += 4096) {
        int kind, area;
        pic_note(pg);
        armmem_lookup(pg, &kind, &area);
    }
}

void ppu_prepare(void) {
    PM = M.pic_ppu;
    PP_some = setup(&PP);
    for (uint32_t pg = 0; pg < PPU_BYTES; pg += 4096) pic_note(0x40051000u + pg);
    if (!PP_some) return;
    for (int n = 0; n < PP.nspr; n++)
        if (M.spr[n].on) note_range(M.spr[n].data, M.spr[n].size);
    if (PP.bitmap)
        for (int py = 0; py < PIX_H; py++) {
            uint32_t a = bitmap_line(py);
            if (a) note_range(a, 2 * PIX_W);
        }
}

// In RGB565 (out565) or 8-bit RGB (out888).
void ppu_render(uint16_t *out565, uint8_t *out888) {
    const Pic *P = &PP;
    if (!PP_some) {             // the fade is complete: all the fade colour
        if (out565) for (int i = 0; i < PIX_W * PIX_H; i++) out565[i] = P->to ? 0xffff : 0;
        else memset(out888, P->to, PIX_W * PIX_H * 3);
        return;
    }
    Rd rd = {1, 0, 1};
    uint32_t line[PIX_W];
    if (out565) make_pal565(P);
    if (out888 || P->any888) make_pal888(P);
    for (int py = 0; py < PIX_H; py++) {
        if (out565 && !in888(P, py)) { line565(py, out565 + py * PIX_W, P, &rd); continue; }
        line888(py, line, P, &rd);
        if (out565) cut565(line, out565 + py * PIX_W);
        else for (int x = 0; x < PIX_W; x++) {
            uint8_t *q = out888 + (py * PIX_W + x) * 3;
            q[0] = (uint8_t)(line[x] >> 16); q[1] = (uint8_t)(line[x] >> 8); q[2] = (uint8_t)line[x];
        }
    }
}
