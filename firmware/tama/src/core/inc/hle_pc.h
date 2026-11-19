/* High-level emulation of the Plus Color (v040) firmware's software renderer.
 *
 * Same idea as hle.h (iD L): the game builds every frame pixel by pixel in code that is copied to A0RAM,
 * and that code is almost all of the work the CPU does. Cycle costs are the halfword counts of each path,
 * taken from the disassembly (verified against the real code by hosttest/hle_diff_pc.c).
 *
 *   PICK(x, y)             topmost covering object at (x, y), returns its palette index (0 = none)
 *   FLUSH(y0, y1, x0, x1)  fill the frame buffer via PICK, then stream the rectangle to the LCD through the
 *                          colour tables (with the vertical blend band)
 *
 * Two code layouts are known (the 2008-11-14 build, and the 2008-10-20/22 builds whose code sits 4 bytes lower
 * with every RAM variable 4 bytes lower); the RAM addresses are decoded from the code itself.
 * Nothing is changed if A0RAM does not hold exactly the expected routines.
 *
 * The Hexagontchi has the same routines, instruction for instruction, 0x176 lower in RAM (compared 2026-11-19 on the English
 * build). Three things differ: its object table is at RAM 4, an address its code loads without an ext prefix, so PICK starts
 * two bytes later in the block and every object it looks at costs one halfword less; all its RAM variables are elsewhere;
 * and the two blend limits FLUSH reads are 8 bytes lower.
 */
typedef struct { uint32_t objcnt, objtab, buf, blendA, blendB, hi, lo, limits, perObject; } HlePcCfg;
static HlePcCfg hlepc_cfg;
uint32_t hle_big_cyc = 0; uint16_t hle_big_pct = 0;   /* while hle_big_cyc != 0, calls costing more than it are charged hle_big_pct */
static int hlepc_ready;                       /* code base the config was decoded for (0 = none) */

#define HLEPC_BASE_NEW 0x380Au
#define HLEPC_BASE_OLD 0x3806u
#define HLEPC_PICK_AT(b)  ((b) + 0x94u)
#define HLEPC_FLUSH_AT(b) ((b) + 0x13Cu)
#define HLEPC_PICK_A  HLEPC_PICK_AT(HLEPC_BASE_NEW)
#define HLEPC_FLUSH_A HLEPC_FLUSH_AT(HLEPC_BASE_NEW)
#define HLEPC_PICK_B  HLEPC_PICK_AT(HLEPC_BASE_OLD)
#define HLEPC_FLUSH_B HLEPC_FLUSH_AT(HLEPC_BASE_OLD)
#define HLEPC_PICK    HLEPC_PICK_A
#define HLEPC_FLUSH   HLEPC_FLUSH_A
#define HLEPC_BASE_HEXA 0x3694u
#define HLEPC_PICK_H  (HLEPC_BASE_HEXA + 0x96u)
#define HLEPC_FLUSH_H HLEPC_FLUSH_AT(HLEPC_BASE_HEXA)

/* The Hexagontchi's row of the device table: the two Plus Color rows are this strap apart (device.c). */
static inline int hlepc_is_hexa(const Emu *e) { return !e->dev.debug_strap_high; }

static inline uint32_t hlepc_imm1(const uint8_t *m, uint32_t pc)   /* "xld.w %rN, imm" with a single ext prefix */
{
    uint32_t e0 = m[pc] | (m[pc + 1] << 8), ins = m[pc + 2] | (m[pc + 3] << 8);
    return ((e0 & 0x1FFF) << 6) | ((ins >> 4) & 0x3F);
}

