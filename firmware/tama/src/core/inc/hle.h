/* High-level emulation of the iD L firmware's software renderer.
 *
 * The game composes every frame pixel by pixel in code that is copied to A0RAM at
 * boot, and that code accounts for ~95% of all instructions the CPU executes. The
 * ESP32 cannot interpret that fast enough, so these routines are replaced by native
 * code that produces exactly the same results (frame buffer bytes, LCD port writes,
 * registers the callers rely on) and charges the same number of cycles (the core
 * counts one cycle per halfword executed; costs below are the halfword counts of
 * each path, taken from the disassembly).
 *
 *   0x392  PIX(obj, dx, dy)      one sprite pixel
 *   0x438  H(x, y)               topmost covering object flagged 0x4000
 *   0x4f4  G(x, y)               topmost covering object not flagged 0x4000
 *   0x5c8  F2  fill frame buffer rect using H
 *   0x6b2  F3  fill frame buffer rect using G
 *   0x624  F1  F2 + stream the rect to the LCD through the palettes
 *   0x72a  F4  F3 + stream the rect to the LCD with a vertical colour blend
 *
 * The P's firmware has the very same renderer (verified instruction for instruction), only its
 * code sits 0x19A bytes further on and its RAM variables 0x494 bytes further on (hle_ds / hle_cs below).
 *
 * iD L 15th, Princess Spacey, iD Melody, iD, 4U and 4U+ have variants of it, listed in HLE_LAYOUTS: other addresses; on the iD an LCD window with 16-bit
 * coordinates; on the 4U family 20-byte objects, a second set of colours and an LCD offset. Their costs follow their
 * own listings per pixel and per object, without the iD L's exhaustive check against the real code.
 *
 * Nothing is changed (the real code runs) when the A0RAM contents are not the expected
 * routines.
 * Verified exhaustively against the real code by hosttest/hle_diff.c.
 */

#define HLE_PIX_PC 0x392u
#define HLE_H_PC   0x438u
#define HLE_G_PC   0x4f4u
#define HLE_F2_PC  0x5c8u
#define HLE_F1_PC  0x624u
#define HLE_F3_PC  0x6b2u
#define HLE_F4_PC  0x72au
#define HLE_PC_LO  0x438u
#define HLE_PC_HI  0x72au
#define HLE_PS_CS  0x19Au       /* P's: code addresses are these bytes further on ... */
#define HLE_PS_DS  0x494u       /* ... and A0RAM variables these bytes further on */
static uint32_t hle_cs = 0;   /* the layout of the renderer being replaced right now (0 = iD L) */

/* What differs between the renderers; entries are the routines' addresses before `cs` is added. */
typedef struct {
    const char *device;
    uint32_t hash, hashLength;
    uint16_t cs;
    uint16_t h, g, f2, f1, f3, f4;
    uint32_t cnt, obj, fb, pr, pg, pb;   /* object count, object table, frame buffer (palette indexes), palette tables */
    uint32_t blendA, blendB;             /* F4's two thresholds */
    uint32_t lcdOffset, colourSet;       /* 4U family: non-zero moves the LCD window; not 1 picks the second colours */
    uint8_t objBytes, flagsAt, paletteAt;
    uint8_t objExtra, pixelCost;         /* cycles: more per object than the iD L; per pixel streamed by F1 */
    uint8_t byteCommands;                /* iD: LCD commands are byte writes, coordinates 0 + value */
} HleLayout;

static const HleLayout HLE_LAYOUTS[] = {
    {"id", 0xA2D6403Au, 0x4F2, 0x36, 0x438, 0x4F4, 0x5C8, 0x624, 0x6B6, 0x72E,
     0x1100, 0xF00, 0x110C, 0x350C, 0x360C, 0x370C, 0x84286, 0x84287, 0, 0, 16, 0xC, 0xB, 0, 19, 1},
    {"idl-15", 0x7F472410u, 0x4EC, 0x90, 0x438, 0x4F4, 0x5C8, 0x624, 0x6B2, 0x72A,
     0x12F4, 0x10F4, 0x1300, 0x3700, 0x3800, 0x3900, 0x842EA, 0x842EB, 0, 0, 16, 0xC, 0xB, 0, 19, 0},
    {"idl-spacey", 0x7F472410u, 0x4EC, 0x90, 0x438, 0x4F4, 0x5C8, 0x624, 0x6B2, 0x72A,
     0x12F4, 0x10F4, 0x1300, 0x3700, 0x3800, 0x3900, 0x842EA, 0x842EB, 0, 0, 16, 0xC, 0xB, 0, 19, 0},
    {"id-melody", 0x22EF76AFu, 0x4EC, 0x36, 0x438, 0x4F4, 0x5C8, 0x624, 0x6B2, 0x72A,
     0x13E4, 0x11E4, 0x13F0, 0x37F0, 0x38F0, 0x39F0, 0x84286, 0x84287, 0, 0, 16, 0xC, 0xB, 0, 19, 0},
    {"4u", 0x309C0517u, 0x584, 0x90, 0x438, 0x4F6, 0x5CC, 0x628, 0x712, 0x78A,
     0x1804, 0x1444, 0x1810, 0x3C10, 0x3D50, 0x3E90, 0x8425E, 0x8425F, 0x84265, 0xDF6, 20, 0xE, 0xC, 1, 26, 0},
    {"4u-plain", 0x715F6718u, 0x584, 0x19A, 0x438, 0x4F6, 0x5CC, 0x628, 0x712, 0x78A,
     0x1858, 0x1538, 0x1864, 0x3C64, 0x3DA4, 0x3EE4, 0x84272, 0x84273, 0x84279, 0xF00, 20, 0xE, 0xC, 1, 26, 0},
};
static const HleLayout *hle_layout = NULL;   /* NULL: the iD L and P's, told apart at each routine entry */
static uint32_t hle_pc_hi = HLE_PC_HI + HLE_PS_CS;
static uint8_t hle_layout_state = 0;         /* 0 not checked yet, 1 the code is the expected one; failures counted from 2 */

