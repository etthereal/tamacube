/* GeneralPlus GPL162xx-style PPU (tile pages + sprites), ported from MAME's gpl_renderer.cpp / generalplus_gpl162xx_soc_video.cpp
 * (BSD-3-Clause, Ryan Holtz / David Haywood). It renders from the harness' video registers: RAM() (0x7000..0x77ff), the palette RAM
 * and the two sprite RAM banks, reading tile/sprite graphics through gfx_read() (the CPU address space; flash is mapped at 0x9000).
 * Included by smart_pc.c; it needs: RAM(0x10000), gfx_read(addr) and the palram / spram arrays defined there. */
#ifndef SMART_PPU_H
#define SMART_PPU_H
#include <stdint.h>
#include "smart_ram.h"
#include <string.h>

extern uint16_t palram[1024];
extern uint16_t spram[0x800];
static uint16_t gfx_read(uint32_t a);

/* What a render reads: the live picture registers, palette and sprites, or the copy taken at the end of a game frame (sm_picture565_snap).
 * The game rewrites sprites and then their palettes at the start of a frame; a picture drawn in between got black sprites (black lines on
 * the board, where the display task draws on the other core while the game runs). */
#define PPU_SNAP_REGS 0x200u                     /* 0x7000..0x71ff: the picture registers and the row scroll table */
static const uint16_t *ppu_regs;                  /* NULL: the live registers in RAM */
static const uint16_t *ppu_pal = palram, *ppu_spr = spram;
#define VR(a) (ppu_regs ? ppu_regs[(a) - 0x7000u] : RAM((a)))
static uint16_t ppu_linebuf[640];

static inline uint8_t ppu_mix(uint8_t bottom, uint8_t top, uint8_t alpha) { return (uint8_t)(((0x20 - alpha) * bottom + alpha * top) >> 5); }

static void ppu_tilestrip(uint32_t screenwidth, uint32_t drawwidthmask, int blend, int flip_x, uint32_t tile_h, uint32_t tile_w, uint32_t gfxaddr, uint32_t tile,
                          uint32_t tile_scanline, int drawx, int flip_y, uint32_t palette_offset, uint32_t nc_bpp, uint32_t bits_per_row, uint32_t words_per_tile, uint8_t blendlevel)
{
    uint32_t yflipmask = flip_y ? tile_h - 1 : 0;
    uint32_t m = gfxaddr + words_per_tile * tile + bits_per_row * (tile_scanline ^ yflipmask);
    uint32_t bits = 0, nbits = 0;
    for (int32_t x = flip_x ? (int32_t)tile_w - 1 : 0; flip_x ? x >= 0 : x < (int32_t)tile_w; flip_x ? x-- : x++) {
        int realdrawpos = (drawx + x) & drawwidthmask;
        bits <<= nc_bpp;
        if (nbits < nc_bpp) {
            uint16_t b = gfx_read(m++ & 0x7ffffff);
            b = (uint16_t)((b << 8) | (b >> 8));
            bits |= (uint32_t)b << (nc_bpp - nbits);
            nbits += 16;
        }
        nbits -= nc_bpp;
        uint32_t pal = palette_offset + (bits >> 16);
        bits &= 0xffff;
        if (realdrawpos >= 0 && realdrawpos < (int)screenwidth) {
            uint16_t rgb = ppu_pal[pal & 0x3ff];
            if (!(rgb & 0x8000)) {
                if (blend && !(ppu_linebuf[realdrawpos] & 0x8000)) {
                    uint16_t o = ppu_linebuf[realdrawpos];
                    ppu_linebuf[realdrawpos] = (uint16_t)((ppu_mix((o >> 10) & 0x1f, (rgb >> 10) & 0x1f, blendlevel) << 10) | (ppu_mix((o >> 5) & 0x1f, (rgb >> 5) & 0x1f, blendlevel) << 5) | ppu_mix(o & 0x1f, rgb & 0x1f, blendlevel));
                } else ppu_linebuf[realdrawpos] = rgb;
            }
        }
    }
}