/* code identical apart from the ten RAM-address immediates that move between builds; the Hexagontchi's one build, byte for byte */
static int IRAM_ATTR hlepc_code_ok(const uint8_t *m, uint32_t base)
{
    static const uint16_t mask[10] = {0x9E, 0xB4, 0x112, 0x114, 0x16C, 0x1F2, 0x23A, 0x260, 0x26C, 0x278};
    const int hexa = base == HLEPC_BASE_HEXA;
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < 0x2A6; i++) {
        uint8_t b = m[base + i];
        for (int k = 0; k < 10 && !hexa; k++) if (i == mask[k]) b = 0;
        h = (h ^ b) * 16777619u;
    }
    if (h != (hexa ? 0x9A269E2Fu : 0x9BC6F115u)) return 0;
    if (hlepc_ready != (int)base) {
        hlepc_cfg.objcnt = hlepc_imm1(m, base + (hexa ? 0x9E : 0x9C));
        hlepc_cfg.objtab = hexa ? 0x4u : hlepc_imm1(m, base + 0xB2);
        hlepc_cfg.limits = hexa ? 0x841C9u : 0x841D1u;
        hlepc_cfg.perObject = hexa ? 8 : 9;
        hlepc_cfg.buf    = hlepc_imm1(m, base + 0x16A);
        hlepc_cfg.blendA = hlepc_imm1(m, base + 0x238);
        hlepc_cfg.blendB = hlepc_imm1(m, base + 0x25E);
        hlepc_cfg.hi     = hlepc_imm1(m, base + 0x26A);
        hlepc_cfg.lo     = hlepc_imm1(m, base + 0x276);
        hlepc_ready = (int)base;
    }
    return 1;
}

static void hlepc_find_div(Emu *e, int hexa);
/* hlepc_code_ok, and the first time for a ROM also whether its divide is the known one */
static int IRAM_ATTR hlepc_code_and_div_ok(Emu *e, uint32_t base)
{
    const int was = hlepc_ready;
    if (!hlepc_code_ok(e->a0ram, base)) return 0;
    if (was != (int)base) hlepc_find_div(e, base == HLEPC_BASE_HEXA);
    return 1;
}

/* The firmware's unsigned divide (r6 / r7: quotient in r4, remainder in r5 and r6), shift and subtract, 40 to 400 instructions a
 * call. Some scenes open with a couple of thousand of them (one Plus Color attention call in fifteen: about 1,800 through the
 * signed wrapper while the call's first notes play), more than the interpreter does in real time: on the board the game ran at
 * 0.4 of real time for a quarter of a second and the note that was playing came out 231 ms long instead of 62 (2026-11-19).
 * Done here with the registers, flags and cycles the routine itself leaves (the timing model's costs for code in ROM). */
#define HLEPC_DIV_PC      0x00C41AA8u
#define HLEPC_DIV_PC_HEXA 0x00C55348u
static uint32_t hlepc_div_pc;   /* 0 until a renderer check has found this ROM's divide to be the known one */

static void hlepc_find_div(Emu *e, int hexa)
{
    static const uint8_t code[42] = {0x15, 0x6c, 0x04, 0x6c, 0x67, 0x2a, 0x0e, 0x12, 0x05, 0x68, 0x0c, 0x18, 0x07, 0x68,
                                     0x0a, 0x0c, 0x17, 0x8c, 0x15, 0x8c, 0xf8, 0x1e, 0x76, 0x2a, 0x03, 0x14, 0x76, 0x26,
                                     0x54, 0x36, 0x15, 0x88, 0x17, 0x88, 0x05, 0x68, 0xf9, 0x1a, 0x65, 0x2e, 0x40, 0x06};
    const uint32_t pc = hexa ? HLEPC_DIV_PC_HEXA : HLEPC_DIV_PC;
    hlepc_div_pc = 0;
    for (uint32_t i = 0; i < sizeof code; i++) if (*rom_ptr(e, pc - e->dev.rom_base + i) != code[i]) return;
    hlepc_div_pc = pc;
}