/* The renderer in use, filled in at each entry so that one set of routines serves all layouts */
static struct { uint32_t cnt, obj, fb, pr, pg, pb; uint8_t objBytes, flagsAt, paletteAt, objExtra; } hle_m;
#define HLE_CNT hle_m.cnt
#define HLE_OBJ hle_m.obj
#define HLE_FB  hle_m.fb
#define HLE_PR  hle_m.pr
#define HLE_PG  hle_m.pg
#define HLE_PB  hle_m.pb

#ifdef HLE_DEBUG
long hle_pathcnt[8];
#define HLE_PATH(i) hle_pathcnt[i]++
#else
#define HLE_PATH(i)
#endif
/* absolute address loaded by an "xld.w %rN, imm" (two ext prefixes + ld.w) at pc in A0RAM */
static uint32_t hle_xldw(const uint8_t *m, uint32_t pc)
{
    uint32_t e0 = m[pc] | (m[pc + 1] << 8), e1 = m[pc + 2] | (m[pc + 3] << 8), ins = m[pc + 4] | (m[pc + 5] << 8);
    return ((e0 & 0x1FFF) << 19) | ((e1 & 0x1FFF) << 6) | ((ins >> 4) & 0x3F);
}

/* The renderer code must be exactly the known one. The only bytes allowed to differ between
 * the JP and EN firmware are the low bits of the two threshold addresses used by F4, which
 * are decoded from the code itself (0x7a2 and 0x7d2 are masked out of the hash). */
static int IRAM_ATTR hle_code_ok(const uint8_t *m, uint32_t cs)
{
    uint32_t h = 2166136261u;
    for (uint32_t i = 0x392 + cs; i < 0x87E + cs; i++) {
        uint8_t b = (i == 0x7A2 + cs || i == 0x7D2 + cs) ? 0 : m[i];
        h = (h ^ b) * 16777619u;
    }
    return h == (cs ? 0xB4947D04u : 0xA9EEB998u);
}

static inline __attribute__((always_inline)) int32_t hle_s16(uint32_t v) { return (int16_t)v; }

/* PIX: returns the pixel; *cyc += cycles of the original path including its ret */
static uint32_t IRAM_ATTR hle_pix(Emu *e, uint32_t obj, uint32_t dx, uint32_t dy, uint32_t *cyc)
{
    dx &= 0xFF; dy &= 0xFF;
    uint32_t ptr = fr32(e, obj);
    uint32_t fl = fr16(e, obj + hle_m.flagsAt);
    uint32_t c = 9;
    if (fl & 0x40) { uint32_t t = dx; dx = dy; dy = t; c += 3; }
    c += 6;
    if (fl & 0x20) { dy = (fr8(e, obj + 9) - dy - 1) & 0xFF; c += 5; }
    c += 5;
    if (fl & 0x10) { dx = (fr8(e, obj + 8) - dx - 1) & 0xFF; c += 5; }
    c += 4;
    uint32_t off = fr16(e, obj + hle_m.flagsAt + 2);
    uint32_t w = fr8(e, ptr);
    uint32_t v;
    if (fl & 0x8000) {                       /* 8 bits per pixel */
        uint32_t prod = dy * w;
        e->alr = prod; e->ahr = 0;
        v = fr8(e, off + (ptr + 2) + dx + prod + 4);
        c += 12 + 1;
    } else {                                 /* 4 bits per pixel */
        uint32_t prod = dy * (w >> 1);
        e->alr = prod; e->ahr = 0;
        v = fr8(e, off + (ptr + 2) + (dx >> 1) + prod + 4);
        c += 4;
        if (dx & 1) { v >>= 4; c += 15 + 1; }
        else        { v &= 0xF; c += 14 + 1; }
    }
    *cyc += c;
    return v & 0xFF;
}

/* ROM helper 0x2402be2 (unsigned modulo by repeated shift/subtract) incl. the xcall into 0x2402b92
 * and its tail; returns r6 % r7 (r6 unchanged when r7 == 0) and adds the exact cycle cost. */
static uint32_t IRAM_ATTR hle_umod(uint32_t r6, uint32_t r7, uint32_t *cyc)
{
    uint32_t r5 = 1, c = 3 + 2;                 /* xcall (3), ld.w r5,1 / ld.w r4,0 */
    for (;;) {                                  /* 0x2402b96 */
        c += 2;                                 /* cmp r7,r6 ; jruge */
        if (r7 >= r6) break;
        c += 2;                                 /* cmp r5,0 ; jreq */
        if (r5 == 0) break;
        c += 2;                                 /* cmp r7,0 ; jrlt */
        if ((int32_t)r7 < 0) break;
        r7 <<= 1; r5 <<= 1; c += 3;             /* sll ; sll ; jp */
    }
    for (;;) {                                  /* 0x2402bb4 */
        c += 2;                                 /* cmp r5,0 ; jrne */
        if (r5 == 0) break;
        c += 2;                                 /* cmp r6,r7 ; jrult */
        if (r6 >= r7) { r6 -= r7; c += 2; }     /* sub ; or */
        r5 >>= 1; r7 >>= 1; c += 2;             /* srl ; srl */
    }
    c += 2;                                     /* ld.w r5,r6 ; ret */
    c += 2;                                     /* 0x2402be8: ld.w r4,r5 ; ret */
    *cyc += c;
    return r6;
}