static void ppu_draw_sprite(uint32_t palbank, int highres, uint32_t scanline, int priority, uint32_t spritegfx, uint32_t base_addr)
{
    uint32_t tile = ppu_spr[base_addr + 0];
    int16_t x = (int16_t)ppu_spr[base_addr + 1], y = (int16_t)ppu_spr[base_addr + 2];
    uint16_t attr = ppu_spr[base_addr + 3];
    if (!tile) return;
    if (((attr & 0x3000) >> 12) != (uint32_t)priority) return;
    uint32_t screenwidth = 320, screenheight = 256, xmask = 0x1ff, ymask = 0x1ff;
    if (highres) { screenwidth = 640; screenheight = 512; xmask = 0x3ff; ymask = 0x3ff; }
    uint32_t tile_h = 8u << ((attr & 0x00c0) >> 6), tile_w = 8u << ((attr & 0x0030) >> 4);
    if (!(VR(0x7042) & 0x0002)) { x = (int16_t)(((screenwidth / 2) + x) - tile_w / 2); y = (int16_t)(((screenheight / 2) - y) - (tile_h / 2)); }
    x &= xmask; y &= ymask;
    int firstline = y, lastline = (y + (int)(tile_h - 1)) & ymask;
    int blend = (attr & 0x4000) != 0, flip_x = (attr & 0x0004) != 0, flip_y = (attr & 0x0008) != 0;
    uint32_t bpp = attr & 3, nc_bpp = (bpp + 1) << 1, bits_per_row = nc_bpp * tile_w / 16;
    static const uint8_t lv[4] = { 0x08, 0x10, 0x18, 0x20 };
    uint8_t blendlevel = lv[VR(0x702a) & 3];
    uint32_t words_per_tile = bits_per_row * tile_h;
    tile |= (uint32_t)(ppu_spr[(base_addr / 4) + 0x400] & 0x00ff) << 16;           /* regular extended mode: one extra word per sprite in bank 1 */
    blendlevel = (uint8_t)(((ppu_spr[(base_addr / 4) + 0x400] & 0x3f00) >> 8) >> 1);
    if (VR(0x7042) & 0x0010) words_per_tile = 8; else tile &= 0xffff;           /* direct addressing mode */
    uint32_t palette_offset = (attr & 0x0f00) >> 4;
    if (palbank & 1) palette_offset |= 0x100;
    if (attr & 0x8000) palette_offset |= 0x200;
    palette_offset >>= nc_bpp; palette_offset <<= nc_bpp;
    if (firstline < lastline) {
        int scanx = (int)scanline - firstline;
        if (scanx >= 0 && (int)scanline <= lastline) ppu_tilestrip(screenwidth, xmask, blend, flip_x, tile_h, tile_w, spritegfx, tile, scanx, x, flip_y, palette_offset, nc_bpp, bits_per_row, words_per_tile, blendlevel);
    } else {
        int tf = firstline - (int)(screenheight << 1), tl = lastline, scanx = (int)scanline - tf;
        if (scanx >= 0 && (int)scanline <= tl) ppu_tilestrip(screenwidth, xmask, blend, flip_x, tile_h, tile_w, spritegfx, tile, scanx, x, flip_y, palette_offset, nc_bpp, bits_per_row, words_per_tile, blendlevel);
        tf = firstline; tl = lastline + (int)(screenheight << 1); scanx = (int)scanline - tf;
        if (scanx >= 0 && (int)scanline <= tl) ppu_tilestrip(screenwidth, xmask, blend, flip_x, tile_h, tile_w, spritegfx, tile, scanx, x, flip_y, palette_offset, nc_bpp, bits_per_row, words_per_tile, blendlevel);
    }
}