static int IRAM_ATTR hlepc_do_div(Emu *e)
{
    const uint32_t F = 1 + (tm.on ? tm.romf : 0);            /* an instruction halfword fetched from ROM */
    const uint32_t T = tm.on ? 2 : 0, N = tm.on ? 1 : 0;     /* a conditional branch taken / not taken; jp costs T too */
    uint32_t r6 = e->r[6], r7 = e->r[7], r5 = 1, r4 = 0, c = 2 * F;
    for (;;) {                                               /* the divisor up to the dividend */
        c += 2 * F; if (r7 >= r6) { c += T; break; } c += N;
        c += 2 * F; if (r5 == 0) { c += T; break; } c += N;
        c += 2 * F; if ((int32_t)r7 < 0) { c += T; break; } c += N;
        r7 <<= 1; r5 <<= 1; c += 3 * F + T;
    }
    for (;;) {                                               /* and back down, subtracting where it fits */
        c += 2 * F; if (r5 == 0) { c += N; break; } c += T;
        c += 2 * F;
        if (r6 < r7) c += T; else { c += N + 2 * F; r6 -= r7; r4 |= r5; }
        r5 >>= 1; r7 >>= 1; c += 2 * F;
    }
    c += 2 * F + (tm.on ? 3 + tm.ram : 0);                   /* ld.w %r5,%r6 and ret */
    e->r[4] = r4; e->r[5] = r6; e->r[6] = r6; e->r[7] = r7;
    e->f_n = 0; e->f_z = 1; e->f_v = 0; e->f_c = 0;          /* its last compare: r5 with 0, equal */
    e->pc = fr32(e, e->sp);
    e->sp += 4;
#ifdef HLE_DEBUG_HOOK
    HLE_DEBUG_HOOK(e, c, 100);
#endif
    e->cycles += c;
    return 1;
}