/* G / H core: topmost covering object at (x, y). Returns 0 (nothing changed) if a case
 * is hit that is not modelled. *cycp += cycles from entry through the final ret. */
static int IRAM_ATTR hle_obj(Emu *e, int isH, int32_t x, int32_t y, uint32_t *cycp, uint32_t *res)
{
    int32_t i = hle_s16(fr8(e, HLE_CNT) - 1);
    uint32_t cyc = isH ? 14 : 10;            /* prologue incl. delay slot */
    uint32_t result = 0;
    int first = 1;
    if (i < 0) { cyc += 3; goto done; }
    for (;;) {
        uint32_t rec = HLE_OBJ + (uint32_t)i * hle_m.objBytes;
        cyc += (first ? 10 : 9) + hle_m.objExtra; /* S1 (entry at 0x454/0x508 first time, +2 after) */
        first = 0;
        if (fr32(e, rec) == 0) goto next;
        uint32_t fl = fr16(e, rec + hle_m.flagsAt);
        cyc += 8;                            /* S2 */
        if (isH ? !(fl & 0x4000) : (fl & 0x4000)) goto next;
        int32_t dy = hle_s16(y - fr16(e, rec + 6));
        cyc += 8;                            /* S3 */
        if (dy < 0) goto next;
        cyc += 5;                            /* S4 */
        if ((int32_t)fr8(e, rec + 9) <= dy) goto next;
        int32_t dx = hle_s16(x - fr16(e, rec + 4));
        cyc += 8;                            /* S5 */
        if (dx < 0) goto next;
        cyc += 5;                            /* S6 */
        if ((int32_t)fr8(e, rec + 8) <= dx) goto next;
        if (!isH) {
            cyc += 6;                        /* S7 */
            if (fl & 0x1000) {
                uint32_t idx = ((uint32_t)x + (((uint32_t)y - 0x1C) << 7)) & 0xFFFF;
                result = fr8(e, HLE_FB + idx);
                cyc += 9 + 2;
                goto done;
            }
            cyc += 5;                        /* 0x57e..0x586 incl. call setup */
        } else {
            cyc += 5;                        /* S7 (0x4ac..0x4b4) */
        }
        uint32_t pix = hle_pix(e, rec, (uint32_t)dx, (uint32_t)dy, &cyc);
        cyc += isH ? 7 : 8;                  /* S8 */
        if (fl & 0x2000) {                   /* pix = (~pix & 0xff) % ub[ptr + 2] via the ROM helper */
            cyc += isH ? 7 : 8;
            HLE_PATH(4);
            pix = hle_umod((~pix) & 0xFF, fr8(e, fr32(e, rec) + 2), &cyc) & 0xFF;
        }
        cyc += 2;                            /* cmp/jreq on the pixel */
        if (pix != 0) {
            result = (pix + fr8(e, rec + hle_m.paletteAt)) & 0xFF;
            cyc += 5 + (isH ? 3 : 2);        /* palette add + jp.d, then popn/ret(/add sp) */
            goto done;
        }
        cyc += 1;                            /* 0x4e0 / 0x5b6 ld.w r4,r1 */
    next:
        cyc += 5;                            /* tail: 0x4e2.. / 0x5b8.. */
        i = hle_s16(i - 1);
        if (i < 0) { cyc += isH ? 4 : 3; goto done; }   /* ld.w r4,0 ; (add sp)/popn/ret */
    }
done:
    *cycp += cyc;
    *res = result;
    return 1;
}

/* ---- a row at a time ------------------------------------------------------------------------------------------------------
 * A fill asks hle_obj for every pixel, and hle_obj reads every object's record again for every pixel: about six reads an object,
 * 9,216 pixels in the play area, up to 32 objects. On the board a full redraw stood the emulator still for 50 to 120 ms, the
 * sound with it (the iD L 15th feeding its pet: a freeze of 54 ms at every frame, 2026-11-19).
 * Nothing a fill writes can change which objects lie on a row (it only writes the frame buffer), so the objects are looked at
 * once per row: the ones on it are kept with what a pixel needs of them, and the cycles of the ones passed over are added up.
 * A pixel then only compares its column with the kept ones. Results and cycle counts are those of hle_obj. */
#define HLE_FB_BYTES 0x2400u            /* 72 rows of 128: the palette tables follow in every layout */
#define HLE_ROW_MAX  48
typedef struct {
    uint32_t rec, ptr, off;             /* the object's record, its picture, the data offset in the picture */
    uint32_t before;                    /* cycles from the object kept above this one down to this one's row tests */
    int32_t  dy;
    uint16_t fl, ox;                    /* flags; left edge as stored */
    uint8_t  w, h, pal;                 /* width, height, palette offset */
    uint8_t  pw, mod, loaded;           /* the picture's width byte and modulus byte, read when a pixel first needs them */
} HleOnRow;
static HleOnRow hle_row[HLE_ROW_MAX];
static int hle_rowN, hle_rowAny;        /* objects kept; whether there are objects at all */
static uint32_t hle_rowTail;            /* cycles from the last kept object to the end of the list, and the return */

