"""contact sheet of ROM words interpreted as 64x64 4bpp sprites, one every 1024 words from a start address (grayscale or a palette).
usage: python romgrid.py rom.bin start_word_hex count out.png [cols]"""
import sys, numpy as np
from PIL import Image
rom = np.fromfile(sys.argv[1], dtype='<u2'); start = int(sys.argv[2], 16); n = int(sys.argv[3]); out = sys.argv[4]; cols = int(sys.argv[5]) if len(sys.argv) > 5 else 16
def tile(addr):
    w = rom[addr:addr + 1024].astype(np.uint32)
    w = ((w << 8) | (w >> 8)) & 0xffff                      # byte-swapped words
    nib = np.stack([(w >> 12) & 15, (w >> 8) & 15, (w >> 4) & 15, w & 15], 1).reshape(64, 64)   # 16 words per row, 4 pixels per word
    return nib
sheet = Image.new('L', (cols * 66, ((n + cols - 1) // cols) * 66), 128)
for k in range(n):
    a = start + k * 1024
    if a + 1024 > len(rom): break
    t = tile(a).astype(np.uint8) * 17
    sheet.paste(Image.fromarray(t, 'L'), ((k % cols) * 66 + 1, (k // cols) * 66 + 1))
sheet.save(out); print(sheet.size)
