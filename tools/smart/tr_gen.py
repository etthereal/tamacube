"""Ahead-of-time translator: Tamagotchi Smart firmware (u'nSP) -> C, driven by execution coverage.
Reads the ROM and a coverage file (numpy: instruction address -> execution count, from the interpreter built with -DUNSP_COV), and writes smart_tr_gen.inc:
translated functions (one per connected group of executed instructions), the entry table the interpreter uses to jump into them, and a hash of a few ROM words as a sanity check.
Everything the translator does not take (uncovered code, instructions that touch the pc register, indirect jumps, reti, the host-replaced (HLE) addresses) exits back to the interpreter, which carries on from there.
usage: python tr_gen.py rom.bin coverage.npy out.inc [--hot-instr N] [--min-count N]"""
import sys, struct, argparse, collections
import numpy as np

ap = argparse.ArgumentParser()
ap.add_argument('rom'); ap.add_argument('cov'); ap.add_argument('out')
ap.add_argument('--hot-instr', type=int, default=0, help='instructions (by execution weight) whose functions go to IRAM (TR_HOT)')
ap.add_argument('--min-count', type=int, default=1)
ap.add_argument('--chunk', type=int, default=6000, help='instructions per generated .c file')
ap.add_argument('--exclude', default='')
ap.add_argument('--hot-nodes', type=int, default=0, help='translate only this many instructions (the heaviest by weight); the rest runs in the interpreter')
ap.add_argument('--weights', default='', help='comma separated npy files with per-address importance (float; default: the coverage counts): decides which functions go to IRAM')
args = ap.parse_args()