/* 0: more objects on the row than are kept, the caller uses hle_obj for this row */
static int IRAM_ATTR hle_row_prepare(Emu *e, int isH, int32_t y)
{
    int32_t i = hle_s16(fr8(e, HLE_CNT) - 1);
    const uint32_t each = 9 + hle_m.objExtra;
    uint32_t skip = 0;
    int n = 0;
    hle_rowAny = i >= 0;
    for (; i >= 0; i--) {
        const uint32_t rec = HLE_OBJ + (uint32_t)i * hle_m.objBytes;
        const uint32_t ptr = fr32(e, rec);
        if (ptr == 0) { skip += each + 5; continue; }
        const uint32_t fl = fr16(e, rec + hle_m.flagsAt);
        if (isH ? !(fl & 0x4000) : (fl & 0x4000)) { skip += each + 13; continue; }
        const int32_t dy = hle_s16(y - fr16(e, rec + 6));
        if (dy < 0) { skip += each + 21; continue; }
        const uint32_t h = fr8(e, rec + 9);
        if ((int32_t)h <= dy) { skip += each + 26; continue; }
        if (n == HLE_ROW_MAX) return 0;
        HleOnRow *o = &hle_row[n++];
        o->rec = rec; o->ptr = ptr; o->off = fr16(e, rec + hle_m.flagsAt + 2);
        o->before = skip + each + 21; skip = 0;
        o->dy = dy; o->fl = (uint16_t)fl; o->ox = fr16(e, rec + 4);
        o->w = fr8(e, rec + 8); o->h = (uint8_t)h; o->pal = fr8(e, rec + hle_m.paletteAt);
        o->loaded = 0;
    }
    hle_rowTail = skip + (isH ? 4 : 3);
    hle_rowN = n;
    return 1;
}

/* hle_pix for an object kept for the row */
static inline __attribute__((always_inline)) uint32_t hle_pix_on_row(Emu *e, HleOnRow *o, uint32_t dx, uint32_t *cyc)
{
    uint32_t dy = (uint32_t)o->dy & 0xFF, c = 9;
    const uint32_t fl = o->fl;
    dx &= 0xFF;
    if (!o->loaded) {                        /* a picture kept in the frame buffer is read again every time, as hle_pix does */
        o->pw = fr8(e, o->ptr);
        if (fl & 0x2000) o->mod = fr8(e, o->ptr + 2);
        o->loaded = (uint8_t)(o->ptr + 2 - HLE_FB >= HLE_FB_BYTES + 2);
    }
    const uint32_t w = o->pw;
    if (fl & 0x40) { uint32_t t = dx; dx = dy; dy = t; c += 3; }
    c += 6;
    if (fl & 0x20) { dy = (o->h - dy - 1) & 0xFF; c += 5; }
    c += 5;
    if (fl & 0x10) { dx = (o->w - dx - 1) & 0xFF; c += 5; }
    c += 4;
    uint32_t v;
    if (fl & 0x8000) {                       /* 8 bits per pixel */
        const uint32_t prod = dy * w;
        e->alr = prod; e->ahr = 0;
        v = fr8(e, o->off + (o->ptr + 2) + dx + prod + 4);
        c += 12 + 1;
    } else {                                 /* 4 bits per pixel */
        const uint32_t prod = dy * (w >> 1);
        e->alr = prod; e->ahr = 0;
        v = fr8(e, o->off + (o->ptr + 2) + (dx >> 1) + prod + 4);
        c += 4;
        if (dx & 1) { v >>= 4; c += 15 + 1; }
        else        { v &= 0xF; c += 14 + 1; }
    }
    *cyc += c;
    return v & 0xFF;
}

/* hle_obj for a pixel of the prepared row */
static inline __attribute__((always_inline)) uint32_t hle_obj_on_row(Emu *e, int isH, int32_t x, int32_t y, uint32_t *cycp)
{
    uint32_t cyc = isH ? 14 : 10, result = 0;
    if (!hle_rowAny) { *cycp += cyc + 3; return 0; }
    cyc += 1;                                /* the first object's entry is one cycle longer than the others' */
    for (int k = 0; k < hle_rowN; k++) {
        HleOnRow *o = &hle_row[k];
        cyc += o->before + 8;
        const int32_t dx = hle_s16((uint32_t)x - o->ox);
        if (dx < 0) { cyc += 5; continue; }
        cyc += 5;
        if ((int32_t)o->w <= dx) { cyc += 5; continue; }
        if (!isH) {
            cyc += 6;
            if (o->fl & 0x1000) {
                result = fr8(e, HLE_FB + (((uint32_t)x + (((uint32_t)y - 0x1C) << 7)) & 0xFFFF));
                *cycp += cyc + 9 + 2;
                return result;
            }
        }
        cyc += 5;
        uint32_t pix = hle_pix_on_row(e, o, (uint32_t)dx, &cyc);
        cyc += isH ? 7 : 8;
        if (o->fl & 0x2000) {
            cyc += isH ? 7 : 8;
            HLE_PATH(4);
            pix = hle_umod((~pix) & 0xFF, o->loaded ? o->mod : fr8(e, o->ptr + 2), &cyc) & 0xFF;
        }
        cyc += 2;
        if (pix != 0) {
            *cycp += cyc + 5 + (isH ? 3 : 2);
            return (pix + o->pal) & 0xFF;
        }
        cyc += 1 + 5;
    }
    *cycp += cyc + hle_rowTail;
    return 0;
}

/* Whether every frame buffer byte the fill writes is inside the frame buffer: then nothing it writes is an object's record, and a row
 * can be prepared. `base` is the first index of an H fill (it writes one byte after the other); a G fill writes at row and column. */
