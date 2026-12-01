#include "../flavor.h"
#if TAMA_HAS_MEETS   /* the whole file: see flavor.h */
/* Native replacement for the firmware's per-pixel compositor (derivation in docs/research-notes.md). Reads the object table / sprite data through the core's memory. */
#include "meets_core.h"
#include <string.h>

/* direct reads of the two places the compositor looks: the SRAM and the flash image (everything else reads as 0) */
static inline uint8_t r8(MeetsCore *c, uint32_t a)
{
    uint32_t o;
    if ((o = a - MEETS_SRAM_BASE) < MEETS_SRAM_SIZE) return c->sram[o];
    if ((a >> 24) == 0x20 && (o = a & 0x7FFFFFu) < MEETS_ROM_SIZE) { const uint8_t *g = c->rom[o >> MEETS_GRAN_SHIFT]; return g ? g[o & (MEETS_GRAN_SIZE - 1)] : (uint8_t)meets_rom_rd_pages(c, o, 1); }
    return 0;
}
static inline uint16_t r16(MeetsCore *c, uint32_t a) { return (uint16_t)(r8(c, a) | (r8(c, a + 1) << 8)); }
static inline uint32_t r32(MeetsCore *c, uint32_t a) { return r16(c, a) | ((uint32_t)r16(c, a + 2) << 16); }

typedef struct { uint32_t rec, img, obj; uint16_t fl, x, y, pal, off; uint8_t w, h; uint8_t rank; } Obj;
typedef struct { Obj o[48]; int n; int cnt; uint16_t *fb; } Scene;

/* The newer builds keep the same object table with every field 4 bytes lower (MeetsFw.layout 1) and their compositor no longer looks at flag 0x4000. */
static void scene_load(MeetsCore *c, Scene *s, uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1)   /* the objects (top first) that can touch the rectangle */
{
    const uint32_t sh = c->fw->layout ? 4u : 0u;
    int cnt = r8(c, c->fw->objt + 8 - sh); s->n = 0; s->cnt = cnt;
    uint32_t fbp = r32(c, c->fw->fbptr); s->fb = (uint16_t *)(c->sram + ((fbp - MEETS_SRAM_BASE) & (MEETS_SRAM_SIZE - 1)));
    for (int i = cnt - 1; i >= 0 && s->n < 48; i--) {
        uint32_t rec = c->fw->objt + 20u * (uint32_t)i;
        uint32_t img = r32(c, rec + 0xc - sh); if (!img) continue;
        uint16_t fl = r16(c, rec + 0x1a - sh); if ((fl & 0x4000) && !c->fw->layout) continue;
        Obj *o = &s->o[s->n];
        o->x = r16(c, rec + 0x10 - sh); o->y = r16(c, rec + 0x12 - sh); o->w = r8(c, rec + 0x14 - sh); o->h = r8(c, rec + 0x15 - sh);
        /* cheap reject: the object's box (16-bit wrap arithmetic as in the firmware) misses the rectangle */
        int ox0 = (int16_t)o->x, oy0 = (int16_t)o->y;
        if (ox0 >= 0 && oy0 >= 0 && (ox0 > (int)x1 || oy0 > (int)y1 || ox0 + o->w <= (int)x0 || oy0 + o->h <= (int)y0)) continue;
        o->rank = (uint8_t)(cnt - 1 - i); o->rec = rec; o->img = img; o->obj = rec + 0xc - sh; o->fl = fl; o->pal = r16(c, rec + 0x18 - sh); o->off = r16(c, rec + 0x1c - sh);
        s->n++;
    }
}
static uint16_t pix(MeetsCore *c, const Obj *o, uint32_t dx, uint32_t dy)
{
    uint16_t fl = o->fl;
    if (fl & 0x40) { uint32_t t = dx; dx = dy; dy = t; }
    if (fl & 0x20) dy = (o->h - 1 - dy) & 0xFF;
    if (fl & 0x10) dx = (o->w - 1 - dx) & 0xFF;
    uint32_t w = r8(c, o->img);
    if (fl & 0x8000) return r8(c, o->img + dx + dy * w + o->off + 6);
    if ((fl & 0x400) && dy == 0 && dx <= 4 && (fl & 0x800)) return 0;
    uint8_t b = r8(c, o->img + (w >> 1) * dy + o->off + (dx >> 1) + 6);
    return (dx & 1) ? (uint16_t)(b >> 4) : (uint16_t)(b & 0xF);
}
static uint16_t G(MeetsCore *c, const Scene *s, int x, int y)
{
    int it = s->cnt;
    for (int i = 0; i < s->n; i++) {
        const Obj *o = &s->o[i];
        int dy = (int16_t)(uint16_t)(y - o->y); if (dy < 0) continue; if ((int)o->h <= dy) continue;
        int dx = (int16_t)(uint16_t)(x - o->x); if (dx < 0) continue; if ((int)o->w <= dx) continue;
        if (o->fl & 0x1000) { c->hle_iter += (uint64_t)o->rank + 1; return s->fb[(uint16_t)((y << 7) + x)]; }
        uint16_t p = pix(c, o, (uint32_t)dx & 0xFF, (uint32_t)dy & 0xFF);
        if (o->fl & 0x2000) { uint32_t q = (~(uint32_t)p) & 0xFFFF, mod = r8(c, o->img + 2); p = (uint16_t)(mod ? q % mod : q); }
        if (p) { c->hle_iter += (uint64_t)o->rank + 1; return (uint16_t)(p + o->pal); }
    }
    c->hle_iter += (uint64_t)it;
    return 0;
}

