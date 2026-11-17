"""Reads the Pix download codes of a catalogue (README "Download codes"): clean pictures of QR codes, no camera.

    python qr_catalog.py CATALOGUE_FOLDER [out.csv]     # the table of every qrcode/tc-GG-NN.png (default qr_catalog.csv)
    python qr_catalog.py --png picture.png               # one picture: its level, mask and payload

A small hand-written reader for clean pictures only: the module grid is sampled at fixed places (the code filling the
picture's pixels X0..X1, or found by its dark bounding box), then format information, unmasking, the codeword order,
de-interleaving and the data segments. Error correction is not done (the picture is clean); the format information is
matched to the nearest of the 32 valid words, and a code whose payload does not parse is reported as such.
The catalogue's pages (accessories.html etc.) give each code's name; they are read as text, nothing in them is run."""
import os, re, sys, csv, html
import numpy as np
from PIL import Image

# error correction per version 1..4: (total codewords, {level: [(blocks, data codewords a block)]})
EC = {1: (26, {'L': [(1, 19)], 'M': [(1, 16)], 'Q': [(1, 13)], 'H': [(1, 9)]}),
      2: (44, {'L': [(1, 34)], 'M': [(1, 28)], 'Q': [(1, 22)], 'H': [(1, 16)]}),
      3: (70, {'L': [(1, 55)], 'M': [(1, 44)], 'Q': [(2, 17)], 'H': [(2, 13)]}),
      4: (100, {'L': [(1, 80)], 'M': [(2, 32)], 'Q': [(2, 24)], 'H': [(4, 9)]})}
ALIGN = {1: [], 2: [6, 18], 3: [6, 22], 4: [6, 26]}
LEVELS = {1: 'L', 0: 'M', 3: 'Q', 2: 'H'}
ALNUM = '0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ $%*+-./:'


def _bch_format(d):
    v = d << 10
    for i in range(14, 9, -1):
        if v >> i & 1: v ^= 0x537 << (i - 10)
    return ((d << 10) | v) ^ 0x5412


FORMATS = {_bch_format(d): d for d in range(32)}


def grid(path, x0=100, x1=680, n=None):
    """The module matrix (True = dark) of a clean picture. x0..x1: where the code is; None = its dark bounding box."""
    g = np.asarray(Image.open(path).convert('L'), np.float32)
    if x0 is None:
        ys, xs = np.nonzero(g < 128)
        x0, x1 = xs.min(), xs.max() + 1; y0, y1 = ys.min(), ys.max() + 1
    else: y0, y1 = x0, x1
    if n is None:                                   # the finder's dark run is 7 modules
        row = g[y0 + 1] < 128
        run = 0
        while x0 + run < g.shape[1] and row[x0 + run]: run += 1
        n = int(round((x1 - x0) / (run / 7.0)))
    c = lambda a, b: (a + (np.arange(n) + 0.5) * (b - a) / n).astype(int)
    return g[np.ix_(c(y0, y1), c(x0, x1))] < 128


def function_mask(v):
    n = 17 + 4 * v
    f = np.zeros((n, n), bool)
    f[:9, :9] = f[:9, n - 8:] = f[n - 8:, :9] = True       # finders, separators, format information
    f[6, :] = f[:, 6] = True                                 # timing
    a = ALIGN[v]
    for y in a:
        for x in a:
            if (y < 9 and x < 9) or (y < 9 and x > n - 9) or (y > n - 9 and x < 9): continue
            f[y - 2:y + 3, x - 2:x + 3] = True
    return f


