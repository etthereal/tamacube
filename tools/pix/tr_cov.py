"""Coverage for the translator (tr_gen.py): how often each instruction address is interpreted, and the jumps between
instructions that do not follow each other, while the C machine plays. Needs a coverage build of the machine:

    cd pc_core
    python -m ziglang cc -O2 -shared -target x86_64-windows-gnu -DARM_TR -DARM_TR_COV -o pixtrcov_win.dll pix_cpu.c pix_machine.c pix_hw.c pix_ppu.c pix_audio.c pix_state.c pix_pchost.c

Usage:
    python tr_cov.py path full OUT.npz        ccheck's full path (67622 frames at 75), with scene windows
    python tr_cov.py path care OUT.npz        ccheck's care path
    python tr_cov.py blind HOURS SEED OUT.npz blind play after the full path's set-up (as the core's long-play test)
    python tr_cov.py merge OUT.npz IN.npz...  adds runs together
    python tr_cov.py report IN.npz...         how concentrated the cost is
Options: --dll PATH (default pc_core/pixtrcov_win.dll), --limit SECONDS (wall clock, default 1800), --no-natives.

The files hold addresses and counts only (no firmware bytes): `pc`/`n` (instruction address, times interpreted), `ef`/`et`/`en`
(jump from, to, times), and per scene window `w_<name>_pc`/`w_<name>_n` and `w_<name>_frames`."""
import sys, os, time, ctypes, random, argparse
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)


def load(path):
    import pixc
    d = pixc.load_dll(path)
    d.arm_trcov.argtypes = [ctypes.c_int]; d.arm_trcov.restype = ctypes.c_void_p
    return d


def grab(d):
    boot = np.ctypeslib.as_array((ctypes.c_uint64 * 0x8000).from_address(d.arm_trcov(0))).copy()
    main = np.ctypeslib.as_array((ctypes.c_uint64 * 0x80000).from_address(d.arm_trcov(1))).copy()
    pcs = np.concatenate([np.nonzero(boot)[0] * 2, 0x10000000 + np.nonzero(main)[0] * 2]).astype(np.uint32)
    ns = np.concatenate([boot[boot != 0], main[main != 0]]).astype(np.uint64)
    return pcs, ns


