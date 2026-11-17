"""Makes pix_yuv_tab.h: the tables for the scaler's colour conversion without float emulation.

The model (pixhw.yuv_to_rgb565) is numpy float32: r = clip(y + 1.402 cr), g = clip(y - 0.344 cb - 0.714 cr), b = clip(y + 1.772 cb),
each truncated, then 5/6/5 bits. With y a whole number, red and blue are exactly clip(y + floor(k * c)) for every y and c (checked
here over all of them). Green is clip(y + floor(-a(cb) - c(cr))) except for a few (cb, cr) pairs whose sum lies so close to a whole
number that float32's rounding decides, differently for different y: those pairs get a table of their own, green for every y.
Everything is checked here against the float32 arithmetic for all 2^24 inputs before the header is written.
usage: gen_yuv.py OUT.h"""
import sys
import numpy as np

f = np.float32
c = np.arange(-128, 128, dtype=np.float32)
y = np.arange(256, dtype=np.float32)
TR = f(1.402) * c; TA = f(0.344) * c; TC = f(0.714) * c; TB = f(1.772) * c


def clipi(v): return np.clip(v, 0, 255).astype(np.int64)


FR = np.floor(TR.astype(np.float64)).astype(np.int64)
FB = np.floor(TB.astype(np.float64)).astype(np.int64)
yi = np.arange(256, dtype=np.int64)
assert (clipi(y[:, None] + TR[None, :]) == np.clip(yi[:, None] + FR[None, :], 0, 255)).all()
assert (clipi(y[:, None] + TB[None, :]) == np.clip(yi[:, None] + FB[None, :], 0, 255)).all()

# green: the reference, [y, cb, cr]
ref = clipi((y[:, None] - TA[None, :])[:, :, None] - TC[None, None, :])
GA = np.round(-TA.astype(np.float64) * 65536).astype(np.int64)
GC = np.round(-TC.astype(np.float64) * 65536).astype(np.int64)
off = (GA[:, None] + GC[None, :]) >> 16                         # [cb, cr]
cand = np.clip(yi[:, None, None] + off[None, :, :], 0, 255)
pairs = sorted(set(map(tuple, np.argwhere(ref != cand)[:, 1:].tolist())))
print('green: %d of %d inputs differ from the plain sum, in %d (cb, cr) pairs' % ((ref != cand).sum(), ref.size, len(pairs)))
assert len(pairs) < 256
keys = [cb << 8 | cr for cb, cr in pairs]                         # sorted, the bytes as they come from the camera (not less 128)
GS = np.stack([ref[:, cb, cr] for cb, cr in pairs]).astype(np.int64)        # [pair, y]
has = np.zeros(256, dtype=np.int64)
for cb, cr in pairs: has[cb] = 1

# the whole conversion as the C code will do it, against the float32 model's 5/6/5 result
full = cand.copy()
for i, (cb, cr) in enumerate(pairs): full[:, cb, cr] = GS[i]
assert (full == ref).all()
assert off.min() + 256 >= 0 and off.max() + 255 + 256 < 768 and FR.min() + 256 >= 0 and FB.min() + 256 >= 0 and FB.max() + 255 + 256 < 768
print('offsets: red %d..%d, green %d..%d, blue %d..%d' % (FR.min(), FR.max(), off.min(), off.max(), FB.min(), FB.max()))


def arr(kind, name, vals, per=16, fmt='%d'):
    out = ['static const %s %s[%d] = {' % (kind, name, len(vals))]
    for i in range(0, len(vals), per): out.append('    ' + ', '.join(fmt % int(v) for v in vals[i:i + per]) + ',')
    out.append('};')
    return '\n'.join(out)


clip = np.clip(np.arange(768) - 256, 0, 255)
h = ['// Made by gen_yuv.py (see there): the scaler\'s colour conversion, float32 arithmetic as tables. Do not edit.',
     '// Index of the first four: the camera\'s byte (cb or cr, not less 128). Red = YUV_CR[y + YUV_FR[cr] + 256], blue = YUV_CB[y + YUV_FB[cb] + 256],',
     '// green = YUV_CG[y + ((YUV_GA[cb] + YUV_GC[cr]) >> 16) + 256], except for the pairs in YUV_KEYS (cb << 8 | cr, sorted; YUV_HAS[cb] says',
     '// whether cb has any): there green is YUV_GS[pair][y], 8 bits.',
     '#define YUV_PAIRS %d' % len(pairs),
     arr('int16_t', 'YUV_FR', FR), arr('int16_t', 'YUV_FB', FB), arr('int32_t', 'YUV_GA', GA, 8), arr('int32_t', 'YUV_GC', GC, 8),
     arr('uint8_t', 'YUV_HAS', has, 32), arr('uint16_t', 'YUV_KEYS', keys, 12, '0x%04x'),
     'static const uint8_t YUV_GS[%d][256] = {' % len(pairs)]
for row in GS: h.append('    {' + ', '.join('%d' % v for v in row) + '},')
h.append('};')
h += [arr('uint16_t', 'YUV_CR', (clip >> 3) << 11, 12, '0x%04x'), arr('uint16_t', 'YUV_CG', (clip >> 2) << 5, 12, '0x%04x'), arr('uint16_t', 'YUV_CB', clip >> 3, 12, '0x%04x')]
open(sys.argv[1], 'w', newline='').write('\r\n'.join('\r\n'.join(x.split('\n')) for x in h) + '\r\n')
print('written', sys.argv[1])