static void ppu_draw_sprites(uint32_t palbank, int highres, uint32_t scanline, int priority, uint32_t spritegfx)
{
    if (!(VR(0x7042) & 0x0001)) return;
    int sprlimit = (VR(0x7042) & 0xff00) >> 8; if (sprlimit == 0) sprlimit = 0x100;
    for (int n = 0; n < sprlimit; n++) ppu_draw_sprite(palbank, highres, scanline, priority, spritegfx, 4u * n);
}

static void ppu_draw_page(uint32_t palbank, uint32_t scanline, int priority, uint16_t gfx_msb, uint16_t gfx_lsb, const uint16_t *scroll, const uint16_t *regs, uint32_t which)
{
    uint32_t attr = regs[0], ctrl = regs[1];
    if (!(ctrl & 0x0008)) return;
    if (((attr & 0x3000) >> 12) != (uint32_t)priority) return;
    uint32_t gfxfull = (VR(0x707f) & 0x0040) ? (((uint32_t)(gfx_msb & 0x07ff) << 16) | gfx_lsb) : (uint32_t)gfx_lsb * 0x40;
    if (ctrl & 0x0001) {                                                         /* bitmap / line map mode */
        uint32_t tilemap = regs[2], palette_map = regs[3], yscroll = scroll[1];
        if (!tilemap && (ctrl & 0x80)) {                                         /* no line table: a 128 x 128 RGB565 picture in the LCD window. The camera's photos are
                                                                                    stored like this (read back from the LCD panel) and the album shows them so */
            if (scanline < 128) { uint32_t src = gfxfull + scanline * 128; for (int i = 0; i < 128; i++) { uint16_t d = gfx_read(src + i); ppu_linebuf[96 + i] = (uint16_t)(((d >> 11) << 10) | (((d >> 6) & 31) << 5) | (d & 31)); } }
            return;
        }
        uint32_t realline = (scanline + yscroll) & 0xff;
        uint32_t tile = gfx_read(tilemap + realline);
        uint16_t palette = gfx_read(palette_map + realline / 2);
        if (scanline & 1) palette >>= 8; else palette &= 0x00ff;
        uint32_t sourcebase = tile | ((uint32_t)palette << 16); sourcebase += gfxfull;
        if (ctrl & 0x80) { for (int i = 0; i < 320; i++) { uint16_t d = gfx_read(sourcebase + i); if (!(d & 0x8000)) ppu_linebuf[i] = d & 0x7fff; } }
        else {
            uint32_t bpp = attr & 3, nc_bpp = (bpp + 1) << 1, palette_offset = (attr & 0x0f00) >> 4;
            palette_offset >>= nc_bpp; palette_offset <<= nc_bpp;
            uint32_t bits = 0, nbits = 0;
            for (int i = 0; i < 320; i++) {
                bits <<= nc_bpp;
                if (nbits < nc_bpp) { uint16_t b = gfx_read(sourcebase++ & 0x3fffff); b = (uint16_t)((b << 8) | (b >> 8)); bits |= (uint32_t)b << (nc_bpp - nbits); nbits += 16; }
                nbits -= nc_bpp;
                uint32_t pal = palette_offset + (bits >> 16); bits &= 0xffff;
                uint16_t rgb = ppu_pal[pal & 0x3ff]; if (!(rgb & 0x8000)) ppu_linebuf[i] = rgb;
            }
        }
        return;
    }
    uint32_t logical_scanline = scanline, total_width, y_mask, screenwidth;
    if (attr & 0x8000) { total_width = 1024; y_mask = 0x200; screenwidth = 640; } else { total_width = 512; y_mask = 0x100; screenwidth = 320; }
    if (attr & 0x4000) y_mask <<= 1;
    uint32_t drawwidthmask = total_width - 1; y_mask--;
    uint32_t xscroll = scroll[0], yscroll = scroll[1], tilemap_rambase = regs[2], exattr_rambase = regs[3];
    int tile_width = (attr & 0x0030) >> 4;
    uint32_t tile_h = 8u << ((attr & 0x00c0) >> 6), tile_w = 8u << tile_width, tile_count_x = total_width / tile_w;
    uint32_t bitmap_y = (logical_scanline + yscroll) & y_mask, y0 = bitmap_y / tile_h, tile_scanline = bitmap_y % tile_h;
    uint32_t bpp = attr & 3, nc_bpp = (bpp + 1) << 1, bits_per_row = nc_bpp * tile_w / 16;
    int row_scroll = (ctrl & 0x0010) != 0;
    static const uint8_t lv[4] = { 0x08, 0x10, 0x18, 0x20 };
    uint8_t blendlevel = lv[VR(0x702a) & 3];
    uint32_t words_per_tile = (VR(0x707f) & 0x0004) ? 8 : bits_per_row * tile_h;
    int realxscroll = (int)xscroll;
    if (row_scroll) realxscroll += (int16_t)VR(0x7100 + (logical_scanline & 0xff));
    int upperscrollbits = realxscroll >> (tile_width + 3), endpos = (int)((screenwidth + tile_w) / tile_w);
    (void)which;
    for (int x0 = 0; x0 < endpos; x0++) {
        int realx0 = (x0 + upperscrollbits) & (int)(tile_count_x - 1);
        uint32_t tile_address = realx0 + (tile_count_x * y0);
        uint32_t tile = (ctrl & 0x0004) ? gfx_read(tilemap_rambase) : gfx_read(tilemap_rambase + tile_address);
        if (!tile && (VR(0x707f) & 0x0002)) continue;
        uint32_t tileattr = attr, tilectrl = ctrl;
        if (VR(0x707f) & 0x0004) {
            uint16_t ex = (tilectrl & 0x0004) ? gfx_read(exattr_rambase) : gfx_read(exattr_rambase + tile_address / 2);
            if (realx0 & 1) ex >>= 8; else ex &= 0x00ff;
            tile |= (uint32_t)(ex & 0xff) << 16;
        } else if ((tilectrl & 2) == 0) {
            uint16_t ex = (tilectrl & 0x0004) ? gfx_read(exattr_rambase) : gfx_read(exattr_rambase + tile_address / 2);
            if (realx0 & 1) ex >>= 8; else ex &= 0x00ff;
            tileattr &= ~0x000cu; tileattr |= (ex >> 2) & 0x000c;
            tileattr &= ~0x0f00u; tileattr |= (ex << 8) & 0x0f00;
            tilectrl &= ~0x0100u; tilectrl |= (ex << 2) & 0x0100;
        }
        int blend = (tilectrl & 0x0100) != 0, flip_x = (tileattr & 4) != 0, flip_y = (tileattr & 8) != 0;
        uint32_t palette_offset = (tileattr & 0x0f00) >> 4;
        if (gfx_msb & 0x8000) palette_offset |= 0x200;
        palette_offset >>= nc_bpp; palette_offset <<= nc_bpp;
        int drawx = (int)(x0 * tile_w) - (realxscroll & (int)(tile_w - 1));
        ppu_tilestrip(screenwidth, drawwidthmask, blend, flip_x, tile_h, tile_w, gfxfull, tile, tile_scanline, drawx, flip_y, palette_offset, nc_bpp, bits_per_row, words_per_tile, blendlevel);
    }
}