static inline int hle_fill_in_buffer(int isH, uint32_t base, uint32_t y0, uint32_t y1, uint32_t x0, uint32_t x1)
{
    if (y0 > y1 || x0 > x1) return 0;
    if (isH) return base + (y1 - y0 + 1) * (x1 - x0 + 1) <= HLE_FB_BYTES;
    return y0 >= 0x1C && y1 < 0x1C + 72 && x1 < 128;
}

static inline __attribute__((always_inline)) void hle_ret(Emu *e, uint32_t cyc)
{
    e->pc = fr32(e, e->sp);
    e->sp += 4;
    hle_charge(e, cyc);     /* a stall, not one jump: the sound timer must still fire mid-redraw (a key beep hung on ~110 ms, 2026-10-19; same fix as Plus Color) */
}

#define LCDC 0x600000u
#define LCDD 0x600001u

/* One pixel to the LCD: its three colour bytes written to the data port. This is what mem_write8 and lcd_data do with them, done
 * here in one step: three walks through the memory map for every pixel were almost half of a redraw's time once the fill itself
 * was quick. Anything but a pixel write in RGB666 at a pixel's first byte goes the long way. */
static inline __attribute__((always_inline)) void hle_lcd_rgb(Emu *e, uint8_t r, uint8_t g, uint8_t b)
{
    Lcd *l = &e->lcd;
    if (l->cmd == 0x2C && l->pix_n == 0 && (l->colmod & 0x0F) != 0x05 && e->dev.lcd_data_addr == LCDD) {
        e->lcd_writes += 3; l->argc += 3; l->ramwr_bytes += 3;
        l->pix_buf[0] = r; l->pix_buf[1] = g; l->pix_buf[2] = b;
        put_pixel(e, (uint16_t)((((uint32_t)r >> 3) << 11) | (((uint32_t)g >> 2) << 5) | ((uint32_t)b >> 3)));
        return;
    }
    mem_write8(e, LCDD, r); mem_write8(e, LCDD, g); mem_write8(e, LCDD, b);
}

/* ---- a fill in slices -----------------------------------------------------------------------------------------------------
 * The real routines take up to a quarter of a second for the play area, and the handheld's interrupts (its sound) run all through
 * that. Done in one go here, the work held the emulator's clock still for as long as the board needed for it, and whatever note
 * was playing with it. So a fill is left after hle_slice cycles' worth of rows or pixels: those cycles pass (hle_charge) with the
 * CPU still at the routine's entry, and the next step carries on where it stopped. Total cycles and results are those of one go.
 * A call with another stack pointer or other arguments in between (an interrupt that draws) takes the job's place; the first one
 * then starts again from its first row, which gives the same picture. */
uint32_t hle_slice = 20000;             /* 0: every call in one go */
uint32_t hle_jobs_lost;                 /* fills another call took the place of, for the reports */
static struct {
    int active, phase;                  /* phase 0: the frame buffer rows; 1: the pixels going to the LCD */
    uint32_t pc, sp, r6, r7, r8, r9;    /* the call it belongs to */
    uint32_t y, idx, count;
} hle_job;
typedef struct { uint32_t y, idx; int resume, more; } HleRows;   /* where a fill carries on / stopped */

static inline int hle_job_here(const Emu *e)
{
    return hle_job.active && hle_job.pc == e->pc && hle_job.sp == e->sp && hle_job.r6 == e->r[6] && hle_job.r7 == e->r[7] &&
           hle_job.r8 == e->r[8] && hle_job.r9 == e->r[9];
}

static int IRAM_ATTR hle_job_pause(Emu *e, int phase, uint32_t y, uint32_t idx, uint32_t count, uint32_t cyc)
{
    hle_job.active = 1; hle_job.phase = phase; hle_job.pc = e->pc; hle_job.sp = e->sp;
    hle_job.r6 = e->r[6]; hle_job.r7 = e->r[7]; hle_job.r8 = e->r[8]; hle_job.r9 = e->r[9];
    hle_job.y = y; hle_job.idx = idx; hle_job.count = count;
    hle_charge(e, cyc);
    e->hle_stalled = 1;                 /* the CPU stands at the entry because it waits, not because it loops (core/idle.h) */
    return 1;
}

/* F2 (isH=1, 0x5c8) / F3 (isH=0, 0x6b2): fill the frame buffer (byte index = pixel
 * counter, base 0x11e8) for rows y0..y1 and columns x0..x1. Returns the final index.
 * With `part`: carries on from part->y / part->idx when part->resume, and stops after hle_slice cycles with part->more set. */