rom = open(args.rom, 'rb').read()
W = struct.unpack('<%dH' % (len(rom) // 2), rom)
NW = len(W)
cov = np.load(args.cov)
WGT = None
if args.weights:
    WGT = sum((lambda x: x / max(1e-9, x.sum()))(np.load(f).astype(np.float64)) for f in args.weights.split(','))
BASE = 0x9000
EXCL = {0x091496, 0x09224f, 0x092436, 0x092470, 0x08b5af, 0x077969, 0x07798b, 0x077cab, 0x091a32, 0x08ae9f, 0x08aeb7, 0x091892, 0x06010f, 0x078261, 0x07818b, 0x0451c9}   # the idle_hook (HLE) addresses of smart_lib.c
if args.exclude: EXCL |= {int(x, 16) for x in args.exclude.split(',')}

def word(a):
    i = a - BASE
    return W[i] if 0 <= i < NW else 0xffff

U_N, U_Z, U_S, U_C = 1, 2, 4, 8
COND_USE = {0: U_C, 1: U_C, 2: U_S, 3: U_S, 4: U_Z, 5: U_Z, 6: U_N, 7: U_N, 8: U_Z | U_C, 9: U_Z | U_C, 10: U_Z | U_S, 11: U_Z | U_S, 12: U_N | U_S, 13: U_N | U_S, 14: 0}
COND_C = {  # C expression on a local "sr"
    0: '!(sr & 0x40)', 1: '(sr & 0x40)', 2: '!(sr & 0x80)', 3: '(sr & 0x80)', 4: '!(sr & 0x100)', 5: '(sr & 0x100)', 6: '!(sr & 0x200)', 7: '(sr & 0x200)',
    8: '((sr & 0x140) != 0x40)', 9: '((sr & 0x140) == 0x40)', 10: '(sr & 0x180)', 11: '!(sr & 0x180)',
    12: '(((sr & 0x200) >> 9) == ((sr & 0x80) >> 7))', 13: '(((sr & 0x200) >> 9) != ((sr & 0x80) >> 7))', 14: '1'}
def alu_def(op0): return {0: 15, 1: 15, 2: 15, 3: 15, 4: 15, 6: 3, 8: 3, 9: 3, 10: 3, 11: 3, 12: 3}.get(op0, 0)
def alu_use(op0): return U_C if op0 in (1, 3) else 0
IRQ_OPS = set()
for hi in (0xf1, 0xf3, 0xf5, 0xf7, 0xf9, 0xfb, 0xfd, 0xff):
    for lo in (0x40, 0x41, 0x42, 0x43, 0x48, 0x49, 0x4c, 0x4e, 0x4d, 0x4f): IRQ_OPS.add((hi << 8) | lo)
G5_PLAIN = set()
for hi in (0xf1, 0xf3, 0xf5, 0xf7, 0xf9, 0xfb, 0xfd, 0xff):
    for lo in (0x46, 0x47, 0x4a, 0x4b, 0x44, 0x45): G5_PLAIN.add((hi << 8) | lo)

class Node:
    __slots__ = ('a', 'op', 'e0', 'e1', 'len', 'cls', 'target', 'cond', 'use', 'defm', 'ok', 'why', 'ret_sr')
def decode(a):
    n = Node(); n.a = a; n.op = op = word(a); n.e0 = n.e1 = 0; n.len = 1; n.cls = 'plain'; n.target = None; n.cond = None; n.use = 0; n.defm = 0; n.ok = True; n.why = ''; n.ret_sr = False
    op0 = op >> 12; opa = (op >> 9) & 7; op1 = (op >> 6) & 7; opn = (op >> 3) & 7; opb = op & 7
    def stub(why): n.ok = False; n.why = why; n.cls = 'stub'
    if op0 == 0xf:
        g = (op & 0x01c0) >> 6
        def mul_check():
            if opa == 7 or opb == 7: stub('mul r7')
        if g == 0:
            if (op & 0xffc0) == 0xfe00: pass
            elif (op & 0xf1f8) == 0xf020:
                if opb == 7: stub('ds->r7')
            elif (op & 0xf1f8) == 0xf028:
                if opb == 7: stub('r7->ds')
            elif (op & 0xf1f8) == 0xf030:
                if opb == 7: stub('fr->r7')
            elif (op & 0xf1f8) == 0xf038:
                if opb == 7: stub('r7->fr')
                else: n.cls = 'irqop'
            else: mul_check()
        elif g == 1:
            if (op & 0xf3c0) == 0xf040:
                n.cls = 'call'; n.len = 2; n.e0 = word(a + 1); n.target = (((op & 0x3f) << 16) | n.e0) & 0x3fffff; n.use = 15
            elif (op & 0xf3c0) == 0xf240:
                n.len = 2; n.e0 = word(a + 1); n.defm = U_Z
        elif g == 2:
            if (op & 0xffc0) == 0xfe80:
                n.cls = 'goto'; n.len = 2; n.e0 = word(a + 1); n.target = (((op & 0x3f) << 16) | n.e0) & 0x3fffff
            else: mul_check()
        elif g == 3:
            if (op & 0xffc0) == 0xfec0: stub('goto mr')
            else: mul_check()
        elif g == 4:
            if (op & 0xf1f8) == 0xf108: mul_check()
        elif g == 5:
            if op in IRQ_OPS: n.cls = 'irqop'
            elif op in G5_PLAIN: pass
            else:
                low = op & 0x7f
                if (low & 0x70) in (0x60, 0x70) and (low & 7) == 1: stub('call mr')
        elif g == 6:
            if op == 0xff80:
                x = word(a + 1); n.e0 = x; n.len = 2
                sel = (x & 0x01f0) >> 4; aluop = (x & 0xf000) >> 12; rb = x & 0xf; ra = ((x & 0x0e00) >> 9) | ((x & 0x0100) >> 5)
                if sel in (0x04, 0x14, 0x06, 0x16, 0x07, 0x17): n.e1 = word(a + 2); n.len = 3
                if sel in (0x00, 0x10, 0x04, 0x14, 0x06, 0x16, 0x07, 0x17):
                    if ra == 7 or rb == 7: stub('ext r7')
                    if ra == 6 or rb == 6: n.use = 15
                elif sel == 0x02:
                    if rb == 7: stub('ext push r7')
                if n.ok:
                    if sel in (0x00, 0x10): n.defm = alu_def(aluop); n.use |= alu_use(aluop)
                    elif sel in (0x04, 0x14, 0x18, 0x19, 0x1a, 0x1b):
                        if aluop != 0xd: n.defm = alu_def(aluop); n.use |= alu_use(aluop)
                    elif sel in (0x06, 0x16, 0x07, 0x17, 0x0c, 0x0d, 0x0e, 0x0f, 0x1c, 0x1d, 0x1e, 0x1f): n.defm = alu_def(aluop); n.use |= alu_use(aluop)
                    elif sel in (0x08, 0x09, 0x0a, 0x0b):
                        if aluop != 7: n.defm = alu_def(aluop); n.use |= alu_use(aluop)
            else: mul_check()
        else: mul_check()
    elif op0 < 0xf and opa == 7 and op1 < 2:
        n.cls = 'jmp' if op0 == 14 else 'jcc'; n.cond = op0; n.use = COND_USE[op0]
        imm = op & 0x3f; n.target = (a + 1 + (imm if op1 == 0 else -imm)) & 0x3fffff
    elif op0 == 0xe:
        rd = opa; rs = opb
        if rd == 7 or rs == 7: stub('exxx r7')
        else:
            if (op & 0xf1c8) == 0xe000 or (op & 0xf1c0) in (0xe040, 0xe180, 0xe1c0) or (op & 0xf1c8) in (0xe100, 0xe140): n.defm = U_Z
    else:
        if op == 0x9a98: stub('reti')
        else:
            lower = (op1 << 4) | op0
            if lower == 0x2d:
                if opa == 7: stub('push r7')
                elif opa == 6 or (opa - opn + 1 <= 6 <= opa and opn > 0): n.use = 15     # pushes SR
            elif lower == 0x29:
                first, last = opa + 1, opa + opn
                if opn == 0: pass
                elif last > 7: stub('pop past pc')
                elif last == 7: n.cls = 'ret'; n.ret_sr = first <= 6
                elif first <= 6 <= last: stub('pop sr only')
            else:
                if opa == 7: stub('opa r7')
                elif op1 in (3, 4, 5, 6) and opb == 7: stub('opb r7')
                else:
                    if op1 == 4 and opn in (1, 2, 3): n.len = 2; n.e0 = word(a + 1)
                    n.defm = alu_def(op0); n.use = alu_use(op0)
                    if opa == 6 or (op1 in (3, 4, 5, 6) and opb == 6): n.use = 15
                    if opa == 6 and op0 not in (4, 0xc, 0xd): n.defm = 15
    if n.ok and (a & 0xffff) + n.len > 0x10000: stub('page wrap')
    if a in EXCL: stub('hle')
    return n

# ---- nodes
addrs = [int(a) for a in np.nonzero(cov)[0] if BASE <= a < BASE + NW and cov[a] >= args.min_count]
nodes = {a: decode(a) for a in addrs}
T = {a for a, n in nodes.items() if n.ok}
if args.hot_nodes and len(T) > args.hot_nodes:
    wsrc = WGT if WGT is not None else cov
    ranked = sorted(T, key=lambda a: -float(wsrc[a]))
    T = set(ranked[:args.hot_nodes])
stubs = collections.Counter(n.why for n in nodes.values() if not n.ok)
print('covered instructions %d, translatable %d; not translated: %s' % (len(nodes), len(T), dict(stubs)))

def falls(n): return n.cls in ('plain', 'irqop', 'jcc', 'call')
def nxt(n): return n.a + n.len
# ---- static edges / entries
entries = set(); has_pred = set()
for a in T:
    n = nodes[a]
    if falls(n) and nxt(n) in T: has_pred.add(nxt(n))
    if n.target is not None and n.target in T: has_pred.add(n.target); entries.add(n.target)
    if n.cls == 'call': entries.add(nxt(n))                    # where the interpreter / the callee's return lands
    if n.cls == 'irqop': entries.add(nxt(n))
for a, n in nodes.items():
    if a not in T and nxt(n) in T: entries.add(nxt(n))       # the interpreter runs the instruction, carry on here
for a in T:
    if a not in has_pred: entries.add(a)                  # reached by something dynamic (indirect jump / call, interrupt)
VEC = [W[0xfff0 - BASE + k] for k in range(5, 16)]
for t in VEC:
    if t in T: entries.add(t)
entries &= T
# ---- components
parent = {a: a for a in T}
def find(x):
    while parent[x] != x: parent[x] = parent[parent[x]]; x = parent[x]
    return x
def union(x, y):
    x, y = find(x), find(y)
    if x != y: parent[x] = y
for a in T:
    n = nodes[a]
    if falls(n) and n.cls != 'call' and nxt(n) in T: union(a, nxt(n))
    elif n.cls == 'call' and nxt(n) in T: union(a, nxt(n))        # the code after a call is part of this function
    if n.cls in ('jcc', 'jmp', 'goto') and n.target in T: union(a, n.target)
comps = collections.defaultdict(list)
for a in T: comps[find(a)].append(a)
comps = [sorted(v) for v in comps.values()]
weight = lambda c: (sum(float(WGT[a]) for a in c) if WGT is not None else sum(int(cov[a]) for a in c))
comps.sort(key=lambda c: -weight(c))
print('functions: %d, largest %d instructions, total weight %d' % (len(comps), max(len(c) for c in comps), sum(weight(c) for c in comps)))
comp_of = {}; ei_of = {}
for ci, c in enumerate(comps):
    k = 0
    for a in c:
        comp_of[a] = ci
        if a in entries: ei_of[a] = k; k += 1
# ---- liveness of the four flags
live_in = {a: 15 for a in T}
succs = {}
for a in T:
    n = nodes[a]; s = []; ext = 0
    if n.cls in ('plain', 'irqop'):
        if nxt(n) in T: s.append(nxt(n))
        else: ext = 15
        if n.cls == 'irqop': ext = 15
    elif n.cls == 'jcc':
        if nxt(n) in T: s.append(nxt(n))
        else: ext = 15
        if n.target in T: s.append(n.target)
        else: ext = 15
        if n.target in T and n.target <= a: ext = 15
    elif n.cls in ('jmp', 'goto'):
        if n.target in T: s.append(n.target)
        else: ext = 15
        if n.target in T and n.target <= a: ext = 15
    elif n.cls == 'call':
        if nxt(n) in T: s.append(nxt(n))
        else: ext = 15
    elif n.cls == 'ret':
        ext = 0 if n.ret_sr else 15
    succs[a] = (s, ext)
preds = collections.defaultdict(list)
for a, (s, e) in succs.items():
    for t in s: preds[t].append(a)
work = collections.deque(T)
inq = set(T)
def calc(a):
    n = nodes[a]; s, e = succs[a]
    lo = e
    for t in s: lo |= live_in[t]
    return (lo & ~n.defm) | n.use, lo
# initial: iterate to fixpoint starting from "all live" is conservative-correct but never shrinks; start from 0 (least fixpoint)
live_in = {a: 0 for a in T}
while work:
    a = work.popleft(); inq.discard(a)
    li, lo = calc(a)
    if li != live_in[a]:
        live_in[a] = li
        for p in preds[a]:
            if p not in inq: inq.add(p); work.append(p)
live_out = {a: calc(a)[1] for a in T}

# ---- cycle cost of every instruction is a pure function of its opcode: the generator adds one block total per straight-line block instead of every handler adding its own
def cost(n):
    op = n.op; op0 = op >> 12; opa = (op >> 9) & 7; op1 = (op >> 6) & 7; opn = (op >> 3) & 7
    if n.cls in ('jcc', 'jmp'): return 0
    if n.cls == 'call': return 10
    if n.cls == 'goto': return 6
    if op0 == 0xf:
        g = (op & 0x01c0) >> 6; c = 1
        if g == 0:
            if (op & 0xffc0) == 0xfe00 or (op & 0xf1f8) in (0xf020, 0xf028, 0xf030, 0xf038): pass
            else: c += 12
        elif g == 2: c += 10 + 6 * (opn or 16)
        elif g == 3: c += 10 + 6 * (opn + 8)
        elif g == 4:
            if (op & 0xf1f8) == 0xf108: c += 12
        elif g == 6:
            if op != 0xff80: c += 10 + 6 * (opn or 16)
        elif g == 7: c += 10 + 6 * (opn + 8)
        return c
    if op0 == 0xe:
        if (op & 0xf1c8) == 0xe000 or (op & 0xf1c0) in (0xe040, 0xe180, 0xe1c0) or (op & 0xf1c8) in (0xe100, 0xe140): return 0
        if (op & 0xf1f8) == 0xe008: return 12
        if (op & 0xf180) == 0xe080: return 10 + 6 * (((op >> 3) & 15) or 16)
        return 0
    lower = (op1 << 4) | op0
    if lower in (0x2d, 0x29): return 4 + 2 * opn
    if op1 == 0: return 6
    if op1 == 1: return 2
    if op1 == 3: return 6
    if op1 == 4: return {0: 3, 1: 4, 2: 7, 3: 7}.get(opn, 3)
    if op1 in (5, 6): return 3
    if op1 == 7: return 5
    return 0
# ---- emission
hot_ci = set(); budget = args.hot_instr
for ci in sorted(range(len(comps)), key=lambda i: -weight(comps[i]) / len(comps[i])):          # densest (most executions per instruction of code) first
    if budget <= 0: break
    if len(comps[ci]) > budget and budget < args.hot_instr: continue
    hot_ci.add(ci); budget -= len(comps[ci])
def lbl(a): return 'L%06x' % a
def uses_ext_regs(n):
    return n.op == 0xff80          # the extended group touches r8..r15
def setpc(t, here):
    return 'lpcv = 0x%06x; goto XEXIT;' % t
def srpage(t, here):
    return ' t.r[U_SR] = (t.r[U_SR] & ~0x3fu) | 0x%x;' % (t >> 16) if (t >> 16) != (here >> 16) else ''
out = []
out.append('/* generated by tools/tr_gen.py from %s: %d instructions in %d functions, %d entry points */' % (args.rom.replace('\\', '/').split('/')[-1], len(T), len(comps), len(entries)))
out.append('#include "smart_tr_head.h"')
head = ['typedef void (*TrFn)(UnspCore *c, unsigned ei);']
for ci in range(len(comps)): head.append('void tf_%d(UnspCore *c, unsigned ei);' % ci)
fn_src = []
ninstr = 0
for ci, comp in enumerate(comps):
    ents = [a for a in comp if a in entries]
    L = []
    L.append('%svoid tf_%d(UnspCore *c, unsigned ei)' % ('TR_HOT ' if ci in hot_ci else '', ci))
    L.append('{')
    L.append('    TrRegs t; uint32_t lpcv; TR_LOAD();')
    if len(ents) > 1:
        L.append('    static const void *const tt[] = { %s };' % ', '.join('&&%s' % lbl(a) for a in ents))
        L.append('    goto *tt[ei];')
    elif len(ents) == 1:
        pass
    else:
        L.append('    return;')
    for idx, a in enumerate(comp):
        n = nodes[a]; op = n.op; ninstr += 1
        if a in entries: L.append('%s:' % lbl(a))
        if idx == 0 or a in entries or not (falls(nodes[comp[idx - 1]]) and nodes[comp[idx - 1]].cls not in ('jcc', 'irqop', 'call') and nxt(nodes[comp[idx - 1]]) == a):
            k = idx; kc = 0; kn = 0
            while True:
                m = nodes[comp[k]]; kc += cost(m); kn += 1
                if m.cls in ('jcc', 'jmp', 'goto', 'ret', 'irqop', 'call'): break
                if k + 1 >= len(comp) or nxt(m) != comp[k + 1] or comp[k + 1] in entries: break
                k += 1
            L.append('    %sTR_COUNT(%d);' % ('c->cycles += %d; ' % kc if kc else '', kn))
        lv = live_out[a] & n.defm
        here = a
        nx = nxt(n)
        def tail_fall():
            # falling into the next instruction
            if nx in T:
                if idx + 1 < len(comp) and comp[idx + 1] == nx: return
                L.append('    goto %s;' % lbl(nx))
            else:
                L.append('    %s return;' % setpc(nx, here))
        if n.cls in ('plain', 'irqop', 'ret'):
            if (op >> 12) == 0xf:
                L.append('    t_fxxx(c, &t, 0x%04x, 0x%04x, 0x%04x, %d); ' % (op, n.e0, n.e1, lv))
            elif (op >> 12) == 0xe:
                L.append('    t_exxx(c, &t, 0x%04x, %d);' % (op, lv))
            else:
                L.append('    t_rem(c, &t, 0x%04x, 0x%04x, %d);' % (op, n.e0, lv))
            if n.cls == 'ret': L.append('    goto XRET;'); continue
            if n.cls == 'irqop':
                L.append('    if (c->sirq) { %s return; }' % setpc(nx, here))
            tail_fall()
        elif n.cls in ('jcc', 'jmp'):
            t = n.target; back = t <= a
            body = ['c->cycles += 4;']
            if t in T:
                if back: body.append('if (c->cycles >= c->limit) { %s return; }' % setpc(t, here))
                body.append(srpage(t, here).strip()); body.append('goto %s;' % lbl(t))
            else:
                body.append('%s return;' % setpc(t, here))
            body = ' '.join(x for x in body if x)
            if n.cls == 'jmp':
                L.append('    %s' % body)
            else:
                L.append('    { uint32_t sr = t.r[U_SR]; if (%s) { %s } }' % (COND_C[n.cond], body))
                L.append('    c->cycles += 2;')
                tail_fall()
        elif n.cls == 'goto':
            t = n.target; back = t <= a
            pass
            if t in T:
                if back: L.append('    if (c->cycles >= c->limit) { %s return; }' % setpc(t, here))
                L.append('    %s goto %s;' % (srpage(t, here).strip(), lbl(t)))
            else:
                L.append('    %s return;' % setpc(t, here))
        elif n.cls == 'call':
            t = n.target; ret = nx
            pass
            L.append('    t_push(c, &t, 0x%04x, U_SP); t_push(c, &t, t.r[U_SR], U_SP);' % (ret & 0xffff))
            if t in T:
                L.append('    TR_SAVE(); c->r[U_PC] = 0x%04x; c->r[U_SR] = (c->r[U_SR] & ~0x3fu) | 0x%x;' % (t & 0xffff, t >> 16))
                L.append('    tf_%d(c, %d); TR_LOAD();' % (comp_of[t], ei_of[t]))
                L.append('    if (__builtin_expect(((t.r[U_SR] & 0x3f) << 16 | (t.r[U_PC] & 0xffff)) != 0x%06x, 0)) return;' % ret)
                if ret in T:
                    if not (idx + 1 < len(comp) and comp[idx + 1] == ret): L.append('    goto %s;' % lbl(ret))
                else:
                    L.append('    return;')
            else:
                L.append('    %s return;' % setpc(t, here))
    L.append('XEXIT: TR_SAVE(); c->r[U_PC] = lpcv & 0xffff; c->r[U_SR] = (c->r[U_SR] & ~0x3fu) | (lpcv >> 16); return;')
    L.append('XRET: TR_SAVE(); return;')
    L.append('}')
    fn_src.append((len(comp), '\n'.join(L)))
# ---- the entry table (open addressing; the key 0xffffffff = empty)
ent_list = sorted(entries)
HB = 1
while (1 << HB) < len(ent_list) * 2: HB += 1
HSZ = 1 << HB
hk = [0xffffffff] * HSZ; hv = [0] * HSZ
for a in ent_list:
    h = ((a * 2654435761) & 0xffffffff) >> (32 - HB)
    while hk[h] != 0xffffffff: h = (h + 1) & (HSZ - 1)
    hk[h] = a; hv[h] = (comp_of[a] << 16) | ei_of[a]
out.append('static const TrFn tr_fns[%d] = { %s };' % (len(comps), ', '.join('tf_%d' % i for i in range(len(comps)))))
out.append('#define TR_HBITS %d\n#define TR_HSZ %d' % (HB, HSZ))
out.append('static const uint32_t tr_hkey[TR_HSZ] = {\n%s };' % ',\n'.join(', '.join('0x%x' % x for x in hk[i:i + 12]) for i in range(0, HSZ, 12)))
out.append('static const uint32_t tr_hval[TR_HSZ] = {\n%s };' % ',\n'.join(', '.join('0x%x' % x for x in hv[i:i + 12]) for i in range(0, HSZ, 12)))
out.append('#define TR_NENTRIES %d' % len(ent_list))
out.append('#define TR_MAXADDR 0x%x' % ((max(ent_list) | 7) + 9))
# a few ROM words as a sanity check: a handful of words from the translated code
import zlib
sample = sorted(T)[::max(1, len(T) // 61)][:61]
out.append('static const uint32_t tr_chk_addr[%d] = { %s };' % (len(sample), ', '.join('0x%x' % a for a in sample)))
out.append('static const uint16_t tr_chk_val[%d] = { %s };' % (len(sample), ', '.join('0x%04x' % word(a) for a in sample)))
out.append('#define TR_NCHK %d' % len(sample))
import os
outdir = os.path.dirname(os.path.abspath(args.out))
open(os.path.join(outdir, 'smart_tr_head.h'), 'w').write('\n'.join(head) + '\n')
chunks = []; cur = []; cn = 0
for n_, src in fn_src:
    cur.append(src); cn += n_
    if cn >= args.chunk: chunks.append(cur); cur = []; cn = 0
if cur: chunks.append(cur)
import glob
for f in glob.glob(os.path.join(outdir, 'smart_tr_[0-9]*.c')): os.remove(f)
for k, ch in enumerate(chunks):
    open(os.path.join(outdir, 'smart_tr_%d.c' % k), 'w').write('/* generated by tools/tr_gen.py */\n#include "smart_tr_chunk.h"\n' + '\n'.join(ch) + '\n')
open(os.path.join(outdir, 'smart_tr_chunks.txt'), 'w').write(' '.join('smart_tr_%d.c' % k for k in range(len(chunks))))
print('chunks', len(chunks))
open(args.out, 'w').write('\n'.join(out) + '\n')
# stats
hot_instr = sum(len(comps[i]) for i in hot_ci)
print('wrote %s: %d instructions, %d functions, %d entries (hash %d slots), hot instructions %d' % (args.out, ninstr, len(comps), len(ent_list), HSZ, hot_instr))
cw = sum(int(cov[a]) for a in T); tw = int(cov[BASE:BASE + NW].sum())
print('translated share of executed instructions: %.2f%%' % (100.0 * cw / max(1, int(cov.sum()))))