void meets_hle_fill_g(MeetsCore *c, uint32_t y0, uint32_t y1, uint32_t x0, uint32_t x1)
{
    Scene s; scene_load(c, &s, x0, x1, y0, y1);
    uint16_t idx = (uint16_t)((y0 << 7) + x0), stride = (uint16_t)(x0 - x1 + 0x7f);
    if (y0 > y1) return;
    if (x0 <= x1) c->hle_px[0] += (uint64_t)(y1 - y0 + 1) * (x1 - x0 + 1);
    for (uint32_t y = y0;;) {
        if (x0 <= x1) { for (uint32_t x = x0;;) { s.fb[idx] = G(c, &s, (int16_t)x, (int16_t)y); idx++; x = (x + 1) & 0xFF; if (x1 < x) break; } }
        idx = (uint16_t)(idx + stride);
        y = (y + 1) & 0xFF; if (y1 < y) break;
    }
}
void meets_hle_fill_pal(MeetsCore *c, uint32_t y0, uint32_t y1, uint32_t x0, uint32_t x1)
{
    Scene s; scene_load(c, &s, x0, x1, y0, y1);
    uint16_t idx = (uint16_t)((y0 << 7) + x0), stride = (uint16_t)(x0 - x1 + 0x7f);
    uint32_t lo = r8(c, c->fw->pal_lo), hi = r8(c, c->fw->pal_lo + 1), pal_k = c->fw->layout ? 4u : 8u;
    if (y0 > y1) return;
    if (x0 <= x1) c->hle_px[1] += (uint64_t)(y1 - y0 + 1) * (x1 - x0 + 1);
    for (uint32_t y = y0;;) {
        uint32_t x = x0 & 0xFF;
        if (!(x1 < x)) {
            for (;;) {
                uint16_t p = G(c, &s, (int16_t)x, (int16_t)y);
                uint32_t r = r8(c, c->fw->pal_r + p + pal_k), g = r8(c, c->fw->pal_g + p + pal_k), b = r8(c, c->fw->pal_b + p + pal_k);
                if (!(lo > p) && !(hi <= p) && !(y > 0x40)) {
                    uint32_t t = 0x40 - y;
                    r = (((r * (0x40 - t)) + 0x58 * t) & 0xFFFF) >> 6; g = (((g * (0x40 - t)) + 0x51 * t) & 0xFFFF) >> 6; b = (((b * (0x40 - t)) + 0xA0 * t) & 0xFFFF) >> 6;
                }
                s.fb[idx] = (uint16_t)((((r >> 3) & 0x1F) << 11) | ((g << 3) & 0x7E0) | ((b & 0xFF) >> 3));
                idx++; x = (x + 1) & 0xFF; if (x1 < x) break;
            }
        }
        idx = (uint16_t)(idx + stride);
        y = (y + 1) & 0xFF; if (y1 < y) break;
    }
}
/* The compositor's third caller: a rectangle of the composed picture captured as bytes. A pixel below `base` is passed over (and takes no
 * place); any other goes, less `base`, to the next byte of the buffer, which is laid out like the frame buffer (128 to a row). The game
 * uses it with its interrupts off while it saves (a marriage on the board, 27 November 2026: the firmware's own loop took about five
 * seconds interpreted, about half a second on the toy). The same walk as meets_hle_fill_g. */
void meets_hle_fill_b(MeetsCore *c, uint32_t y0, uint32_t y1, uint32_t x0, uint32_t x1, uint32_t base)
{
    if (y0 > y1) return;
    Scene s; scene_load(c, &s, x0, x1, y0, y1);
    uint16_t idx = (uint16_t)((y0 << 7) + x0), stride = (uint16_t)(x0 - x1 + 0x7f);
    if (x0 <= x1) c->hle_px[0] += (uint64_t)(y1 - y0 + 1) * (x1 - x0 + 1);
    for (uint32_t y = y0;;) {
        if (x0 <= x1) {
            for (uint32_t x = x0;;) {
                const uint32_t p = G(c, &s, (int16_t)x, (int16_t)y);
                if (p >= base) {
                    const uint32_t o = c->fw->fill_b_dst + idx - MEETS_SRAM_BASE;
                    if (o < MEETS_SRAM_SIZE) c->sram[o] = (uint8_t)(p - base);
                    idx++;
                }
                x = (x + 1) & 0xFF; if (x1 < x) break;
            }
        }
        idx = (uint16_t)(idx + stride);
        y = (y + 1) & 0xFF; if (y1 < y) break;
    }
}
#endif  /* TAMA_HAS_MEETS */
