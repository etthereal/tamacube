"""Decode the Smart's sprites from the ROM (GPL162xx PPU layout, see smart_ppu.h): run the PC emulator, read sprite RAM + palette, render every active sprite.
usage: python sprites.py rom.bin out_prefix [seconds_before] [presses]   (writes <prefix>_sheet.png and prints each sprite's ROM word address)"""
import ctypes, sys, numpy as np
from PIL import Image
DLL = r'tama-smart/core/smart_win_spr.dll'
d = ctypes.CDLL(DLL)
d.sm_init.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_double]; d.sm_run.argtypes = [ctypes.c_uint64]; d.sm_input.argtypes = [ctypes.c_uint]
d.sm_peek.argtypes = [ctypes.c_int]; d.sm_spram.restype = ctypes.c_void_p; d.sm_palram.restype = ctypes.c_void_p

def start(rom):
    d.sm_init(rom.encode(), None, 48e6)
    global now; now = 0.0
now = 0.0
def step(sec):
    global now
    end = now + sec
    while now < end: now = min(end, now + 0.015); d.sm_run(int(now * 48e6))
def press(mask=16, hold=0.8, wait=2.5):
    d.sm_input(mask); step(hold); d.sm_input(0); step(wait)

def V(a): return d.sm_peek(a) & 0xffff
def spram(): return np.ctypeslib.as_array((ctypes.c_uint16 * 0x800).from_address(d.sm_spram()))
def palram(): return np.ctypeslib.as_array((ctypes.c_uint16 * 1024).from_address(d.sm_palram()))

def pix565(v):                       # the PPU's 15-bit colour (bit15 = transparent)
    r = (v >> 10) & 31; g = (v >> 5) & 31; b = v & 31
    return (r * 255 // 31, g * 255 // 31, b * 255 // 31)

def decode(rom, base, tile, w, h, nc_bpp, wpt):
    """one sprite's indices (h x w) from the ROM word array"""
    bpr = nc_bpp * w // 16
    out = np.zeros((h, w), np.uint16)
    for row in range(h):
        m = base + wpt * tile + bpr * row
        bits = 0; nb = 0
        for x in range(w):
            bits <<= nc_bpp
            if nb < nc_bpp:
                b = int(rom[m & 0x7ffffff]); m += 1; b = ((b << 8) | (b >> 8)) & 0xffff
                bits |= b << (nc_bpp - nb); nb += 16
            nb -= nc_bpp
            out[row, x] = bits >> 16; bits &= 0xffff
    return out

def active_sprites(rom):
    sp = spram(); pal = palram()
    lsb, msb = V(0x7022), V(0x702d)
    base = (((msb & 0x7ff) << 16) | lsb) if V(0x707f) & 0x40 else lsb * 0x40
    n = ((V(0x7042) & 0xff00) >> 8) or 256
    res = []
    for i in range(n):
        tile, x, y, attr = int(sp[4 * i]), int(sp[4 * i + 1]), int(sp[4 * i + 2]), int(sp[4 * i + 3])
        if not tile: continue
        ext = int(sp[i + 0x400])
        w = 8 << ((attr & 0x30) >> 4); h = 8 << ((attr & 0xc0) >> 6); nc = ((attr & 3) + 1) << 1
        t = tile | ((ext & 0xff) << 16)
        direct = bool(V(0x7042) & 0x10)
        wpt = 8 if direct else (nc * w // 16) * h
        if not direct: t &= 0xffff
        po = (attr & 0x0f00) >> 4
        if V(0x703a) & 1: po |= 0x100
        if attr & 0x8000: po |= 0x200
        po = (po >> nc) << nc
        addr = base + wpt * t
        res.append(dict(i=i, tile=t, x=x, y=y, attr=attr, w=w, h=h, nc=nc, wpt=wpt, po=po, addr=addr, fx=bool(attr & 4), fy=bool(attr & 8)))
    return res, base

def render(rom, s, pal):
    idx = decode(rom, 0, 0, 1, 1, 2, 1) if False else None
    return None

if __name__ == '__main__':
    rom_path = sys.argv[1]; prefix = sys.argv[2]
    start(rom_path); step(float(sys.argv[3]) if len(sys.argv) > 3 else 26)
    for _ in range(int(sys.argv[4]) if len(sys.argv) > 4 else 1): press()
    rom = np.fromfile(rom_path, dtype='<u2')
    sl, base = active_sprites(rom); pal = palram()
    print('gfx base word addr %x, %d sprites' % (base, len(sl)))
    tiles = []
    for s in sl:
        idx = decode(rom, base, s['tile'] if s['wpt'] != 8 else s['tile'], s['w'], s['h'], s['nc'], s['wpt'])
        img = np.zeros((s['h'], s['w'], 4), np.uint8)
        for yy in range(s['h']):
            for xx in range(s['w']):
                v = int(pal[(s['po'] + int(idx[yy, xx])) & 0x3ff])
                if not (v & 0x8000): img[yy, xx, :3] = pix565(v); img[yy, xx, 3] = 255
        tiles.append(Image.fromarray(img, 'RGBA'))
        print('sprite %3d tile %6x addr %7x %dx%d %dbpp pal %3x at (%d,%d)' % (s['i'], s['tile'], s['addr'], s['w'], s['h'], s['nc'], s['po'], s['x'] if s['x'] < 0x8000 else s['x'] - 65536, s['y'] if s['y'] < 0x8000 else s['y'] - 65536))
    cols = 8; cw = max([t.width for t in tiles] + [8]) + 4; chh = max([t.height for t in tiles] + [8]) + 4
    rows = (len(tiles) + cols - 1) // cols
    sheet = Image.new('RGB', (cols * cw, max(1, rows) * chh), (200, 0, 200))
    for k, t in enumerate(tiles): sheet.paste(t, ((k % cols) * cw + 2, (k // cols) * chh + 2), t)
    sheet = sheet.resize((sheet.width * 2, sheet.height * 2), Image.NEAREST); sheet.save(prefix + '_sheet.png'); print('saved', prefix + '_sheet.png')