MASKS = [lambda y, x: (y + x) % 2 == 0, lambda y, x: y % 2 == 0, lambda y, x: x % 3 == 0, lambda y, x: (y + x) % 3 == 0,
         lambda y, x: (y // 2 + x // 3) % 2 == 0, lambda y, x: (y * x) % 2 + (y * x) % 3 == 0,
         lambda y, x: ((y * x) % 2 + (y * x) % 3) % 2 == 0, lambda y, x: ((y + x) % 2 + (y * x) % 3) % 2 == 0]


def read_grid(m):
    """-> dict(version, level, mask, format_ok, data codewords, segments, payload bytes)"""
    n = len(m); v = (n - 17) // 4
    if v not in EC or 17 + 4 * v != n: raise ValueError('size %d not handled' % n)
    bits = [int(m[8, x]) for x in (0, 1, 2, 3, 4, 5, 7, 8)] + [int(m[y, 8]) for y in (7, 5, 4, 3, 2, 1, 0)]
    word = 0
    for b in bits: word = word << 1 | b
    best = min(FORMATS, key=lambda f: bin(f ^ word).count('1'))
    d = FORMATS[best]; level = LEVELS[d >> 3]; mask = d & 7
    fm = function_mask(v)
    cw, cur, k = [], 0, 0
    x = n - 1; up = True
    while x > 0:
        if x == 6: x -= 1
        for i in range(n):
            y = n - 1 - i if up else i
            for xx in (x, x - 1):
                if fm[y, xx]: continue
                b = int(m[y, xx]) ^ int(MASKS[mask](y, xx))
                cur = cur << 1 | b; k += 1
                if k == 8: cw.append(cur); cur = k = 0
        x -= 2; up = not up
    total, lv = EC[v]
    blocks = [(nb, nd) for nb, nd in lv[level] for _ in range(nb)]
    nds = [nd for _, nd in blocks]
    data = [[] for _ in nds]
    i = 0
    for j in range(max(nds)):
        for b, nd in enumerate(nds):
            if j < nd: data[b].append(cw[i]); i += 1
    dcw = [c for blk in data for c in blk]
    segs, payload = segments(dcw, v)
    return dict(version=v, level=level, mask=mask, format_errors=bin(best ^ word).count('1'), codewords=dcw,
                segments=segs, payload=payload)


def segments(dcw, v):
    bits = ''.join('{:08b}'.format(c) for c in dcw)
    p = 0; segs = []; out = bytearray()
    def take(k):
        nonlocal p
        if p + k > len(bits): raise ValueError('ran out of bits')
        r = int(bits[p:p + k], 2); p += k; return r
    while p + 4 <= len(bits):
        mode = take(4)
        if mode == 0: break
        if mode == 4:                               # byte
            c = take(8 if v < 10 else 16); b = bytes(take(8) for _ in range(c)); segs.append(('byte', b)); out += b
        elif mode == 2:                             # alphanumeric
            c = take(9 if v < 10 else 11); s = ''
            for _ in range(c // 2): q = take(11); s += ALNUM[q // 45] + ALNUM[q % 45]
            if c % 2: s += ALNUM[take(6)]
            segs.append(('alnum', s)); out += s.encode()
        elif mode == 1:                             # numeric
            c = take(10 if v < 10 else 12); s = ''
            for _ in range(c // 3): s += '%03d' % take(10)
            if c % 3 == 2: s += '%02d' % take(7)
            elif c % 3 == 1: s += '%d' % take(4)
            segs.append(('numeric', s)); out += s.encode()
        elif mode == 7: segs.append(('eci', take(8)))
        else: raise ValueError('mode %d not handled' % mode)
    return segs, bytes(out)


_EXP = [0] * 512; _LOG = [0] * 256
_x = 1
for _i in range(255):
    _EXP[_i] = _x; _LOG[_x] = _i; _x <<= 1
    if _x & 256: _x ^= 0x11d
for _i in range(255, 512): _EXP[_i] = _EXP[_i - 255]


def _rs_ec(data, n):
    """n Reed-Solomon check codewords of data (GF(256), polynomial 0x11D, generator roots 2^0 .. 2^(n-1))."""
    g = [1]
    for i in range(n):
        h = [0] * (len(g) + 1)
        for j, c in enumerate(g):
            h[j] ^= c
            if c: h[j + 1] ^= _EXP[_LOG[c] + i]
        g = h
    r = list(data) + [0] * n
    for i in range(len(data)):
        c = r[i]
        if c:
            for j in range(1, len(g)):
                if g[j]: r[i + j] ^= _EXP[_LOG[c] + _LOG[g[j]]]
    return r[len(data):]


def encode(payload, mask, version=3, level='L'):
    """The module matrix of payload (bytes, one byte-mode segment) as a QR code of this version, level and mask: the
    same construction the catalogue's pictures follow (checked: re-encoding a catalogue payload with its mask gives its
    picture's matrix module for module)."""
    total, lv = EC[version]
    blocks = [nd for nb, nd in lv[level] for _ in range(nb)]
    cap = sum(blocks); nec = (total - cap) // len(blocks)
    bits = '0100' + '{:08b}'.format(len(payload)) + ''.join('{:08b}'.format(b) for b in payload)
    if len(bits) > cap * 8: raise ValueError('payload too long for version %d-%s' % (version, level))
    bits += '0' * min(4, cap * 8 - len(bits)); bits += '0' * (-len(bits) % 8)
    data = [int(bits[i:i + 8], 2) for i in range(0, len(bits), 8)]
    pad = [0xEC, 0x11]
    while len(data) < cap: data.append(pad[(len(data) - len(bits) // 8) % 2])
    dblocks, eblocks, i = [], [], 0
    for nd in blocks: dblocks.append(data[i:i + nd]); eblocks.append(_rs_ec(data[i:i + nd], nec)); i += nd
    cw = [b[j] for j in range(max(blocks)) for b in dblocks if j < len(b)] + [b[j] for j in range(nec) for b in eblocks]
    n = 17 + 4 * version
    m = np.zeros((n, n), bool)
    for oy, ox in ((0, 0), (0, n - 7), (n - 7, 0)):
        for y in range(7):
            for x in range(7):
                m[oy + y, ox + x] = max(abs(y - 3), abs(x - 3)) != 2
    for i in range(8, n - 8): m[6, i] = m[i, 6] = i % 2 == 0
    a = ALIGN[version]
    for cy in a:
        for cx in a:
            if (cy < 9 and cx < 9) or (cy < 9 and cx > n - 9) or (cy > n - 9 and cx < 9): continue
            for y in range(-2, 3):
                for x in range(-2, 3): m[cy + y, cx + x] = max(abs(y), abs(x)) != 1
    fm = function_mask(version)
    bitstream = ''.join('{:08b}'.format(c) for c in cw)
    k = 0; x = n - 1; up = True
    while x > 0:
        if x == 6: x -= 1
        for i in range(n):
            y = n - 1 - i if up else i
            for xx in (x, x - 1):
                if fm[y, xx]: continue
                b = bitstream[k] == '1' if k < len(bitstream) else False; k += 1
                m[y, xx] = b ^ bool(MASKS[mask](y, xx))
        x -= 2; up = not up
    lvbits = {v: k for k, v in LEVELS.items()}[level]
    f = _bch_format(lvbits << 3 | mask)
    fb = [(f >> (14 - i)) & 1 for i in range(15)]
    pos1 = [(8, 0), (8, 1), (8, 2), (8, 3), (8, 4), (8, 5), (8, 7), (8, 8), (7, 8), (5, 8), (4, 8), (3, 8), (2, 8), (1, 8), (0, 8)]
    pos2 = [(n - 1 - i, 8) for i in range(7)] + [(8, n - 8 + i) for i in range(8)]
    for (y, x), b in zip(pos1, fb): m[y, x] = b
    for (y, x), b in zip(pos2, fb): m[y, x] = b
    m[n - 8, 8] = True                                  # the dark module
    return m


SECRET_AT = {'pix_party.bin': 0x10082DD0, 'pix_v3.bin': 0x10078EB0}     # the 32-character string both ROMs hold


def secret(rom_path=None):
    """The string the game hashes with a payload's first 3 bytes, read from the ROM (Party 0x10082DD0, v3 0x10078EB0)."""
    rom_path = rom_path or os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'roms', 'pix_party.bin')
    d = open(rom_path, 'rb').read()
    a = SECRET_AT.get(os.path.basename(rom_path), 0x10082DD0) - 0x10000000 + 0x11000
    return d[a:d.index(b'\0', a)]


def plain(payload, sec):
    """The game's decryption (Party 0x1000D25C, v3 0x1000D312): bytes 3.. XOR the first 32 hex digits of
    SHA-256(bytes 0..2 + secret), repeating. Returns the payload with bytes 3.. decrypted."""
    import hashlib
    key = hashlib.sha256(payload[:3] + sec).hexdigest()[:32].encode()
    return payload[:3] + bytes(b ^ key[i % 32] for i, b in enumerate(payload[3:]))


def names(folder):
    """{(group, number): (page, name)} from the catalogue's pages (text only)."""
    out = {}
    for fn in sorted(os.listdir(folder)):
        if not fn.endswith('.html') or fn in ('index.html', 'idx.html'): continue
        t = open(os.path.join(folder, fn), encoding='utf-8', errors='replace').read()
        for g, nn, name in re.findall(r'href="qrcode/#tc-(\d+)-(\d+)">([^<]+)</a></td></tr>', t):
            out[(int(g), int(nn))] = (fn[:-5], html.unescape(name).strip())
    return out


def main(argv):
    if argv[:1] == ['--png']:
        r = read_grid(grid(argv[1], None, None))
        print('version %d, level %s, mask %d, format bits off by %d' % (r['version'], r['level'], r['mask'], r['format_errors']))
        print('segments', r['segments']); print('payload', r['payload']); return
    folder = argv[0]; out = argv[1] if len(argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), 'qr_catalog.csv')
    nm = names(folder); sec = secret()
    rows = []
    for fn in sorted(os.listdir(os.path.join(folder, 'qrcode'))):
        mt = re.match(r'tc-(\d+)-(\d+)\.png$', fn)
        if not mt: continue
        g, nn = int(mt.group(1)), int(mt.group(2))
        page, name = nm.get((g, nn), ('', ''))
        try:
            r = read_grid(grid(os.path.join(folder, 'qrcode', fn)))
            p = r['payload']; q = plain(p, sec)
            rows.append([g, nn, page, name, r['level'], r['mask'], len(p), p.hex(), q[:3].decode('latin-1'), q[3:6].decode('latin-1'),
                         q[6], q[7], q[8], '%04x' % (q[8] << 8 | q[7]), 'yes' if not any(q[9:]) else 'no', q[3:].hex()])
        except Exception as e:
            rows.append([g, nn, page, name, '', '', '', 'unread: %s' % e] + [''] * 8)
    with open(out, 'w', newline='') as f:
        w = csv.writer(f)
        w.writerow(['group', 'number', 'page', 'name', 'level', 'mask', 'bytes', 'payload_hex', 'salt', 'magic', 'type',
                    'item_number', 'item_group', 'item_id', 'rest_zero', 'decrypted_hex'])
        w.writerows(rows)
    print(len(rows), 'codes ->', out)


if __name__ == '__main__':
    main(sys.argv[1:])
