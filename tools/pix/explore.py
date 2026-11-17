"""Runs the Pix firmware on the PC core and reports where it is, what it waits for and which hardware registers it touched
that have no model yet. Usage: python explore.py [million instructions]"""
import sys, time, collections
from pixpc import Pix, STOP, backtrace
import pixhw

pix = Pix()
hw = pixhw.build(pix)
i2clog = []
for k, v in hw.items():
    if k.startswith('i2c'): v.log = i2clog
n = int(float(sys.argv[1]) * 1e6) if len(sys.argv) > 1 else 5000000
t = time.time()
why = pix.run(n)
dt = time.time() - t
print('ran %d instructions in %.2f s (%.1f million/s)' % (pix.dll.arm_cycles(), dt, pix.dll.arm_cycles() / dt / 1e6))
print('stopped:', pix.stop_text(why) if why else 'budget used up', '| asleep' if pix.reg(22) else '')
print(pix.where())
print('backtrace:', ' '.join('%x' % a for a in backtrace(pix)))
tr = pix.trace(4096)
runs = []
for a in tr:
    if runs and 0 <= a - runs[-1][1] <= 4: runs[-1][1] = a
    else: runs.append([a, a])
print('last runs:', ' '.join('%x-%x' % (a, b) if a != b else '%x' % a for a, b in runs[-40:]))
print(pix.dis(pix.dll.arm_fault_pc() if why else pix.pc, 6))
if not why:
    pix.io_trace = []; pix.note_all = True
    pix.run(20000)
    c = collections.Counter((k, a) for k, a, s, v, pc in pix.io_trace)
    print('registers touched in the next 20000 instructions:', ', '.join('%s %08x x%d' % (k, a, n) for (k, a), n in c.most_common(12)))
    pix.io_trace = None
print('i2c (last 30 of %d):' % len(i2clog), '; '.join('%s %s' % x for x in i2clog[-30:]))
p = hw['panel']
print('panel: %d commands, %d pixels, %d frames, window %d..%d x %d..%d, %s' % (len(p.cmds), p.pixels, p.frames, p.x0, p.x1, p.y0, p.y1, 'on' if p.on else 'off'))
print('  commands:', ' '.join('%02x(%s)' % (c, ','.join('%02x' % a for a in args)) for c, args in p.cmds[:60]))
if p.pixels:
    out = sys.argv[2] if len(sys.argv) > 2 else 'screen.png'
    p.image().save(out); print('  picture saved to', out)
print('registers without a model:')
for (addr, kind), (cnt, pc0, last) in sorted(pix.io_seen.items()):
    if (addr >> 12) not in pix.pages:
        print('  %08x %s x%-7d first at pc %08x, last value %08x' % (addr, kind, cnt, pc0, last))