static uint32_t IRAM_ATTR hle_fill(Emu *e, int isH, uint32_t base, uint32_t y0, uint32_t y1,
                                   uint32_t x0, uint32_t x1, uint32_t *cycp, HleRows *part)
{
    uint32_t cyc = 0, idx = base & 0xFFFF, y = y0, res;
    const int rows = hle_fill_in_buffer(isH, idx, y0, y1, x0, x1);
    const int resume = part && part->resume;
    const uint32_t slice = part ? hle_slice : 0;
    if (isH) {
        if (resume) { y = part->y; idx = part->idx; }
        else {
            cyc += 12;
            if (y > y1) { cyc += 4; goto out; }
        }
        for (;;) {
            cyc += 5;                                    /* row start */
            if (x0 > x1) cyc += 5;                       /* skipped row -> 0x612 block */
            else {
                cyc += 1;
                const int prepared = rows && hle_row_prepare(e, 1, (int32_t)y);
                for (uint32_t x = x0;;) {
                    uint32_t old = idx;
                    idx = (idx + 1) & 0xFFFF;
                    cyc += 18;
                    if (prepared) res = hle_obj_on_row(e, 1, (int32_t)x, (int32_t)y, &cyc);
                    else hle_obj(e, 1, (int32_t)x, (int32_t)y, &cyc, &res);
                    fw8(e, HLE_FB + old, (uint8_t)res);
                    x = (x + 1) & 0xFF;
                    if (!(x <= x1)) break;
                }
                cyc += 1 + 5;                            /* 0x610 + 0x612 block */
            }
            y = (y + 1) & 0xFF;
            if (!(y <= y1)) { cyc += 4; break; }
            if (slice && cyc >= slice) { part->y = y; part->idx = idx; part->more = 1; break; }
        }
    } else {
        const uint32_t stride = (x0 - x1 + 0x7F) & 0xFFFF;
        if (resume) { y = part->y; idx = part->idx; }
        else {
            cyc += 23;
            if (y > y1) { cyc += 3; goto out; }
            idx = ((y0 - 0x1C) * 128 + x0) & 0xFFFF;
        }
        for (;;) {
            cyc += 5;
            if (x0 <= x1) {
                cyc += 1;
                const int prepared = rows && hle_row_prepare(e, 0, (int32_t)y);
                for (uint32_t x = x0;;) {
                    uint32_t old = idx;
                    idx = (idx + 1) & 0xFFFF;
                    cyc += 18;
                    if (prepared) res = hle_obj_on_row(e, 0, (int32_t)x, (int32_t)y, &cyc);
                    else hle_obj(e, 0, (int32_t)x, (int32_t)y, &cyc, &res);
                    fw8(e, HLE_FB + old, (uint8_t)res);
                    x = (x + 1) & 0xFF;
                    if (!(x <= x1)) break;
                }
                cyc += 1;                                /* 0x710 */
            }
            cyc += 9;                                    /* 0x712 block */
            idx = (idx + stride) & 0xFFFF;
            y = (y + 1) & 0xFF;
            if (!(y <= y1)) { cyc += 3; break; }
            if (slice && cyc >= slice) { part->y = y; part->idx = idx; part->more = 1; break; }
        }
    }
out:
    *cycp += cyc;
    return idx;
}

static int IRAM_ATTR hle_g_h(Emu *e, int isH)
{
    uint32_t cyc = 0, res;
    if (!hle_obj(e, isH, hle_s16(e->r[6]), hle_s16(e->r[7]), &cyc, &res)) return 0;
    e->r[4] = res;
    hle_ret(e, cyc);
    return 1;
}

/* The fill this call carries on (part->resume), or none: a new call takes the place of any job there was. */
static inline __attribute__((always_inline)) int hle_job_take(Emu *e, HleRows *part)
{
    const int here = hle_job_here(e);
    if (hle_job.active && !here) hle_jobs_lost++;
    hle_job.active = 0;
    part->more = 0; part->resume = here && hle_job.phase == 0;
    part->y = hle_job.y; part->idx = hle_job.idx;
    return here ? hle_job.phase : -1;
}

static int IRAM_ATTR hle_f2(Emu *e)
{
    uint32_t cyc = 0;
    HleRows part;
    hle_job_take(e, &part);
    uint32_t idx = hle_fill(e, 1, e->r[6] & 0xFFFF, e->r[7] & 0xFF, e->r[8] & 0xFF, e->r[9] & 0xFF,
                            fr8(e, e->sp + 4), &cyc, &part);
    if (part.more) return hle_job_pause(e, 0, part.y, part.idx, 0, cyc);
    e->r[4] = idx;
    hle_ret(e, cyc);
    return 1;
}

static int IRAM_ATTR hle_f3(Emu *e)
{
    uint32_t cyc = 0, y0 = e->r[6] & 0xFF, y1 = e->r[7] & 0xFF, x0 = e->r[8] & 0xFF, x1 = e->r[9] & 0xFF;
    HleRows part;
    hle_job_take(e, &part);
    hle_fill(e, 0, 0, y0, y1, x0, x1, &cyc, &part);
    if (part.more) return hle_job_pause(e, 0, part.y, part.idx, 0, cyc);
    e->r[4] = (y0 > y1) ? ((x0 - x1 + 0x7F) & 0xFFFF) : y1;
    hle_ret(e, cyc);
    return 1;
}

/* Rows y0..y1, columns x0..x1 of the LCD, ready for pixels. */
static void IRAM_ATTR hle_lcd_window(Emu *e, uint32_t y0, uint32_t y1, uint32_t x0, uint32_t x1)
{
    const HleLayout *l = hle_layout;
    if (l && l->byteCommands) {
        mem_write8(e, LCDC, 0x2B);
        mem_write8(e, LCDD, 0); mem_write8(e, LCDD, (uint8_t)y0); mem_write8(e, LCDD, 0); mem_write8(e, LCDD, (uint8_t)y1);
        mem_write8(e, LCDC, 0x2A);
        mem_write8(e, LCDD, 0); mem_write8(e, LCDD, (uint8_t)x0); mem_write8(e, LCDD, 0); mem_write8(e, LCDD, (uint8_t)x1);
    } else {
        const int moved = l && l->lcdOffset && fr8(e, l->lcdOffset);
        const uint32_t dy = moved ? 1 : 0, dx = moved ? 2 : 0;
        mem_write16(e, LCDC, 0x2B);
        mem_write8(e, LCDD, (uint8_t)(y0 + dy)); mem_write8(e, LCDD, 0); mem_write8(e, LCDD, (uint8_t)(y1 + dy));
        mem_write16(e, LCDC, 0x2A);
        mem_write8(e, LCDD, (uint8_t)(x0 + dx)); mem_write8(e, LCDD, 0); mem_write8(e, LCDD, (uint8_t)(x1 + dx));
    }
    mem_write8(e, LCDC, 0x2C);
}

