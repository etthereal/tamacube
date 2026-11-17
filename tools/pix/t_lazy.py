"""A picture begun after a frame and drawn late must be the picture drawn at once.

Two copies of the C machine run the same scripted path. A draws every frame's picture at once (pix_picture565). B begins
a picture every `every` frames (pix_picture_begin) and draws it `late` frames afterwards, or earlier when the machine has to
wait for it (what the board's second processor does, made deterministic). Each of B's pictures is compared with A's
picture of the frame it was begun after. Also compared: registers and cycles of the two machines, and the count of pages
a drawing read without its first step having noted them (must be 0).

usage: t_lazy.py <dll> <path full|care|photo|cook> [every=2] [late=2] [max_frames]
"""
import sys, os, shutil, ctypes, time
HERE = os.path.dirname(os.path.abspath(__file__))
PIX = HERE
sys.path.insert(0, PIX)
import pixc
from pixc import PixC

dll_path, path = sys.argv[1], sys.argv[2]
every = int(sys.argv[3]) if len(sys.argv) > 3 else 2
late = int(sys.argv[4]) if len(sys.argv) > 4 else 2
max_frames = int(sys.argv[5]) if len(sys.argv) > 5 else 10 ** 9
drop = os.environ.get('LAZY_DROP') == '1'

src = open(os.path.join(PIX, 'ccheck.py'), encoding='utf-8').read()
consts = {}
exec(src[src.index('CLOCK = '):src.index('class _UTC')], consts)        # CLOCK, START, FULL, CARE, PHOTO, COOK
steps = {'full': consts['FULL'], 'care': consts['CARE'], 'photo': consts['PHOTO'], 'cook': consts['COOK']}[path].split()

copies = []
for tag in 'ab':
    p = os.path.join(HERE, 'lazy_%s_%s_%d.dll' % (tag, path, os.getpid()))
    shutil.copyfile(dll_path, p); copies.append(p)
A = PixC(seconds=consts['CLOCK'], dll=pixc.load_dll(copies[0]))
B = PixC(seconds=consts['CLOCK'], dll=pixc.load_dll(copies[1]))
for m in (A, B):
    m.dll.pix_stat.restype = ctypes.c_uint64
    if drop: m.dll.pix_drop_cache_ram(1)
B.dll.pixpc_lazy_take.restype = ctypes.c_uint32
buf = (ctypes.c_uint16 * (128 * 128))()

st = dict(frame=0, begun=0, compared=0, bad=[], early=0, state_bad=[], stopped=None)
pending = None      # (frame begun after, A's picture of that frame)
t0 = time.time()


def take():
    global pending
    st['early'] = B.dll.pixpc_lazy_take(buf)
    st['compared'] += 1
    if bytes(buf) != pending[1]: st['bad'].append(pending[0])
    pending = None


def run(n):
    global pending
    for _ in range(n):
        if st['frame'] >= max_frames or st['stopped']: return
        wa, wb = A.frame(), B.frame()
        A.audio(); B.audio()
        st['frame'] += 1
        if wa or wb: st['stopped'] = 'core stopped at frame %d: %d %d' % (st['frame'], wa, wb); return
        pa = bytes(A.picture565())
        if pending and st['frame'] - pending[0] >= late: take()
        if pending is None and st['frame'] % every == 0:
            B.dll.pixpc_lazy_begin(); st['begun'] += 1
            pending = (st['frame'], pa)
        if st['frame'] % 500 == 0:
            ra, rb = A.regs(), B.regs()
            ca, cb = A.dll.pix_stat(0), B.dll.pix_stat(0)
            if ra != rb or ca != cb: st['state_bad'].append(st['frame'])


def buttons(down, shutter):
    A.buttons(down, shutter); B.buttons(down, shutter)


run(consts['START'])
for s in steps:
    k, _, w = s.partition(':')
    if k.startswith('T'):                   # ccheck's clock jump: both clocks k[1:] seconds on (the toy is off)
        for m in (A, B): m.dll.pix_set_clock(m.dll.pix_clock() + (int(k[1:]) << 22))
        continue
    if k in ('a', 'b', 'c', 's'):
        down, shut = (0, True) if k == 's' else (1 << 'abc'.index(k), False)
        buttons(down, shut); run(8); buttons(0, False); run(int(w or 40))
    else:
        run(int(k))
if pending: take()

names = pixc.STATS
miss_ix = len(names)        # the two new numbers come after the named ones
print('%s path%s, a picture begun every %d frames and drawn %d frames late: %d frames in %.0f s' % (path, ' (drop on)' if drop else '', every, late, st['frame'], time.time() - t0))
print('pictures begun %d, compared %d, different %d%s' % (st['begun'], st['compared'], len(st['bad']), (': first begun after frame %d' % st['bad'][0]) if st['bad'] else ''))
print('drawn early because the machine had to wait: %d (%.1f%%)' % (st['early'], 100.0 * st['early'] / max(st['begun'], 1)))
print('pages drawn from without a note (must be 0): %d; waits counted by the core: %d' % (B.dll.pix_stat(miss_ix), B.dll.pix_stat(miss_ix + 1)))
if os.environ.get('LAZY_WHY'): print('waits by cause: noted page %d (8 MB RAM %d, fast RAM %d, program RAM %d, other %d), new page %d, dropped %d, flash %d, unit memory by hardware path %d, at begin %d, other %d' % tuple([B.dll.pix_stat(100)] + [B.dll.pix_stat(110 + i) for i in range(4)] + [B.dll.pix_stat(100 + i) for i in (1, 2, 3, 4, 6, 7)]))
print('registers and cycles of the two machines: %s' % ('the same at every check' if not st['state_bad'] else 'DIFFERENT, first at frame %d' % st['state_bad'][0]))
if st['stopped']: print('stopped early:', st['stopped'])
del A, B
for p in copies:
    try: os.remove(p)
    except OSError: pass