/* render the 320x240 picture into rgb888 (w*h*3 bytes) */
static void ppu_render(uint8_t *rgb, int W, int H)
{
    uint32_t palbank = VR(0x703a);
    uint16_t spr_lsb = VR(0x7022), spr_msb = VR(0x702d);
    uint32_t spritegfx = (VR(0x707f) & 0x0040) ? (((uint32_t)(spr_msb & 0x07ff) << 16) | spr_lsb) : (uint32_t)spr_lsb * 0x40;
    uint16_t sc[4][2] = { { VR(0x7010), VR(0x7011) }, { VR(0x7016), VR(0x7017) }, { VR(0x7000), VR(0x7001) }, { VR(0x7008), VR(0x7009) } };
    uint16_t rg[4][4] = { { VR(0x7012), VR(0x7013), VR(0x7014), VR(0x7015) }, { VR(0x7018), VR(0x7019), VR(0x701a), VR(0x701b) }, { VR(0x7004), VR(0x7005), VR(0x7006), VR(0x7007) }, { VR(0x700c), VR(0x700d), VR(0x700e), VR(0x700f) } };
    uint16_t gl[4] = { VR(0x7020), VR(0x7021), VR(0x7023), VR(0x7024) }, gm[4] = { VR(0x702b), VR(0x702c), VR(0x702e), VR(0x702f) };
    for (int line = 0; line < H; line++) {
        for (int x = 0; x < 640; x++) ppu_linebuf[x] = 0;
        for (int p = 0; p < 4; p++) {
            for (int t = 0; t < 4; t++) ppu_draw_page(palbank, (uint32_t)line, p, gm[t], gl[t], sc[t], rg[t], (uint32_t)t);
            ppu_draw_sprites(palbank, 0, (uint32_t)line, p, spritegfx);
        }
        for (int x = 0; x < W; x++) {
            uint16_t px = (ppu_linebuf[x] & 0x8000) ? 0 : ppu_linebuf[x];
            uint8_t *o = rgb + ((size_t)line * W + x) * 3;
            o[0] = (uint8_t)(((px >> 10) & 31) << 3 | ((px >> 10) & 31) >> 2); o[1] = (uint8_t)(((px >> 5) & 31) << 3 | ((px >> 5) & 31) >> 2); o[2] = (uint8_t)((px & 31) << 3 | (px & 31) >> 2);
        }
    }
}