static int IRAM_ATTR hle_f1(Emu *e)
{
    uint32_t a = e->r[6] & 0xFF, b = e->r[7] & 0xFF, c = e->r[8] & 0xFF, d = e->r[9] & 0xFF;
    uint32_t cyc = 0, count, i = 0;
    HleRows part;
    if (hle_job_take(e, &part) == 1) { count = hle_job.count; i = hle_job.idx; }
    else {
        count = hle_fill(e, 1, 0, a, b, c, d, &cyc, &part) & 0xFFFF;
        if (part.more) return hle_job_pause(e, 0, part.y, part.idx, 0, cyc);
        cyc += 12 + 3;                                   /* 0x624..0x63a prologue, 0x63c..0x640 */
        if (count == 0) { cyc += 3; goto out; }
        hle_lcd_window(e, a, b, c, d);
        cyc += 25 + 8 + 1;                               /* +1: 0x684 runs once as a fall-through */
    }
    {
        const uint32_t colours = hle_layout && hle_layout->colourSet && fr8(e, hle_layout->colourSet) != 1 ? 0x100 : 0;
        const uint32_t pixelCost = hle_layout ? hle_layout->pixelCost : 19;
        while (i < count) {
            uint32_t idx = fr8(e, HLE_FB + i) + colours;
            hle_lcd_rgb(e, fr8(e, HLE_PR + idx), fr8(e, HLE_PG + idx), fr8(e, HLE_PB + idx));
            cyc += pixelCost;
            i++;
            if (hle_slice && cyc >= hle_slice && i < count) return hle_job_pause(e, 1, 0, i, count, cyc);
        }
        cyc += 3;
    }
out:
    e->r[4] = 0;
    hle_ret(e, cyc);
    return 1;
}

static int IRAM_ATTR hle_f4(Emu *e)
{
    uint32_t y0 = e->r[6] & 0xFF, y1 = e->r[7] & 0xFF, x0 = e->r[8] & 0xFF, x1 = e->r[9] & 0xFF;
    uint32_t aAddr = hle_layout ? hle_layout->blendA : hle_xldw(e->a0ram, 0x79E + hle_cs);
    uint32_t bAddr = hle_layout ? hle_layout->blendB : hle_xldw(e->a0ram, 0x7CE + hle_cs);
    const uint32_t stride = (x0 - x1 + 0x7F) & 0xFFFF;
    uint32_t cyc = 0, idx, y;
    HleRows part;
    const int phase = hle_job_take(e, &part);
    if (phase == 1) { y = hle_job.y; idx = hle_job.idx; }
    else {
        if (phase < 0) cyc = 11;
        hle_fill(e, 0, 0, y0, y1, x0, x1, &cyc, &part);
        if (part.more) return hle_job_pause(e, 0, part.y, part.idx, 0, cyc);
        hle_lcd_window(e, y0, y1, x0, x1);
        cyc += 24 + 15;
        idx = ((y0 - 0x1C) * 128 + x0) & 0xFFFF;
        if (y0 > y1) { cyc += 3; goto out; }
        cyc += 4;
        y = y0;
    }
    for (;;) {
        cyc += 4;
        if (x0 > x1) { cyc += 9; }
        else {
            cyc += 13;
            uint32_t A = fr8(e, aAddr), B = fr8(e, bAddr), rowv = (y - 0x1C) & 0xFF;
            cyc += 1;                                    /* 0x7b8 on the first pixel */
            for (uint32_t x = x0;;) {
                uint32_t old = idx;
                idx = (idx + 1) & 0xFFFF;
                uint32_t p = fr8(e, HLE_FB + old);
                cyc += 10;
#ifdef HLE_DEBUG
                { static int n; if (n++ < 3) fprintf(stderr, "HLE px: A=%u B=%u p=%u row=%u\n", A, B, p, rowv); }
#endif
                int blend = 1;
                if (A > p) { blend = 0; HLE_PATH(0); }
                else { cyc += 7; if (B <= p) { blend = 0; HLE_PATH(1); }
                       else { cyc += 5; if (rowv > 0x3F) { blend = 0; HLE_PATH(2); } else HLE_PATH(3); } }
                if (blend) {
                    uint32_t r5 = (0x5B - y) & 0xFFFF;
                    int32_t r8 = (int32_t)(0x40 - r5);
                    int32_t pr = fr8(e, HLE_PR + p), pg = fr8(e, HLE_PG + p), pb = fr8(e, HLE_PB + p);
                    int64_t m;
                    uint32_t r7 = r5 * 0x58u;
                    m = (int64_t)pr * r8; r7 += (uint32_t)m; r7 = (uint32_t)((int32_t)r7 >> 6);
                    uint32_t r6 = r5 * 0x51u;
                    m = (int64_t)pg * r8; r6 += (uint32_t)m; r6 = (uint32_t)((int32_t)r6 >> 6);
                    uint32_t rb = r5 * 0xFFu;
                    m = (int64_t)pb * r8; rb += (uint32_t)m; rb = (uint32_t)((int32_t)rb >> 6);
                    hle_lcd_rgb(e, (uint8_t)r7, (uint8_t)r6, (uint8_t)rb);
                    e->alr = (uint32_t)m; e->ahr = (uint32_t)(m >> 32);
                    cyc += 47 + 5;
                } else {
                    hle_lcd_rgb(e, fr8(e, HLE_PR + p), fr8(e, HLE_PG + p), fr8(e, HLE_PB + p));
                    cyc += 11 + 6;
                }
                x = (x + 1) & 0xFF;
                if (!(x <= x1)) break;
            }
            cyc += 9;                                    /* 0x866 block */
        }
        idx = (idx + stride) & 0xFFFF;
        y = (y + 1) & 0xFF;
        if (!(y <= y1)) { cyc += 3; break; }
        if (hle_slice && cyc >= hle_slice) return hle_job_pause(e, 1, y, idx, 0, cyc);
    }
out:
    e->r[4] = 0;
    hle_ret(e, cyc);
    return 1;
}

