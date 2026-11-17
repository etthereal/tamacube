"""Draws the Pix's picture from the state of the SNC7320's picture unit (0x40050000), for the PC core.

The unit is a relative of the GeneralPlus one in the Tamagotchi Smart (tools/smart/pc_core/smart_ppu.h): a bitmap layer read
through a line table, and sprites of (tile, x, y, attributes) with 16-colour palettes, a rotate / zoom matrix per sprite,
per-sprite blending and a fade of the whole picture. What is implemented here is what the firmware has been seen to use;
README.md lists the registers and what is still unknown.
"""
import struct
from PIL import Image

W = H = 128

# offsets inside the unit's own memory (0x40051000 = 0)
LINE_ATTR = 0x0000      # bitmap layer: high byte of each line's address, two lines per word
LINE_LOW = 0x0800       # bitmap layer: low word of each line's address
PALETTE = 0x3800        # 0x40054800: 4096 colours, RGB555, bit 15 = transparent
SPRITES = 0x5800        # 0x40056800: 256 sprites, 4 words each
MATRICES = 0x6000       # 0x40057000: 64 rotate / zoom matrices, 8 words each

# attribute bits 5:4 of a rotated or zoomed sprite: the box it is drawn in is the sprite's size << this (the firmware's own table)
BOX_SHIFT = (0, 1, 3, 2)


def rgb555(c):
    return ((c >> 10 & 31) * 255 // 31, (c >> 5 & 31) * 255 // 31, (c & 31) * 255 // 31)


def render(pix, hw):
    """Returns the 128 x 128 picture as a PIL image (black while the toy is switched off)."""
    if 'power' in hw and not hw['power'].on: return Image.new('RGB', (W, H))
    regs = hw['display'].regs
    mem = hw['ppuram'].mem
    pal = struct.unpack_from('<4096H', mem, PALETTE)
    back = regs.get(0x70, 0)                      # background colour, RGB565
    fb = [((back >> 11) * 255 // 31, (back >> 5 & 63) * 255 // 63, (back & 31) * 255 // 31)] * (W * H)

    # the bitmap layer (+0x10 bit 3 = on, bit 0 = bitmap through the line table): RGB565 lines in RAM
    ctrl = regs.get(0x10, 0)
    if ctrl & 8 and ctrl & 1 and regs.get(0x00, 0) & 1:
        for y in range(H):
            lo = struct.unpack_from('<H', mem, LINE_LOW + 2 * y)[0]
            hi = (struct.unpack_from('<H', mem, LINE_ATTR + 2 * (y // 2))[0] >> (8 * (y & 1))) & 0xff
            line = pix.mem(0x30000000 + (hi << 16 | lo), 2 * W)
            if not line: continue
            for x, v in enumerate(struct.unpack('<%dH' % W, line)):
                fb[y * W + x] = ((v >> 11) * 255 // 31, (v >> 5 & 63) * 255 // 63, (v & 31) * 255 // 31)

    # sprites: +0x4C = address of their pixel data.
    #   word 0: tile. Tile 0 is a real tile (the firmware's allocator hands it out like any other).
    #   word 1: bits 9:0 x (bit 6 of the attributes is its sign), bits 15:10 which matrix a rotated / zoomed sprite uses
    #   word 2: bits 9:0 y (10-bit signed), bits 12:10 width and 15:13 height as 8 << n
    #   word 3: bits 1:0 colour depth (2, 4, 6, 8 bits), 2 and 3 flips, 5:4 box size of a rotated sprite, 6 sign of x,
    #           7 rotate / zoom through a matrix, 11:8 palette, 13:12 depth (not used for ordering here: every reachable screen
    #           gives all its sprites the same value), 14 blend with what is below at level +0x6C (0..16), 15 sprite on
    seg = regs.get(0x4c, 0)
    blend_level = min(regs.get(0x6c, 0) & 0x1f, 16)
    if seg:
        for n in range(256):
            tile, sx, sy, attr = struct.unpack_from('<4H', mem, SPRITES + 8 * n)
            if not attr & 0x8000: continue
            w = 8 << (sy >> 10 & 7); h = 8 << (sy >> 13 & 7)
            bpp = ((attr & 3) + 1) * 2
            x = (sx & 0x3ff) - (0x400 if attr & 0x40 else 0)
            y = sy & 0x3ff; y -= 0x400 if y & 0x200 else 0
            affine = attr & 0x80
            if affine:
                s = BOX_SHIFT[attr >> 4 & 3]
                bw, bh = w << s, h << s
                pa, pb, pc, pd, ox_lo, ox_hi, oy_lo, oy_hi = struct.unpack_from('<4h4H', mem, MATRICES + 16 * (sx >> 10))
                ox = ox_lo | ox_hi << 16; ox -= 1 << 32 if ox & 0x80000000 else 0
                oy = oy_lo | oy_hi << 16; oy -= 1 << 32 if oy & 0x80000000 else 0
            else:
                bw, bh = w, h
            left = W // 2 + x - bw // 2; top = H // 2 - y - bh // 2
            if left >= W or top >= H or left + bw <= 0 or top + bh <= 0: continue
            size = w * h * bpp // 8
            data = pix.mem(seg + tile * size, size)
            if not data: continue
            # the palette: 16-colour banks for 2, 4 (and 6) bits a pixel, 256-colour banks for 8 bits (README "Cooking":
            # the firmware's palette slots, 0x104A, put an 8-bit image's colours at bank * 256)
            palbase = (attr >> 8 & 15) * (256 if bpp == 8 else 16)
            flipx, flipy = attr & 4, attr & 8
            mask = (1 << bpp) - 1
            half = w * bpp == 16                   # a row of 16 bits: the unit reads 32-bit words and takes the upper half first
            blend = attr & 0x4000
            for by in range(bh):
                py = top + by
                if not 0 <= py < H: continue
                for bx in range(bw):
                    px = left + bx
                    if not 0 <= px < W: continue
                    if affine:                     # the matrix maps a pixel of the box to a pixel of the sprite, in 1/256ths
                        tx = (pa * bx + pb * by + ox) >> 8; ty = (pc * bx + pd * by + oy) >> 8
                        if not (0 <= tx < w and 0 <= ty < h): continue
                    else:
                        tx, ty = bx, by
                    if flipx: tx = w - 1 - tx
                    if flipy: ty = h - 1 - ty
                    bit = ((ty ^ 1 if half else ty) * w + tx) * bpp
                    v = (data[bit >> 3] | (data[(bit >> 3) + 1] << 8 if (bit >> 3) + 1 < len(data) else 0)) >> (bit & 7) & mask
                    c = pal[(palbase + v) & 0xfff]
                    if c & 0x8000: continue
                    if blend:
                        o = fb[py * W + px]; t = rgb555(c)
                        fb[py * W + px] = tuple((t[i] * blend_level + o[i] * (16 - blend_level)) // 16 for i in range(3))
                    else:
                        fb[py * W + px] = rgb555(c)

    # fade (+0x74): bit 7 on, bits 4:0 level 0..16 (16 = all fade colour), bit 5 = towards black, clear = towards white
    fade = regs.get(0x74, 0)
    if fade & 0x80:
        lv = min(fade & 0x1f, 16)
        if lv:
            to = 0 if fade & 0x20 else 255
            fb = [tuple((c * (16 - lv) + to * lv) // 16 for c in p) for p in fb]

    img = Image.new('RGB', (W, H))
    img.putdata(fb)
    return img