/* render only the LCD window (x0.., y0.., w x h) straight to RGB565: the Smart's panel shows 128 x 128 pixels of the 320 x 240 PPU canvas */
static void ppu_render_win(uint16_t *out, int x0, int y0, int w, int h)
{
    uint32_t palbank = VR(0x703a);
    uint16_t spr_lsb = VR(0x7022), spr_msb = VR(0x702d);
    uint32_t spritegfx = (VR(0x707f) & 0x0040) ? (((uint32_t)(spr_msb & 0x07ff) << 16) | spr_lsb) : (uint32_t)spr_lsb * 0x40;
    uint16_t sc[4][2] = { { VR(0x7010), VR(0x7011) }, { VR(0x7016), VR(0x7017) }, { VR(0x7000), VR(0x7001) }, { VR(0x7008), VR(0x7009) } };
    uint16_t rg[4][4] = { { VR(0x7012), VR(0x7013), VR(0x7014), VR(0x7015) }, { VR(0x7018), VR(0x7019), VR(0x701a), VR(0x701b) }, { VR(0x7004), VR(0x7005), VR(0x7006), VR(0x7007) }, { VR(0x700c), VR(0x700d), VR(0x700e), VR(0x700f) } };
    uint16_t gl[4] = { VR(0x7020), VR(0x7021), VR(0x7023), VR(0x7024) }, gm[4] = { VR(0x702b), VR(0x702c), VR(0x702e), VR(0x702f) };
    for (int row = 0; row < h; row++) {
        uint32_t line = (uint32_t)(y0 + row);
        for (int x = 0; x < 640; x++) ppu_linebuf[x] = 0;
        for (int p = 0; p < 4; p++) {
            for (int t = 0; t < 4; t++) ppu_draw_page(palbank, line, p, gm[t], gl[t], sc[t], rg[t], (uint32_t)t);
            ppu_draw_sprites(palbank, 0, line, p, spritegfx);
        }
        for (int x = 0; x < w; x++) {
            uint16_t px = ppu_linebuf[x0 + x]; if (px & 0x8000) px = 0;
            uint32_t r5 = (px >> 10) & 31, g5 = (px >> 5) & 31, b5 = px & 31;
            out[row * w + x] = (uint16_t)((r5 << 11) | (((g5 << 1) | (g5 >> 4)) << 5) | b5);
        }
    }
}
#endif