def grab_edges(d):
    n = 1 << 21
    raw = np.ctypeslib.as_array((ctypes.c_uint8 * (16 * n)).from_address(d.arm_trcov(3)))
    a = raw.view(np.uint32).reshape(n, 4)
    cnt = raw.view(np.uint64).reshape(n, 2)[:, 1]
    k = cnt != 0
    lost = ctypes.c_uint32.from_address(d.arm_trcov(5)).value
    cw = np.ctypeslib.as_array((ctypes.c_uint64 * (0xD000 // 256)).from_address(d.arm_trcov(6))).copy()
    return a[k, 0].copy(), a[k, 1].copy(), cnt[k].copy(), lost, cw


class Run:
    def __init__(self, a):
        import pixc, pixhw, ccheck
        self.ccheck = ccheck
        self.d = load(a.dll)
        self.m = pixc.PixC(seconds=ccheck.CLOCK, dll=self.d)
        self.m.camera(pixhw.yuyv(pixhw.test_picture()))
        if a.no_natives: self.d.pix_natives(0)
        self.d.arm_trcov_reset()
        self.fr = 0; self.t0 = time.time(); self.limit = a.limit
        self.windows = {}; self.open = {}; self.out = {}

    def window(self, name, a, b): self.windows[name] = (a, b)

    def frame(self):
        for n, (a, b) in self.windows.items():
            if self.fr == a: self.open[n] = grab(self.d)
        why = self.m.frame(); self.m.audio(); self.fr += 1
        for n, (a, b) in self.windows.items():
            if self.fr == b and n in self.open:
                p0, n0 = self.open.pop(n); p1, n1 = grab(self.d)
                c = dict(zip(p0.tolist(), n0.tolist()))
                diff = n1.astype(np.int64) - np.array([c.get(p, 0) for p in p1.tolist()], np.int64)
                k = diff > 0
                self.out['w_%s_pc' % n] = p1[k]; self.out['w_%s_n' % n] = diff[k].astype(np.uint64)
                self.out['w_%s_frames' % n] = np.array([b - a])
        return why == 0 and time.time() - self.t0 < self.limit

    def go(self, k):
        for _ in range(k):
            if not self.frame(): return False
        return True

    def press(self, key, wait):
        if key == 's': self.m.buttons(0, True)
        else: self.m.buttons(1 << 'abc'.index(key))
        ok = self.go(8); self.m.buttons(0)
        return ok and self.go(wait)

    def steps(self, steps):
        ok = self.go(self.ccheck.START)
        for s in steps:
            if not ok: break
            k, _, w = s.partition(':')
            ok = self.press(k, int(w or 40)) if k in 'abcs' else self.go(int(k))
        return ok

    def save(self, path):
        pcs, ns = grab(self.d)
        ef, et, en, lost, cw = grab_edges(self.d)
        np.savez_compressed(path, pc=pcs, n=ns, ef=ef, et=et, en=en, lost=np.array([lost]), codewrite=cw,
                            frames=np.array([self.fr]), **self.out)
        print('%s: %d frames in %.0f s, %d addresses, %.3g instructions, %d jumps (%d lost)' % (
            os.path.basename(path), self.fr, time.time() - self.t0, len(pcs), ns.sum(), len(ef), lost))


def blind(r, hours, seed):
    """The core's long-play test (agent_c t_long.py) without its pictures: sessions of blind presses, sleep, wake."""
    rnd = random.Random(seed)
    total = int(hours * 3600 * 75)                      # 75 frames a second (at 60: hours * 3600 * 60)
    ok = r.steps(r.ccheck.FULL.split()[:34])            # set-up and hatching (at 60, before the retiming: [:35])
    m = r.m
    while ok and r.fr < total:
        if not m.on:
            wait = rnd.randint(600, 20 * 3600)
            for _ in range(wait):
                if m.on or not ok: break
                ok = r.go(1)
            if ok and not m.on: ok = r.press('b', 60)
            continue
        for _ in range(rnd.randint(10, 80)):
            x = rnd.random()
            key = 'a' if x < 0.4 else 'b' if x < 0.8 else 'c'
            ok = r.press(key, rnd.choice((15, 25, 40, 60, 90, 150, 300)))
            if not ok or not m.on: break
        waited = 0
        while ok and m.on:
            ok = r.go(60); waited += 60
            if waited % 10800 == 0:
                for key in 'cccbba': ok = ok and r.press(key, 60)
    return ok


def merge(out, ins):
    tot = {}; edges = {}; frames = 0; extra = {}
    for f in ins:
        z = np.load(f)
        for p, n in zip(z['pc'].tolist(), z['n'].tolist()): tot[p] = tot.get(p, 0) + n
        for a, b, n in zip(z['ef'].tolist(), z['et'].tolist(), z['en'].tolist()): edges[(a, b)] = edges.get((a, b), 0) + n
        frames += int(z['frames'][0])
        for k in z.files:
            if k.startswith('w_'): extra[k] = z[k]
    p = np.array(sorted(tot), np.uint32); n = np.array([tot[x] for x in p.tolist()], np.uint64)
    e = sorted(edges)
    np.savez_compressed(out, pc=p, n=n, ef=np.array([x[0] for x in e], np.uint32), et=np.array([x[1] for x in e], np.uint32),
                        en=np.array([edges[x] for x in e], np.uint64), frames=np.array([frames]), **extra)
    print('%s: %d addresses, %.3g instructions, %d jumps' % (out, len(p), n.sum(), len(e)))


def concentration(pc, n, sizes=None):
    """Bytes of code (2 per halfword address counted; 4-byte instructions count their second halfword as never executed,
    so this counts each instruction's first halfword: a lower bound of 2 bytes an instruction, see tr_gen for real sizes)."""
    o = np.argsort(-n.astype(np.float64)); c = np.cumsum(n[o].astype(np.float64)); t = c[-1]
    res = []
    for q in (0.5, 0.8, 0.9, 0.95, 0.99, 0.999):
        k = int(np.searchsorted(c, q * t)) + 1
        sel = pc[o[:k]]
        b = int(sum(sizes.get(int(x), 2) for x in sel.tolist())) if sizes is not None else 2 * k
        res.append((q, k, b))
    return t, res


def report(files):
    sizes = None
    try:
        import tr_gen
        sizes = tr_gen.instr_sizes()
    except Exception as e:
        print('(instruction sizes not known: %s)' % e)
    for f in files:
        z = np.load(f)
        scenes = [('all', z['pc'], z['n'], int(z['frames'][0]))]
        for k in z.files:
            if k.startswith('w_') and k.endswith('_pc'):
                nm = k[2:-3]; scenes.append((nm, z[k], z['w_%s_n' % nm], int(z['w_%s_frames' % nm][0])))
        for nm, pc, n, fr in scenes:
            t, res = concentration(pc, n, sizes)
            print('%-28s %7d frames %10.0f a frame  ' % ('%s %s' % (os.path.basename(f), nm), fr, t / max(1, fr)) +
                  '  '.join('%g%%: %d B' % (100 * q, b) for q, k, b in res))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('mode'); ap.add_argument('args', nargs='*')
    ap.add_argument('--dll', default=os.path.join(HERE, 'pc_core', 'pixtrcov_win.dll'))
    ap.add_argument('--limit', type=float, default=1800)
    ap.add_argument('--no-natives', action='store_true')
    a = ap.parse_args()
    if a.mode == 'merge': merge(a.args[0], a.args[1:]); return
    if a.mode == 'report': report(a.args); return
    r = Run(a)
    if a.mode == 'path':
        import ccheck
        steps = (ccheck.CARE if a.args[0] == 'care' else ccheck.FULL).split()
        if a.args[0] == 'full':
            # at 75 (at 60: 0-240, 500-1886, 2280-2480, 13000-14000)
            r.window('startup', 0, 300); r.window('setup', ccheck.START, 1721); r.window('camera', 2214, 2464); r.window('room', 14870, 15870)
        else:
            pre = steps[:34]                                   # the full path's set-up and hatching, then the care actions (at 60: FULL[:36])
            f0 = ccheck.START + sum(8 + int(w or 40) if k in 'abcs' else int(k) for k, _, w in (x.partition(':') for x in pre))
            f1 = f0 + sum(8 + int(w or 40) if k in 'abcs' else int(k) for k, _, w in (x.partition(':') for x in steps[34:]))
            r.window('care', f0, f1)
        r.steps(steps); r.save(a.args[1])
    elif a.mode == 'blind':
        blind(r, float(a.args[0]), int(a.args[1])); r.save(a.args[2])


if __name__ == '__main__':
    main()
