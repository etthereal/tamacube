"""A camera frame that the toy's code reader reads (README "Download codes"), from a picture of a QR code.

    python qr_picture.py code.png out.yuv [--module 3] [--at X Y] [--mask 0 | --keep] [--preview out.png]
    python qr_picture.py --payload HEX out.yuv [...]

code.png: a catalogue page picture (780 x 780, the code at pixels 100..680) or any clean picture of a QR code (the
code is found as the dark pixels' bounding box; the picture should hold nothing else dark). The module matrix is
sampled at each module's centre, its payload read (qr_catalog.read_grid) and encoded again with mask `--mask`
(default 0; `--keep` draws the picture's own modules instead), then drawn black on white at `--module` pixels a module
(default 3) centred on (X, Y) of the 320 x 240 frame (default the middle), as Y Cb Y Cr (pixhw.yuyv's byte order,
chroma 128): the 153,600 bytes PixC.camera / pix_set_camera take and the board's /pix_camera files hold.

Why mask 0 by default: the toy's reader (a port of ZXing's QR reader) never reads the catalogue's own picture of
"Strawberry earrings" (tc-48-40, mask 2: "Estimated bottom right corner out of bound.", in both ROMs); the same payload
with any other mask is read. With mask 0 all 240 catalogue codes were read and accepted in the C machine, Pix Party and v3.

What the reader needs (Pix Party, checked in the C machine): the whole code with its quiet zone inside the frame's
middle 192 x 192 (columns 64..255, rows 24..215: the window it reads), not mirrored, dark on light, and the dark and
light levels more than about 24 apart on 0..255 (its threshold comes from a 32-bucket histogram whose two peaks must be
more than 2 buckets apart). 2 to 6 pixels a module are read at the first look; at 3 the code shows whole inside the
camera view's corner marks, at 4 it fills the view."""
import os, sys
import numpy as np
from PIL import Image

W, H = 320, 240
WINDOW = (64, 24, 256, 216)             # the reader's 192 x 192 (x0, y0, x1, y1)


def modules(path):
    """The module matrix (True = dark) of a clean QR picture."""
    im = Image.open(path).convert('L')
    g = np.asarray(im, np.int32)
    if im.size == (780, 780) and (g[100:680, 100:680] < 128).any(): x0 = y0 = 100; x1 = y1 = 680
    else:
        ys, xs = np.nonzero(g < 128)
        if not len(xs): raise ValueError('no dark pixels')
        x0, x1, y0, y1 = xs.min(), xs.max() + 1, ys.min(), ys.max() + 1
    row = g[y0 + 1, x0:x1] < 128                    # the top finder's dark run is 7 modules wide
    run = int(np.argmin(row)) if not row.all() else len(row)
    n = int(round((x1 - x0) * 7.0 / run))
    if n < 21 or (n - 17) % 4: raise ValueError('found %d modules a side: not a QR code picture this reads' % n)
    cx = (x0 + (np.arange(n) + 0.5) * (x1 - x0) / n).astype(int)
    cy = (y0 + (np.arange(n) + 0.5) * (y1 - y0) / n).astype(int)
    return g[np.ix_(cy, cx)] < 128


def frame(mods, module=3, at=(W // 2, H // 2), dark=0, light=255):
    """The camera frame (bytes, Y Cb Y Cr) and its grey picture."""
    n = len(mods)
    big = np.where(np.kron(mods, np.ones((module, module), bool)), dark, light).astype(np.uint8)
    y = np.full((H, W), light, np.uint8)
    x0 = at[0] - n * module // 2; y0 = at[1] - n * module // 2
    if x0 < 0 or y0 < 0 or x0 + n * module > W or y0 + n * module > H: raise ValueError('the code does not fit the frame')
    y[y0:y0 + n * module, x0:x0 + n * module] = big
    q = 4 * module                                  # the quiet zone the reader needs, 4 modules
    if x0 - q < WINDOW[0] or y0 - q < WINDOW[1] or x0 + n * module + q > WINDOW[2] or y0 + n * module + q > WINDOW[3]:
        print('warning: the code and its quiet zone are not all inside the reader\'s window %s' % (WINDOW,), file=sys.stderr)
    out = np.full((H, W * 2), 128, np.uint8)
    out[:, 0::2] = y
    return out.tobytes(), y


def main(argv):
    if len(argv) < 2: print(__doc__); return 1
    payload = None
    if argv[0] == '--payload': payload = bytes.fromhex(argv[1]); argv = argv[1:]
    src, dst = argv[0], argv[1]
    module, at, preview, mask, keep = 3, (W // 2, H // 2), None, 0, False
    i = 2
    while i < len(argv):
        if argv[i] == '--module': module = int(argv[i + 1]); i += 2
        elif argv[i] == '--at': at = (int(argv[i + 1]), int(argv[i + 2])); i += 3
        elif argv[i] == '--preview': preview = argv[i + 1]; i += 2
        elif argv[i] == '--mask': mask = int(argv[i + 1]); i += 2
        elif argv[i] == '--keep': keep = True; i += 1
        else: raise SystemExit('unknown option ' + argv[i])
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import qr_catalog
    if payload is None:
        mods = modules(src)
        if not keep:
            r = qr_catalog.read_grid(mods)
            payload = r['payload']
            mods = qr_catalog.encode(payload, mask, r['version'], r['level'])
    else:
        mods = qr_catalog.encode(payload, mask, 3 if len(payload) <= 53 else 4, 'L')
    data, y = frame(mods, module, at)
    open(dst, 'wb').write(data)
    if preview: Image.fromarray(y).save(preview)
    print('%s: %d bytes, %d pixels a module at %s, %s; payload %s' % (dst, len(data), module, at,
          'the picture\'s own modules' if keep else 'mask %d' % mask, payload.hex() if payload else '?'))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