/* Failing the check a few times means another firmware: it is too slow to repeat, so the real code runs from then on. */
static int IRAM_ATTR hle_try_layout(Emu *e)
{
    const HleLayout *l = hle_layout;
    const uint32_t pc = e->pc - l->cs;
    if (pc != l->h && pc != l->g && pc != l->f2 && pc != l->f1 && pc != l->f3 && pc != l->f4) return 0;
    if (hle_layout_state != 1) {
        uint32_t h = 2166136261u;
        for (uint32_t i = 0; i < l->hashLength; i++)
            h = (h ^ e->a0ram[0x392 + l->cs + i]) * 16777619u;
        if (h != l->hash) {
            hle_layout_state = hle_layout_state ? hle_layout_state + 1 : 2;
            if (hle_layout_state > 8) e->hle = 0;
            return 0;
        }
        hle_layout_state = 1;
    }
    hle_m.cnt = l->cnt; hle_m.obj = l->obj; hle_m.fb = l->fb;
    hle_m.pr = l->pr; hle_m.pg = l->pg; hle_m.pb = l->pb;
    hle_m.objBytes = l->objBytes; hle_m.flagsAt = l->flagsAt; hle_m.paletteAt = l->paletteAt; hle_m.objExtra = l->objExtra;
    hle_cs = l->cs;
    if (pc == l->g)  return hle_g_h(e, 0);
    if (pc == l->h)  return hle_g_h(e, 1);
    if (pc == l->f2) return hle_f2(e);
    if (pc == l->f3) return hle_f3(e);
    if (pc == l->f1) return hle_f1(e);
    return hle_f4(e);
}

/* Which layout this device's firmware has; 0 when it has none, so that the native renderer stays off. */
int hle_select_layout(const char *device)
{
    for (size_t i = 0; i < sizeof HLE_LAYOUTS / sizeof HLE_LAYOUTS[0]; i++) {
        if (!strcmp(HLE_LAYOUTS[i].device, device)) {
            hle_layout = &HLE_LAYOUTS[i];
            hle_layout_state = 0;
            hle_pc_hi = hle_layout->f4 + hle_layout->cs;
            return 1;
        }
    }
    return 0;
}

/* only when A0RAM really holds the expected routines (JP and EN iD L firmware, EN P's firmware) */
static int IRAM_ATTR hle_try_idl(Emu *e)
{
    if (hle_layout) return hle_try_layout(e);
    uint32_t pc = e->pc, cs = 0;
    switch (pc) {
    case HLE_G_PC: case HLE_H_PC: case HLE_F2_PC: case HLE_F3_PC: case HLE_F1_PC: case HLE_F4_PC:
        break;
    case HLE_G_PC + HLE_PS_CS: case HLE_H_PC + HLE_PS_CS: case HLE_F2_PC + HLE_PS_CS: case HLE_F3_PC + HLE_PS_CS: case HLE_F1_PC + HLE_PS_CS: case HLE_F4_PC + HLE_PS_CS:
        cs = HLE_PS_CS; pc -= cs;
        break;
    default:
        return 0;
    }
    if (!hle_code_ok(e->a0ram, cs)) return 0;
    hle_cs = cs;
    const uint32_t ds = cs ? HLE_PS_DS : 0;
    hle_m.cnt = 0x11DCu + ds; hle_m.obj = 0xFDCu + ds; hle_m.fb = 0x11E8u + ds;
    hle_m.pr = 0x35E8u + ds; hle_m.pg = 0x36E8u + ds; hle_m.pb = 0x37E8u + ds;
    hle_m.objBytes = 16; hle_m.flagsAt = 0xC; hle_m.paletteAt = 0xB; hle_m.objExtra = 0;
    switch (pc) {
    case HLE_G_PC:  return hle_g_h(e, 0);
    case HLE_H_PC:  return hle_g_h(e, 1);
    case HLE_F2_PC: return hle_f2(e);
    case HLE_F3_PC: return hle_f3(e);
    case HLE_F1_PC: return hle_f1(e);
    default:        return hle_f4(e);
    }
}

#include "hle_pc.h"

/* e->hle: 1 = iD L renderer, 2 = Plus Color renderer */
static inline int hle_pc_in_range(const Emu *e)
{
    if (e->hle != 2) return e->pc - HLE_PC_LO <= hle_pc_hi - HLE_PC_LO;
    if (e->pc == hlepc_div_pc) return 1;   /* (0 while the divide is not known: never a pc that gets here) */
    if (hlepc_is_hexa(e)) return e->pc == HLEPC_PICK_H || e->pc == HLEPC_FLUSH_H;
    return e->pc == HLEPC_PICK_A || e->pc == HLEPC_FLUSH_A || e->pc == HLEPC_PICK_B || e->pc == HLEPC_FLUSH_B;
}
static int IRAM_ATTR hle_try(Emu *e)
{
    return e->hle == 2 ? hle_try_pc(e) : hle_try_idl(e);
}