/* object pixel routine: *cyc += cycles of the whole call including its ret */
static uint32_t IRAM_ATTR hlepc_pix(Emu *e, uint32_t obj, uint32_t dx, uint32_t dy, uint32_t *cyc)
{
    dx &= 0xFF; dy &= 0xFF;
    uint32_t ptr = fr32(e, obj);
    uint32_t fl = fr8(e, obj + 0xC);
    uint32_t c = 9 + 5 + 4;
    if (fl & 0x20) { dy = (fr8(e, obj + 9) - dy - 1) & 0xFF; c += 5; }
    if (fl & 0x10) { dx = (fr8(e, obj + 8) - dx - 1) & 0xFF; c += 5; }
    uint32_t off = fr16(e, obj + 0xE);
    uint32_t w = fr8(e, ptr);
    uint32_t v;
    if (fl & 0x80) {                              /* 8 bits per pixel */
        uint32_t prod = dy * w;
        e->alr = prod; e->ahr = 0;
        v = fr8(e, off + (ptr + 2) + dx + prod + 4);
        c += 12 + 1;
    } else {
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

/* ROM helper (unsigned modulo by repeated shift/subtract), incl. its xcall; adds the cycle cost */
static uint32_t IRAM_ATTR hlepc_umod(uint32_t r6, uint32_t r7, uint32_t *cyc)
{
    uint32_t r5 = 1, c = 3 + 2;
    for (;;) {
        c += 2; if (r7 >= r6) break;
        c += 2; if (r5 == 0) break;
        c += 2; if ((int32_t)r7 < 0) break;
        r7 <<= 1; r5 <<= 1; c += 3;
    }
    for (;;) {
        c += 2; if (r5 == 0) break;
        c += 2; if (r6 >= r7) { r6 -= r7; c += 2; }
        r5 >>= 1; r7 >>= 1; c += 2;
    }
    c += 2; c += 2;
    *cyc += c;
    return r6;
}

/* PICK core; *cycp += cycles from entry through the final ret */
static void IRAM_ATTR hlepc_pick(Emu *e, int32_t x, int32_t y, uint32_t *cycp, uint32_t *res)
{
    int32_t i = (int16_t)(fr8(e, hlepc_cfg.objcnt) - 1);
    uint32_t cyc = 12, result = 0;
    int first = 1;
    if (i < 0) { cyc += 4; goto done; }
    for (;;) {
        uint32_t rec = hlepc_cfg.objtab + ((uint32_t)i << 4);
        cyc += hlepc_cfg.perObject + first; first = 0;
        if (fr32(e, rec) == 0) goto next;
        int32_t dy = (int16_t)(y - fr16(e, rec + 6));
        cyc += 8; if (dy < 0) goto next;
        cyc += 5; if ((int32_t)fr8(e, rec + 9) <= dy) goto next;
        int32_t dx = (int16_t)(x - fr16(e, rec + 4));
        cyc += 8; if (dx < 0) goto next;
        cyc += 5; if ((int32_t)fr8(e, rec + 8) <= dx) goto next;
        cyc += 4;
        uint32_t p = hlepc_pix(e, rec, (uint32_t)dx, (uint32_t)dy, &cyc);
        cyc += 8;
        if (fr8(e, rec + 0xC) & 0x40) {
            cyc += 7;
            p = hlepc_umod((~p) & 0xFF, fr8(e, fr32(e, rec) + 2), &cyc) & 0xFF;
        }
        cyc += 2;
        if (p != 0) { result = (p + fr8(e, rec + 0xB)) & 0xFF; cyc += 5 + 3; goto done; }
        cyc += 1;
    next:
        cyc += 5;
        i = (int16_t)(i - 1);
        if (i < 0) { cyc += 4; goto done; }
    }
done:
    *cycp += cyc; *res = result;
}

/* FLUSH asks PICK about every pixel, and PICK looks at every object; nearly all of them are not on the pixel's row. For FLUSH the
 * objects are sorted once per row instead: the ones on the row, in the order PICK reaches them, each with the cycles PICK spends
 * on the objects it passes over before it. Results and cycle counts are those of hlepc_pick (a PC build of this core on
 * 2026-11-19 ran both against the game's own code). On the board, a redraw of the pet's 40 x 32 pixels with 22 object slots
 * took 75 ms of the emulator's time before this. */
typedef struct { uint32_t rec, dy, w, skipped; int32_t x; } HlePcOnRow;
static HlePcOnRow hlepc_row[256];
static int hlepc_rowN, hlepc_rowObjects;
static uint32_t hlepc_rowTail;

static void IRAM_ATTR hlepc_row_prepare(Emu *e, int32_t y)
{
    const int32_t n = fr8(e, hlepc_cfg.objcnt);
    const uint32_t passed = hlepc_cfg.perObject + 5;   /* an object passed over: its loop head and the step to the next */
    uint32_t skipped = 0;
    hlepc_rowObjects = n; hlepc_rowN = 0;
    for (int32_t i = n - 1; i >= 0; i--) {
        const uint32_t rec = hlepc_cfg.objtab + ((uint32_t)i << 4);
        if (fr32(e, rec) == 0) { skipped += passed; continue; }
        const int32_t dy = (int16_t)(y - fr16(e, rec + 6));
        if (dy < 0) { skipped += passed + 8; continue; }
        if ((int32_t)fr8(e, rec + 9) <= dy) { skipped += passed + 13; continue; }
        HlePcOnRow *r = &hlepc_row[hlepc_rowN++];
        r->rec = rec; r->dy = (uint32_t)dy; r->x = fr16(e, rec + 4); r->w = fr8(e, rec + 8); r->skipped = skipped;
        skipped = 0;
    }
    hlepc_rowTail = skipped;
}

/* hlepc_pick for a pixel of the row hlepc_row_prepare sorted */
static inline __attribute__((always_inline)) void hlepc_pick_on_row(Emu *e, int32_t x, uint32_t *cycp, uint32_t *res)
{
    uint32_t cyc = 12, result = 0;
    if (hlepc_rowObjects == 0) { cyc += 4; goto done; }
    cyc += 1;                                              /* the first object's loop head is one halfword longer */
    for (int k = 0; k < hlepc_rowN; k++) {
        const HlePcOnRow *r = &hlepc_row[k];
        cyc += r->skipped + hlepc_cfg.perObject + 13;      /* the objects before it, its loop head and the two row tests it passed */
        const int32_t dx = (int16_t)(x - r->x);
        cyc += 8; if (dx < 0) { cyc += 5; continue; }
        cyc += 5; if ((int32_t)r->w <= dx) { cyc += 5; continue; }
        cyc += 4;
        uint32_t p = hlepc_pix(e, r->rec, (uint32_t)dx, r->dy, &cyc);
        cyc += 8;
        if (fr8(e, r->rec + 0xC) & 0x40) {
            cyc += 7;
            p = hlepc_umod((~p) & 0xFF, fr8(e, fr32(e, r->rec) + 2), &cyc) & 0xFF;
        }
        cyc += 2;
        if (p != 0) { result = (p + fr8(e, r->rec + 0xB)) & 0xFF; cyc += 5 + 3; goto done; }
        cyc += 1 + 5;
    }
    cyc += hlepc_rowTail + 4;
done:
    *cycp += cyc; *res = result;
}

/* A FLUSH that is part-way through its rows (see hlepc_do_flush). */
static struct { int active; uint32_t sp, y0, y1, x0, x1, y, counter; } hlepc_job;
#define HLEPC_SLICE 16000u   /* cycles of rows done before the game's time is let pass: under a millisecond of the handheld's time */

static inline void hlepc_ret(Emu *e, uint32_t cyc)
{
    e->pc = fr32(e, e->sp);
    e->sp += 4;
    uint32_t pct = e->hle_pct;
    if (e->hle_quick) { e->hle_quick--; pct = e->hle_quick_pct; }
    else if (hle_big_cyc && cyc > hle_big_cyc) pct = hle_big_pct;   /* e.g. Target Shoot's round reset: not slowed with the sprites */
#ifdef HLE_DEBUG_HOOK
    HLE_DEBUG_HOOK(e, cyc, pct);
#endif
    hle_charge(e, pct ? (uint32_t)((uint64_t)cyc * pct / 100) : cyc);
}

void hlepc_get_cfg(uint32_t *objcnt, uint32_t *objtab) { *objcnt = hlepc_cfg.objcnt; *objtab = hlepc_cfg.objtab; }
void hlepc_get_tabs(uint32_t *hi, uint32_t *lo) { *hi = hlepc_cfg.hi; *lo = hlepc_cfg.lo; }   /* the colour tables: LCD high / low byte per palette index */   /* for the serial 'O' object dump */

static int IRAM_ATTR hlepc_do_pick(Emu *e)
{
    uint32_t cyc = 0, res;
    hlepc_pick(e, (int16_t)e->r[6], (int16_t)e->r[7], &cyc, &res);
    e->r[4] = res;
    hlepc_ret(e, cyc);
    return 1;
}

#define PC_LCDC 0x600000u
#define PC_LCDD 0x600001u

/* True while the FLUSH the CPU stands at is one hlepc_do_flush left part-way. */
static inline int hlepc_job_here(const Emu *e)
{
    return hlepc_job.active && hlepc_job.sp == e->sp && hlepc_job.y0 == (e->r[6] & 0xFF) && hlepc_job.y1 == (e->r[7] & 0xFF) &&
           hlepc_job.x0 == (e->r[8] & 0xFF) && hlepc_job.x1 == (e->r[9] & 0xFF);
}

/* The real routine takes up to a third of a second for a scene, and the handheld's interrupts (its sound) run all through it.
 * Done in one go here, the whole of that work held the emulator's clock still for as long as the board needed for it (a note
 * that was playing was held: the last note of the confirm jingle, 23 ms long, came out 56 to 70 ms long on 2026-11-19). So,
 * unless `whole`, the rows are done a slice at a time: after each slice its cycles pass (hle_charge) with the CPU still at the
 * routine's entry, and the next step carries on from the next row. The picture is written to the LCD at the end, as the real
 * routine does. Anything that changes the stack pointer or the arguments in between starts the rows again. */
static int IRAM_ATTR hlepc_do_flush(Emu *e, int whole)
{
    uint32_t y0 = e->r[6] & 0xFF, y1 = e->r[7] & 0xFF, x0 = e->r[8] & 0xFF, x1 = e->r[9] & 0xFF;
    const int resumed = !whole && hlepc_job_here(e);
    uint32_t cyc = resumed ? 0 : 14, counter = resumed ? hlepc_job.counter : 0, res;
    const uint32_t BUF = hlepc_cfg.buf;
    const int parts = !whole && !e->hle_quick && !hle_big_cyc;   /* those two charge a whole call by its size */
    if (!whole) hlepc_job.active = 0;
    if (!(y0 > y1)) {
        for (uint32_t y = resumed ? hlepc_job.y : y0;;) {
            cyc += 4;
            if (!(x0 > x1)) {
                hlepc_row_prepare(e, (int32_t)y);
                for (uint32_t x = x0;;) {
                    uint32_t idx = counter;
                    counter = (counter + 1) & 0xFFFF;
                    cyc += 11;
                    hlepc_pick_on_row(e, (int32_t)x, &cyc, &res);
                    fw8(e, BUF + idx, (uint8_t)res);
                    cyc += 7;
                    x = (x + 1) & 0xFF;
                    if (!(x <= x1)) break;
                }
            }
            cyc += 5;
            y = (y + 1) & 0xFF;
            if (!(y <= y1)) break;
            if (parts && cyc >= HLEPC_SLICE) {
                hlepc_job.active = 1; hlepc_job.sp = e->sp; hlepc_job.y = y; hlepc_job.counter = counter;
                hlepc_job.y0 = y0; hlepc_job.y1 = y1; hlepc_job.x0 = x0; hlepc_job.x1 = x1;
#ifdef HLE_DEBUG_HOOK
                HLE_DEBUG_HOOK(e, cyc, e->hle_pct);
#endif
                hle_charge(e, e->hle_pct ? (uint32_t)((uint64_t)cyc * e->hle_pct / 100) : cyc);
                return 1;
            }
        }
    }
    uint32_t width = (x1 - x0 + 1) & 0xFFFF;
    cyc += 11;
    if (counter == 0) { cyc += 3; goto out; }
    cyc += 28 + 9;
    mem_write8(e, PC_LCDC, 0x2B);
    mem_write8(e, PC_LCDD, 0); mem_write8(e, PC_LCDD, (uint8_t)y0); mem_write8(e, PC_LCDD, 0); mem_write8(e, PC_LCDD, (uint8_t)y1);
    mem_write8(e, PC_LCDC, 0x2A);
    mem_write8(e, PC_LCDD, 0); mem_write8(e, PC_LCDD, (uint8_t)x0); mem_write8(e, PC_LCDD, 0); mem_write8(e, PC_LCDD, (uint8_t)x1);
    mem_write8(e, PC_LCDC, 0x2C);
    {
        uint32_t A = fr8(e, hlepc_cfg.limits), B = fr8(e, hlepc_cfg.limits + 1);
        uint32_t col = 0, y = y0;
        for (uint32_t k = 0; k < counter;) {
            uint32_t p = fr8(e, BUF + k);
            cyc += 8;
            int blend = 0;
            if (A > p) { }
            else {
                cyc += 7;
                if (B <= p) { }
                else {
                    cyc += 6;
                    if (((y - 0x1C) & 0xFF) > 0x3F) { }
                    else blend = 1;
                }
            }
            if (blend) {
                int32_t t = 0x5B - (int32_t)y;
                int neg = t < 0;
                int32_t q = (neg ? t + 3 : t) >> 2;
                uint32_t d = p - A;
                mem_write8(e, PC_LCDD, fr8(e, hlepc_cfg.blendA + (uint32_t)(q * 36) + d));
                mem_write8(e, PC_LCDD, fr8(e, hlepc_cfg.blendB + (uint32_t)(q * 36) + d));
                cyc += 38 + 3 * neg;
            } else {
                mem_write8(e, PC_LCDD, fr8(e, hlepc_cfg.hi + p));
                mem_write8(e, PC_LCDD, fr8(e, hlepc_cfg.lo + p));
                cyc += 10;
            }
            cyc += 7;
            col = (col + 1) & 0xFFFF;
            if (!(width > col)) { col = 0; y = (y + 1) & 0xFF; cyc += 3; }
            cyc += 6;
            k = (k + 1) & 0xFFFF;
        }
        cyc += 3;
    }
out:
    hlepc_ret(e, cyc);
    return 1;
}

/* Repaint a rectangle of the picture from the object table with the game's own flush routine, from outside the game (the petting scene edits the table while the CPU is paused).
 * Everything the routine touches that belongs to the running program (pc, sp, registers, charged time) is put back. */
void hlepc_repaint(Emu *e, int y0, int y1, int x0, int x1)
{
    uint32_t base = hlepc_is_hexa(e) ? (hlepc_code_ok(e->a0ram, HLEPC_BASE_HEXA) ? HLEPC_BASE_HEXA : 0)
                  : hlepc_code_ok(e->a0ram, HLEPC_BASE_NEW) ? HLEPC_BASE_NEW : hlepc_code_ok(e->a0ram, HLEPC_BASE_OLD) ? HLEPC_BASE_OLD : 0;
    if (!base) return;
    uint32_t spc = e->pc, ssp = e->sp, r6 = e->r[6], r7 = e->r[7], r8 = e->r[8], r9 = e->r[9], sst = hle_stall, sil = hle_stall_il, sq = e->hle_quick; uint64_t scy = e->cycles;
    e->r[6] = (uint32_t)y0; e->r[7] = (uint32_t)y1; e->r[8] = (uint32_t)x0; e->r[9] = (uint32_t)x1;
    hlepc_do_flush(e, 1);   /* in one go, and without touching a FLUSH of the game's own that is part-way */
    e->pc = spc; e->sp = ssp; e->r[6] = r6; e->r[7] = r7; e->r[8] = r8; e->r[9] = r9; hle_stall = sst; hle_stall_il = sil; e->hle_quick = (typeof(e->hle_quick))sq; e->cycles = scy;
}

static inline int hlepc_entry(const Emu *e, uint32_t *base, int *isFlush)
{
    uint32_t pc = e->pc;
    if (hlepc_is_hexa(e)) {
        if (pc == HLEPC_PICK_H)  { *base = HLEPC_BASE_HEXA; *isFlush = 0; return 1; }
        if (pc == HLEPC_FLUSH_H) { *base = HLEPC_BASE_HEXA; *isFlush = 1; return 1; }
        return 0;
    }
    if (pc == HLEPC_PICK_A)  { *base = HLEPC_BASE_NEW; *isFlush = 0; return 1; }
    if (pc == HLEPC_FLUSH_A) { *base = HLEPC_BASE_NEW; *isFlush = 1; return 1; }
    if (pc == HLEPC_PICK_B)  { *base = HLEPC_BASE_OLD; *isFlush = 0; return 1; }
    if (pc == HLEPC_FLUSH_B) { *base = HLEPC_BASE_OLD; *isFlush = 1; return 1; }
    return 0;
}

static int IRAM_ATTR hle_try_pc(Emu *e)
{
    uint32_t base; int isFlush;
    if (hlepc_div_pc && e->pc == hlepc_div_pc) return hlepc_do_div(e);
    if (!hlepc_entry(e, &base, &isFlush)) return 0;
    if (isFlush && hlepc_job_here(e)) return hlepc_do_flush(e, 0);   /* the next rows: the code was checked when it began */
    if (!hlepc_code_and_div_ok(e, base)) return 0;
    return isFlush ? hlepc_do_flush(e, 0) : hlepc_do_pick(e);
}
