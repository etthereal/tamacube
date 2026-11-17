"""Ahead-of-time translation of the Pix Party firmware's hot ARM (Thumb-2) code into C (README "Translation").

    python tr_gen.py COVERAGE.npz [more.npz ...] [--out pc_core] [--budget BYTES] [--cover 0.999] [--only 0x1234,...]

Reads the ROM (../../roms/pix_party.bin) and coverage recorded by tr_cov.py, picks the hottest routines and writes
    pc_core/pix_tr_gen_N.c   the translated routines (several files: the compiler copes better with moderate ones)
    pc_core/pix_tr_gen_tab.c the entry table, the filter the interpreter asks, the code checksums
These derive from Bandai's firmware: they are never committed (pc_core/.gitignore). Regenerate them at any time.

How the C works (pc_core/arm_tr_gen.h is the runtime it uses; arm_tr_run.h the side inside arm_core.c):
  * one C function per routine entry (a BL target, an interrupt vector, a jump target seen in the coverage), covering every
    instruction the coverage saw run that is reachable from it without a call: branches inside are gotos, ARM registers
    and flags are C locals, written back only at exits and around calls (only those that may have changed);
  * calls to translated routines are C calls; a routine returns to its C caller, which checks that the return address is
    the one the BL left (otherwise: exit to the interpreter);
  * checkpoints at the routine's entry, at loop heads and after calls: there the remaining cycles must cover the longest
    path to the next checkpoint, or the translated code stops there and the interpreter takes over (exactly the state it
    would have at that instruction); every checkpoint is also an entry the interpreter can come back in at;
  * memory goes through the interpreter's page cache; a miss calls the interpreter's slow path (hardware, page creation,
    flash, picture-skip notes), and when that leaves the interpreter something to look at (attn) the code stops right
    after that instruction;
  * anything it does not translate (system instructions, indirect jumps to unknown places, code the coverage never saw
    run, the idle points) is an exit: the interpreter runs from there.
"""
import sys, os, struct, argparse, re, zlib
from collections import defaultdict

HERE = os.path.dirname(os.path.abspath(__file__))
ROM_DEFAULT = os.path.join(HERE, '..', '..', 'roms', 'pix_party.bin')
ROM_ID = 0x58DBBBD0
BOOT = (0x1000, 0xDA74, 0x00000000)      # file start, file end, address
MAIN = (0x11000, 0x95774, 0x10000000)
STOP_AT = (0x6258, 0xC92, 0x9BA)         # the FreeRTOS idle loop and the guarded idle points (pix_machine.c): the interpreter's
DEPTH = 24                               # nested translated calls at most (C stack)

rom = None


def load_rom(path=ROM_DEFAULT):
    global rom
    rom = open(path, 'rb').read()
    # the idle points must be the machine's (pix_machine.c)
    src = open(os.path.join(HERE, 'pc_core', 'pix_machine.c'), encoding='utf-8').read()
    pts = {int(x, 16) for x in re.findall(r'0x([0-9A-Fa-f]+)', re.search(r'idle_points\[\] = \{([^}]*)\}', src).group(1))}
    pts.add(int(re.search(r'#define IDLE_LOOP 0x([0-9A-Fa-f]+)', src).group(1), 16))
    assert pts == set(STOP_AT), ('idle points changed in pix_machine.c', pts)


def foff(a):
    for f0, f1, base in (BOOT, MAIN):
        if base <= a < base + (f1 - f0): return a - base + f0
    return None


def in_code(a, n=2):
    o = foff(a)
    return o is not None and foff(a + n - 1) is not None


def h16(a): return struct.unpack_from('<H', rom, foff(a))[0]


def w32(a): return struct.unpack_from('<I', rom, foff(a))[0]


def u8(a): return rom[foff(a)]


def sx(v, bits): return v - (1 << bits) if v & (1 << (bits - 1)) else v


def instr_sizes():
    """size of the instruction at each address (decoded linearly from the coverage's own addresses)"""
    if rom is None: load_rom()

    class S(dict):
        def get(self, a, d=2):
            if not in_code(a): return d
            return 4 if (h16(a) >> 11) >= 0x1d else 2
    return S()


COND = ['fz', '!fz', 'fc', '!fc', 'fn', '!fn', 'fv', '!fv', '(fc & !fz)', '!(fc & !fz)', '(fn == fv)', '(fn != fv)',
        '(!fz & (fn == fv))', '!(!fz & (fn == fv))', '1', '1']


def cond_c(c): return COND[c]


def R(i): return 'r%d' % i


class Unsupported(Exception):
    pass


class Ins:
    """One instruction: flow is what happens to control afterwards. c is the C for it (given ix = its index in the block,
    for the cycle count a slow path needs)."""
    def __init__(self, a):
        self.a = a
        self.op = h16(a)
        self.size = 4 if (self.op >> 11) >= 0x1d else 2
        self.op2 = h16(a + 2) if self.size == 4 else 0
        self.next = a + self.size
        self.flow = 'seq'        # seq, b, bc, cbz, bl, ret (load or bx into pc: dynamic), jmp (pc written without interworking), tb, stop
        self.target = None
        self.cond = None
        self.mem = False         # touches memory (may leave attn)
        self.reads = set(); self.writes = set()     # registers 0..14 and 'n', 'z', 'c', 'v'
        self.lines = []          # C, with {IX} for the instruction's index in its block
        self.it = None           # (firstcond, mask) for IT
        self.why = None

    def __repr__(self): return '%08x %s' % (self.a, self.flow)


def decode(a, setf=True):
    """setf: 16-bit instructions set flags (False inside an IT block, as the interpreter's exec16(op, !it))"""
    i = Ins(a)
    try:
        if i.size == 2: dec16(i, setf)
        else: dec32(i)
    except Unsupported as e:
        i.flow = 'stop'; i.why = str(e) or 'unsupported'; i.lines = []
    return i


# ------------------------------------------------------------------ C pieces
def addc(i, d, a, b, cin, setf, both=False):
    """d = a + b + cin (cin: '0', '1' or 'fc'); flags as add_c. d None: flags only. a, b: C expressions"""
    if not setf:
        if d is not None:
            i.lines.append('%s = %s + %s%s;' % (d, a, b, '' if cin == '0' else ' + ' + cin))
        return
    i.writes |= {'n', 'z', 'c', 'v'}
    if cin == 'fc': i.reads.add('c')
    s = '{ uint32_t _a = %s, _b = %s, _ci = %s, _r = _a + _b + _ci; ' % (a, b, cin)
    if cin == '1': s += 'fc = _r <= _a; '
    elif cin == '0': s += 'fc = _r < _a; '
    else: s += 'fc = _ci ? _r <= _a : _r < _a; '
    s += 'fv = (~(_a ^ _b) & (_a ^ _r)) >> 31; fn = _r >> 31; fz = _r == 0; '
    if d is not None: s += '%s = _r; ' % d
    i.lines.append(s + '}')


def nz(i, x):
    i.writes |= {'n', 'z'}
    i.lines.append('{ uint32_t _x = %s; fn = _x >> 31; fz = _x == 0; }' % x)


def rd(i, r):
    """a register read: r15 reads as the instruction's address + 4"""
    if r == 15: return '0x%xu' % (i.a + 4)
    i.reads.add(r)
    return R(r)


def wr(i, r, expr):
    if r == 15: raise Unsupported('write to pc')
    i.writes.add(r)
    i.lines.append('%s = %s;' % (R(r), expr))


def shift_imm_c(i, v, typ, imm5, want_c):
    """(result expr, carry expr or None = unchanged) of shift_imm(v, typ, imm5); v is a C variable name"""
    if typ == 0:
        if imm5 == 0: return v, None
        return '(%s << %d)' % (v, imm5), '((%s >> %d) & 1)' % (v, 32 - imm5)
    if typ == 3:
        if imm5 == 0:      # RRX
            i.reads.add('c')
            return '((%s >> 1) | (fc << 31))' % v, '(%s & 1)' % v
        return '((%s >> %d) | (%s << %d))' % (v, imm5, v, 32 - imm5), '((%s >> %d) & 1)' % (v, imm5 - 1)
    amt = imm5 or 32
    if typ == 1:
        if amt < 32: return '(%s >> %d)' % (v, amt), '((%s >> %d) & 1)' % (v, amt - 1)
        return '0u', '(%s >> 31)' % v
    if amt < 32: return '(uint32_t)((int32_t)%s >> %d)' % (v, amt), '((%s >> %d) & 1)' % (v, amt - 1)
    return '(uint32_t)((int32_t)%s >> 31)' % v, '(%s >> 31)' % v


def ld(i, size, addr, signed=False):
    i.mem = True
    f = {4: 'TL32', 2: 'TL16', 1: 'TL8'}[size]
    e = '%s(%s)' % (f, addr)
    if signed: e = '(uint32_t)(int%d_t)%s' % (8 * size, e)
    return e


def st(i, size, addr, val):
    i.mem = True
    i.lines.append('%s(%s, %s);' % ({4: 'TS32', 2: 'TS16', 1: 'TS8'}[size], addr, val))


def lit32(i, addr):
    """a load from the code itself (pc-relative): folded when the word is in the translated code's checked ranges"""
    if in_code(addr, 4) and addr & 3 == 0: return '0x%08xu' % w32(addr)
    return None


def pushes(i, regs, base_expr, store, wb=None):
    """STM / PUSH: regs ascending at addresses base, base+4..., then wb (register, value expr)"""
    i.mem = True
    i.lines.append('{ uint32_t _ad = %s;' % base_expr)
    for k, r in enumerate(regs):
        i.lines.append('  TS32(_ad + %d, %s);' % (4 * k, rd(i, r)))
    i.lines.append('}')


# ------------------------------------------------------------------ 16-bit
def dec16(i, setf):
    op = i.op
    top = op >> 11
    if top in (0, 1, 2):
        rdn, rm = op & 7, (op >> 3) & 7
        res, c = shift_imm_c(i, '_v', top, (op >> 6) & 31, True)
        i.lines.append('{ uint32_t _v = %s;' % rd(i, rm))
        if setf:
            if c: i.lines.append('  fc = %s;' % c); i.writes.add('c')
            i.lines.append('  %s = %s; }' % (R(rdn), res)); i.writes.add(rdn)
            nz(i, R(rdn))
        else:
            i.lines.append('  %s = %s; }' % (R(rdn), res)); i.writes.add(rdn)
        return
    if top == 3:
        a = rd(i, (op >> 3) & 7)
        b = ('%du' % ((op >> 6) & 7)) if op & 0x400 else rd(i, (op >> 6) & 7)
        d = op & 7
        i.writes.add(d)
        if op & 0x200:
            if setf: addc(i, R(d), a, '~' + b if not b[0].isdigit() else '0x%xu' % (~int(b[:-1]) & 0xffffffff), '1', True)
            else: i.lines.append('%s = %s - %s;' % (R(d), a, b))
        else:
            addc(i, R(d), a, b, '0', setf)
        return
    if top == 4:
        d = (op >> 8) & 7
        wr(i, d, '0x%xu' % (op & 0xff))
        if setf: nz(i, R(d))
        return
    if top == 5:
        addc(i, None, rd(i, (op >> 8) & 7), '0x%xu' % (~(op & 0xff) & 0xffffffff), '1', True); return
    if top == 6:
        d = (op >> 8) & 7; i.writes.add(d)
        addc(i, R(d), rd(i, d), '0x%xu' % (op & 0xff), '0', setf); return
    if top == 7:
        d = (op >> 8) & 7; i.writes.add(d)
        if setf: addc(i, R(d), rd(i, d), '0x%xu' % (~(op & 0xff) & 0xffffffff), '1', True)
        else: i.lines.append('%s = %s - 0x%xu;' % (R(d), rd(i, d), op & 0xff))
        return
    if top == 8:
        if not (op & 0x400):
            d = op & 7; a = rd(i, d); b = rd(i, (op >> 3) & 7); sub = (op >> 6) & 15
            if sub == 5: i.writes.add(d); addc(i, R(d), a, b, 'fc', setf) if setf else i.lines.append('%s = %s + %s + fc;' % (R(d), a, b)); i.reads.add('c'); return
            if sub == 6: i.writes.add(d); addc(i, R(d), a, '~' + b, 'fc', setf) if setf else i.lines.append('%s = %s + ~%s + fc;' % (R(d), a, b)); i.reads.add('c'); return
            if sub == 8: nz(i, '%s & %s' % (a, b)); return
            if sub == 9: i.writes.add(d); addc(i, R(d), '~' + b, '0u', '1', setf) if setf else i.lines.append('%s = 0u - %s;' % (R(d), b)); return
            if sub == 10: addc(i, None, a, '~' + b, '1', True); return
            if sub == 11: addc(i, None, a, b, '0', True); return
            if sub in (2, 3, 4, 7):
                typ = {2: 0, 3: 1, 4: 2, 7: 3}[sub]
                i.lines.append('{ uint32_t _c = fc; uint32_t _r = tr_shift_c(%s, %d, %s & 0xff, &_c);' % (a, typ, b))
                i.reads.add('c')
                if setf: i.lines.append('  fc = _c; fn = _r >> 31; fz = _r == 0;'); i.writes |= {'n', 'z', 'c'}
                i.lines.append('  %s = _r; }' % R(d)); i.writes.add(d)
                return
            e = {0: '%s & %s', 1: '%s ^ %s', 12: '%s | %s', 13: '%s * %s', 14: '%s & ~%s'}.get(sub)
            if sub == 15: wr(i, d, '~%s' % b)
            else: wr(i, d, e % (a, b))
            if setf: nz(i, R(d))
            return
        d = (op & 7) | ((op >> 4) & 8); rm = (op >> 3) & 15; sub = (op >> 8) & 3
        if sub == 0:
            if d == 15:
                if rm == 15: raise Unsupported('add pc, pc')
                i.flow = 'jmp'; i.lines.append('_t = %s + %s;' % (rd(i, 15), rd(i, rm))); return
            if rm == 13 or d == 13: pass
            wr(i, d, '%s + %s' % (rd(i, d), rd(i, rm))); return
        if sub == 1: addc(i, None, rd(i, d), '~' + rd(i, rm), '1', True); return
        if sub == 2:
            if d == 15:
                if rm == 15: raise Unsupported('mov pc, pc')
                i.flow = 'jmp'; i.lines.append('_t = %s;' % rd(i, rm)); return
            wr(i, d, rd(i, rm)); return
        # BX / BLX
        if rm == 15: raise Unsupported('bx pc')
        i.lines.append('_t = %s;' % rd(i, rm))
        if op & 0x80:
            i.flow = 'blx'; i.writes.add(14); i.lines.append('r14 = 0x%xu;' % ((i.a + 2) | 1))
        else:
            i.flow = 'ret'
        return
    if top == 9:
        addr = ((i.a + 4) & ~3) + ((op & 0xff) << 2)
        v = lit32(i, addr)
        if v is None: v = ld(i, 4, '0x%xu' % addr)
        wr(i, (op >> 8) & 7, v); return
    if top in (10, 11):
        addr = '%s + %s' % (rd(i, (op >> 3) & 7), rd(i, (op >> 6) & 7)); t = op & 7; k = (op >> 9) & 7
        if k == 0: st(i, 4, addr, rd(i, t))
        elif k == 1: st(i, 2, addr, rd(i, t))
        elif k == 2: st(i, 1, addr, rd(i, t))
        elif k == 3: wr(i, t, ld(i, 1, addr, True))
        elif k == 4: wr(i, t, ld(i, 4, addr))
        elif k == 5: wr(i, t, ld(i, 2, addr))
        elif k == 6: wr(i, t, ld(i, 1, addr))
        else: wr(i, t, ld(i, 2, addr, True))
        return
    if top in (12, 13, 14, 15, 16, 17):
        size = {12: 4, 13: 4, 14: 1, 15: 1, 16: 2, 17: 2}[top]
        addr = '%s + %du' % (rd(i, (op >> 3) & 7), ((op >> 6) & 31) * size)
        if top & 1: wr(i, op & 7, ld(i, size, addr))
        else: st(i, size, addr, rd(i, op & 7))
        return
    if top == 18: st(i, 4, '%s + %du' % (rd(i, 13), (op & 0xff) * 4), rd(i, (op >> 8) & 7)); return
    if top == 19: wr(i, (op >> 8) & 7, ld(i, 4, '%s + %du' % (rd(i, 13), (op & 0xff) * 4))); return
    if top == 20: wr(i, (op >> 8) & 7, '0x%xu' % (((i.a + 4) & ~3) + (op & 0xff) * 4)); return
    if top == 21: wr(i, (op >> 8) & 7, '%s + %du' % (rd(i, 13), (op & 0xff) * 4)); return
    if top in (22, 23):
        sub = (op >> 8) & 15
        if sub == 0:
            wr(i, 13, '%s %s %du' % (rd(i, 13), '-' if op & 0x80 else '+', (op & 0x7f) * 4)); return
        if sub in (1, 3, 9, 11):
            i.flow = 'cbz'; i.cbz_reg = op & 7; i.cbz_nz = (op >> 11) & 1; rd(i, op & 7)
            i.target = i.a + 4 + ((((op >> 3) & 0x1f) << 1) | (((op >> 9) & 1) << 6)); return
        if sub == 2:
            a = rd(i, (op >> 3) & 7); k = (op >> 6) & 3
            wr(i, op & 7, ['(uint32_t)(int16_t)%s', '(uint32_t)(int8_t)%s', '(%s & 0xffff)', '(%s & 0xff)'][k] % a); return
        if sub in (4, 5):
            lst = [r for r in range(8) if op >> r & 1] + ([14] if op & 0x100 else [])
            i.lines.append('{ uint32_t _ad = %s - %du;' % (rd(i, 13), 4 * len(lst)))
            i.mem = True
            for k, r in enumerate(lst): i.lines.append('  TS32(_ad + %du, %s);' % (4 * k, rd(i, r)))
            i.lines.append('  r13 = _ad; }'); i.writes.add(13)
            # the interpreter sets sp before the stores: a slow store sees the same thing (nothing reads sp there)
            return
        if sub == 6:
            if (op & 0xffe0) != 0xb660: raise Unsupported('undef')
            i.flow = 'sys'; i.sys = 'tr_cps(0x%xu)' % op; return
        if sub == 10:
            a = rd(i, (op >> 3) & 7); k = (op >> 6) & 3
            if k == 0: wr(i, op & 7, '__builtin_bswap32(%s)' % a)
            elif k == 1: wr(i, op & 7, '((%s >> 8 & 0x00ff00ffu) | (%s << 8 & 0xff00ff00u))' % (a, a))
            elif k == 3: wr(i, op & 7, '(uint32_t)(int16_t)((%s >> 8 & 0xff) | (%s << 8 & 0xff00))' % (a, a))
            else: raise Unsupported('undef')
            return
        if sub in (12, 13):
            lst = [r for r in range(8) if op >> r & 1]
            i.mem = True
            i.lines.append('{ uint32_t _ad = %s;' % rd(i, 13))
            for k, r in enumerate(lst):
                i.lines.append('  %s = TL32(_ad + %du);' % (R(r), 4 * k)); i.writes.add(r)
            n = len(lst)
            if op & 0x100:
                i.lines.append('  _t = TL32(_ad + %du);' % (4 * n)); n += 1
                i.flow = 'ret'
            i.lines.append('  r13 = _ad + %du; }' % (4 * n)); i.writes.add(13)
            return
        if sub == 14: raise Unsupported('bkpt')
        if sub == 15:
            if op & 15:
                i.flow = 'it'; i.it = op & 0xff; return
            if (op & 0xf0) == 0x30: raise Unsupported('wfi')
            return       # nop, yield, wfe, sev
        raise Unsupported('undef16')
    if top == 24:
        n = (op >> 8) & 7; lst = [r for r in range(8) if op >> r & 1]
        i.mem = True
        i.lines.append('{ uint32_t _ad = %s;' % rd(i, n))
        for k, r in enumerate(lst): i.lines.append('  TS32(_ad + %du, %s);' % (4 * k, rd(i, r)))
        i.lines.append('  %s = _ad + %du; }' % (R(n), 4 * len(lst))); i.writes.add(n)
        return
    if top == 25:
        n = (op >> 8) & 7; lst = [r for r in range(8) if op >> r & 1]
        i.mem = True
        i.lines.append('{ uint32_t _ad = %s;' % rd(i, n))
        for k, r in enumerate(lst): i.lines.append('  %s = TL32(_ad + %du);' % (R(r), 4 * k)); i.writes.add(r)
        if not (op >> n & 1): i.lines.append('  %s = _ad + %du;' % (R(n), 4 * len(lst))); i.writes.add(n)
        i.lines.append('}')
        return
    if top in (26, 27):
        c = (op >> 8) & 15
        if c == 15: raise Unsupported('svc')
        if c == 14: raise Unsupported('udf')
        i.flow = 'bc'; i.cond = c; i.target = i.a + 4 + sx(op & 0xff, 8) * 2
        i.reads |= cond_reads(c)
        return
    if top == 28:
        i.flow = 'b'; i.target = i.a + 4 + sx(op & 0x7ff, 11) * 2; return
    raise Unsupported('undef16')


def cond_reads(c):
    return [{'z'}, {'c'}, {'n'}, {'v'}, {'c', 'z'}, {'n', 'v'}, {'n', 'v', 'z'}, set()][c >> 1]


def expand_imm(imm12):
    """(value, carry expr or None)"""
    b = imm12 & 0xff
    if not (imm12 & 0xc00):
        k = (imm12 >> 8) & 3
        return [b, b << 16 | b, b << 24 | b << 8, b << 24 | b << 16 | b << 8 | b][k], None
    rot = imm12 >> 7; u = 0x80 | (imm12 & 0x7f)
    r = ((u >> rot) | (u << (32 - rot))) & 0xffffffff
    return r, '%du' % (r >> 31)


def dp32(i, op, s, d, n, b, carry):
    """b: C expression (variable or constant); carry: C expression or None (unchanged)"""
    a = rd(i, n) if op not in (2, 3) or n != 15 else None
    def logic(res, test=False):
        if test:
            if not s: raise Unsupported('undef dp32')
            nz(i, res)
        else:
            wr(i, d, res)
            if s: nz(i, R(d))
        if s and carry is not None:
            i.lines.append('fc = %s;' % carry); i.writes.add('c')
    if op == 0: return logic('(%s & %s)' % (a, b), d == 15)
    if d == 15 and op not in (4, 8, 13): raise Unsupported('dp32 to pc')
    if op == 1: return logic('(%s & ~%s)' % (a, b))
    if op == 2: return logic(b if n == 15 else '(%s | %s)' % (a, b))
    if op == 3: return logic('~%s' % b if n == 15 else '(%s | ~%s)' % (a, b))
    if op == 4: return logic('(%s ^ %s)' % (a, b), d == 15)
    neg = ('0x%xu' % (~int(b[2:-1], 16) & 0xffffffff)) if b.startswith('0x') else '~%s' % b
    if op == 8:
        if d == 15:
            if not s: raise Unsupported('undef')
            return addc(i, None, a, b, '0', True)
        if s: i.writes.add(d); return addc(i, R(d), a, b, '0', True)
        return wr(i, d, '%s + %s' % (a, b))
    if op == 10:
        i.reads.add('c')
        if s: i.writes.add(d); return addc(i, R(d), a, b, 'fc', True)
        return wr(i, d, '%s + %s + fc' % (a, b))
    if op == 11:
        i.reads.add('c')
        if s: i.writes.add(d); return addc(i, R(d), a, neg, 'fc', True)
        return wr(i, d, '%s + %s + fc' % (a, neg))
    if op == 13:
        if d == 15:
            if not s: raise Unsupported('undef')
            return addc(i, None, a, neg, '1', True)
        if s: i.writes.add(d); return addc(i, R(d), a, neg, '1', True)
        return wr(i, d, '%s - %s' % (a, b))
    if op == 14:
        if s: i.writes.add(d); return addc(i, R(d), '~%s' % a, b, '1', True)
        return wr(i, d, '%s - %s' % (b, a))
    raise Unsupported('undef dp32 op')


def dec32(i):
    h1, h2 = i.op, i.op2
    rn, d, rt, rm = h1 & 15, (h2 >> 8) & 15, h2 >> 12, h2 & 15
    if (h1 & 0x1800) == 0x0800:
        if h1 & 0x0400: raise Unsupported('coprocessor')
        if h1 & 0x0200:
            typ = (h2 >> 4) & 3; imm5 = ((h2 >> 12) & 7) << 2 | ((h2 >> 6) & 3)
            i.lines.append('{ uint32_t _m = %s, _b;' % rd(i, rm))
            res, c = shift_imm_c(i, '_m', typ, imm5, True)
            i.lines.append('  _b = %s;' % res)
            dp32(i, (h1 >> 5) & 15, (h1 >> 4) & 1, d, rn, '_b', c)
            i.lines.append('}')
            return
        if not (h1 & 0x0040):
            mode = (h1 >> 7) & 3
            if mode not in (1, 2): raise Unsupported('ldm mode')
            lst = [r for r in range(16) if h2 >> r & 1]
            n = len(lst)
            base = rd(i, rn)
            i.mem = True
            i.lines.append('{ uint32_t _base = %s, _ad = %s;' % (base, '_base - %du' % (4 * n) if mode == 2 else '_base'))
            wb = '_base - %du' % (4 * n) if mode == 2 else '_base + %du' % (4 * n)
            if h1 & 0x10:
                k = 0
                for r in lst:
                    if r == 15: i.lines.append('  _t = TL32(_ad + %du);' % (4 * k)); i.flow = 'ret'
                    else:
                        if r == 13: raise Unsupported('ldm sp')
                        i.lines.append('  %s = TL32(_ad + %du);' % (R(r), 4 * k)); i.writes.add(r)
                    k += 1
                if (h1 & 0x20) and not (h2 >> rn & 1): i.lines.append('  %s = %s;' % (R(rn), wb)); i.writes.add(rn)
            else:
                k = 0
                for r in lst:
                    if r == 15: raise Unsupported('stm pc')
                    i.lines.append('  TS32(_ad + %du, %s);' % (4 * k, rd(i, r))); k += 1
                if h1 & 0x20: i.lines.append('  %s = %s;' % (R(rn), wb)); i.writes.add(rn)
            i.lines.append('}')
            return
        if not (h1 & 0x0100) and not (h1 & 0x0020):
            if not (h1 & 0x0080):
                addr = '%s + %du' % (rd(i, rn), (h2 & 0xff) * 4)
                if h1 & 0x10: wr(i, rt, ld(i, 4, addr))
                else: st(i, 4, addr, rd(i, rt)); wr(i, d, '0u')
                return
            k = ((h1 & 0x10) << 4) | ((h2 >> 4) & 15)
            if k in (0x100, 0x101):
                i.mem = True
                if k == 0x100: i.lines.append('_t = 0x%xu + 2 * TL8(%s + %s);' % (i.a + 4, rd(i, rn), rd(i, rm)))
                else: i.lines.append('_t = 0x%xu + 2 * TL16(%s + 2 * %s);' % (i.a + 4, rd(i, rn), rd(i, rm)))
                i.flow = 'tb'
                return
            if k == 0x104: wr(i, rt, ld(i, 1, rd(i, rn))); return
            if k == 0x105: wr(i, rt, ld(i, 2, rd(i, rn))); return
            if k == 0x004: st(i, 1, rd(i, rn), rd(i, rt)); wr(i, rm, '0u'); return
            if k == 0x005: st(i, 2, rd(i, rn), rd(i, rt)); wr(i, rm, '0u'); return
            raise Unsupported('undef excl')
        # LDRD / STRD
        imm = (h2 & 0xff) << 2
        base = '0x%xu' % ((i.a + 4) & ~3) if rn == 15 else rd(i, rn)
        off = '%s %s %du' % (base, '+' if h1 & 0x80 else '-', imm)
        addr = '_off' if h1 & 0x100 else '_base'
        i.lines.append('{ uint32_t _base = %s, _off = %s;' % (base, off))
        if h1 & 0x10:
            if rt == 15 or d == 15 or rt == 13 or d == 13: raise Unsupported('ldrd pc/sp')
            i.lines.append('  uint32_t _x = %s, _y = %s;' % (ld(i, 4, addr), ld(i, 4, addr + ' + 4u')))
            if h1 & 0x20: i.lines.append('  %s = _off;' % R(rn)); i.writes.add(rn)
            i.lines.append('  %s = _x; %s = _y;' % (R(rt), R(d))); i.writes |= {rt, d}
        else:
            if rt == 15 or d == 15: raise Unsupported('strd pc')
            i.mem = True
            i.lines.append('  TS32(%s, %s); TS32(%s + 4u, %s);' % (addr, rd(i, rt), addr, rd(i, d)))
            if h1 & 0x20: i.lines.append('  %s = _off;' % R(rn)); i.writes.add(rn)
        i.lines.append('}')
        return
    if (h1 & 0x1800) == 0x1000:
        if h2 & 0x8000:
            S, J1, J2 = (h1 >> 10) & 1, (h2 >> 13) & 1, (h2 >> 11) & 1
            if h2 & 0x1000:
                imm = S << 24 | (1 - (J1 ^ S)) << 23 | (1 - (J2 ^ S)) << 22 | (h1 & 0x3ff) << 12 | (h2 & 0x7ff) << 1
                tgt = (i.a + 4 + sx(imm, 25)) & 0xffffffff
                if h2 & 0x4000:
                    i.flow = 'bl'; i.target = tgt; i.writes.add(14)
                else:
                    i.flow = 'b'; i.target = tgt
                return
            if h2 & 0x4000: raise Unsupported('blx imm')
            if (h1 & 0x0380) != 0x0380:
                imm = S << 20 | J2 << 19 | J1 << 18 | (h1 & 0x3f) << 12 | (h2 & 0x7ff) << 1
                i.flow = 'bc'; i.cond = (h1 >> 6) & 15; i.target = (i.a + 4 + sx(imm, 21)) & 0xffffffff
                if i.cond >= 14: i.flow = 'b'
                i.reads |= cond_reads(i.cond) if i.cond < 14 else set()
                return
            k = (h1 >> 4) & 0x7f
            if k == 0x3a:
                if (h2 & 0xff) == 3: raise Unsupported('wfi')
                return
            if k == 0x3b: return
            if k in (0x38, 0x39):            # MSR: done by the interpreter's own msr_write, then the interpreter looks (attn)
                i.flow = 'sys'; i.sys = 'tr_msr(%du, %du, %s)' % (h2 & 0xff, (h2 >> 10) & 3, rd(i, rn)); return
            if k in (0x3e, 0x3f):
                if (h2 & 0xff) < 5: raise Unsupported('mrs psr')
                if d in (13, 15): raise Unsupported('mrs sp')
                rd(i, 13); wr(i, d, 'tr_mrs(%du, r13)' % (h2 & 0xff)); return
            raise Unsupported('msr/mrs')
        imm = ((h1 >> 10) & 1) << 11 | ((h2 >> 12) & 7) << 8 | (h2 & 0xff)
        if not (h1 & 0x0200):
            v, c = expand_imm(imm)
            dp32(i, (h1 >> 5) & 15, (h1 >> 4) & 1, d, rn, '0x%xu' % v, c)
            return
        lsb = ((h2 >> 12) & 7) << 2 | ((h2 >> 6) & 3); w = h2 & 31
        k = (h1 >> 4) & 0x1f
        if k == 0x00: wr(i, d, ('0x%xu' % (((i.a + 4) & ~3) + imm)) if rn == 15 else '%s + %du' % (rd(i, rn), imm)); return
        if k == 0x04: wr(i, d, '0x%xu' % (rn << 12 | imm)); return
        if k == 0x0a: wr(i, d, ('0x%xu' % ((((i.a + 4) & ~3) - imm) & 0xffffffff)) if rn == 15 else '%s - %du' % (rd(i, rn), imm)); return
        if k == 0x0c: wr(i, d, '(%s & 0xffffu) | 0x%xu' % (rd(i, d), (rn << 12 | imm) << 16)); return
        if k == 0x14:
            if 31 - lsb - w < 0: raise Unsupported('sbfx range')
            wr(i, d, '(uint32_t)((int32_t)(%s << %d) >> %d)' % (rd(i, rn), 31 - lsb - w, 31 - w)); return
        if k == 0x1c:
            if 31 - lsb - w < 0: raise Unsupported('ubfx range')
            wr(i, d, '((%s << %d) >> %d)' % (rd(i, rn), 31 - lsb - w, 31 - w)); return
        if k == 0x16:
            nbits = w - lsb + 1
            if nbits <= 0: raise Unsupported('bfi range')
            mask = (((1 << nbits) - 1) << lsb) & 0xffffffff if nbits < 32 else 0xffffffff
            src = '0u' if rn == 15 else '(%s << %d)' % (rd(i, rn), lsb)
            wr(i, d, '(%s & 0x%xu) | (%s & 0x%xu)' % (rd(i, d), ~mask & 0xffffffff, src, mask)); return
        raise Unsupported('ssat/usat')
    if h1 & 0x0400: raise Unsupported('coprocessor')
    if not (h1 & 0x0200):
        size = (h1 >> 5) & 3; load = h1 & 0x10
        if size == 3 or (not load and (h1 & 0x100)): raise Unsupported('undef ls')
        wb = None
        if rn == 15:
            if not load: raise Unsupported('undef')
            a = (((i.a + 4) & ~3) + (h2 & 0xfff)) if h1 & 0x80 else (((i.a + 4) & ~3) - (h2 & 0xfff))
            addr = '0x%xu' % (a & 0xffffffff)
            if size == 2 and rt != 15:
                v = lit32(i, a)
                if v is not None: wr(i, rt, v); return
        elif h1 & 0x80: addr = '%s + %du' % (rd(i, rn), h2 & 0xfff)
        elif h2 & 0x800:
            off = '%s %s %du' % (rd(i, rn), '+' if h2 & 0x200 else '-', h2 & 0xff)
            addr = '(%s)' % off if h2 & 0x400 else rd(i, rn)
            if h2 & 0x100: wb = (rn, off)
        elif not (h2 & 0x7c0): addr = '%s + (%s << %d)' % (rd(i, rn), rd(i, rm), (h2 >> 4) & 3)
        else: raise Unsupported('undef ls2')
        if not load:
            i.lines.append('{ uint32_t _ad = %s, _v = %s;' % (addr, rd(i, rt)))
            st(i, [1, 2, 4][size], '_ad', '_v')
            if wb: i.lines.append('  %s = %s;' % (R(wb[0]), wb[1])); i.writes.add(wb[0])
            i.lines.append('}')
            return
        if rt == 15 and size != 2: return       # PLD, PLI
        signed = bool(h1 & 0x100)
        i.lines.append('{ uint32_t _res = %s;' % ld(i, [1, 2, 4][size], addr, signed and size < 2))
        if wb: i.lines.append('  %s = %s;' % (R(wb[0]), wb[1])); i.writes.add(wb[0])
        if rt == 15:
            i.lines.append('  _t = _res; }'); i.flow = 'ret'
        else:
            i.lines.append('  %s = _res; }' % R(rt)); i.writes.add(rt)
        return
    if not (h1 & 0x0100):
        if (h2 & 0xf000) != 0xf000: raise Unsupported('undef dpr')
        if not (h1 & 0x80):
            if not (h2 & 0xf0):
                i.reads.add('c')
                i.lines.append('{ uint32_t _c = fc; uint32_t _r = tr_shift_c(%s, %d, %s & 0xff, &_c);' % (rd(i, rn), (h1 >> 5) & 3, rd(i, rm)))
                if h1 & 0x10: i.lines.append('  fc = _c; fn = _r >> 31; fz = _r == 0;'); i.writes |= {'n', 'z', 'c'}
                i.lines.append('  %s = _r; }' % R(d)); i.writes.add(d)
                if d == 15: raise Unsupported('pc')
                return
            if not (h2 & 0x80): raise Unsupported('undef')
            c = 8 * ((h2 >> 4) & 3)
            m = rd(i, rm)
            a = '((%s >> %d) | (%s << %d))' % (m, c, m, 32 - c) if c else m
            k = (h1 >> 4) & 7
            if k == 0: e = '(uint32_t)(int16_t)%s' % a
            elif k == 1: e = '(%s & 0xffff)' % a
            elif k == 4: e = '(uint32_t)(int8_t)%s' % a
            elif k == 5: e = '(%s & 0xff)' % a
            else: raise Unsupported('undef ext')
            wr(i, d, e if rn == 15 else '%s + %s' % (e, rd(i, rn)))
            return
        if (h2 & 0xc0) != 0x80: raise Unsupported('undef misc')
        a = rd(i, rm)
        k = ((h1 >> 4) & 3) << 4 | ((h2 >> 4) & 3)
        if k == 0x10: wr(i, d, '__builtin_bswap32(%s)' % a)
        elif k == 0x11: wr(i, d, '((%s >> 8 & 0x00ff00ffu) | (%s << 8 & 0xff00ff00u))' % (a, a))
        elif k == 0x12: wr(i, d, 'tr_rbit(%s)' % a)
        elif k == 0x13: wr(i, d, '(uint32_t)(int16_t)((%s >> 8 & 0xff) | (%s << 8 & 0xff00))' % (a, a))
        elif k == 0x30: wr(i, d, 'tr_clz(%s)' % a)
        else: raise Unsupported('undef misc2')
        return
    if not (h1 & 0x80):
        if (h1 & 0x70) or (h2 & 0xc0): raise Unsupported('undef mul')
        p = '%s * %s' % (rd(i, rn), rd(i, rm))
        if h2 & 0x10: wr(i, d, '%s - %s' % (rd(i, rt), p))
        else: wr(i, d, p if rt == 15 else '%s + %s' % (p, rd(i, rt)))
        return
    op2 = (h2 >> 4) & 15
    k = (h1 >> 4) & 7
    if k in (0, 2, 4, 6):
        if op2: raise Unsupported('undef lmul')
        if rt == 15 or d == 15: raise Unsupported('lmul pc')
        a, b = rd(i, rn), rd(i, rm)
        if k == 0: p = '(uint64_t)((int64_t)(int32_t)%s * (int32_t)%s)' % (a, b)
        elif k == 2: p = '(uint64_t)%s * %s' % (a, b)
        else:
            acc = '((uint64_t)%s << 32 | %s)' % (rd(i, d), rd(i, rt))
            p = '%s + %s' % (acc, '(uint64_t)((int64_t)(int32_t)%s * (int32_t)%s)' % (a, b) if k == 4 else '(uint64_t)%s * %s' % (a, b))
        i.lines.append('{ uint64_t _p = %s; %s = (uint32_t)_p; %s = (uint32_t)(_p >> 32); }' % (p, R(rt), R(d)))
        i.writes |= {rt, d}
        return
    if k == 1:
        if op2 != 15: raise Unsupported('undef')
        n_, m_ = rd(i, rn), rd(i, rm)
        wr(i, d, '(!%s ? 0u : (%s == 0x80000000u && %s == 0xffffffffu) ? 0x80000000u : (uint32_t)((int32_t)%s / (int32_t)%s))' % (m_, n_, m_, n_, m_))
        return
    if k == 3:
        if op2 != 15: raise Unsupported('undef')
        n_, m_ = rd(i, rn), rd(i, rm)
        wr(i, d, '(%s ? %s / %s : 0u)' % (m_, n_, m_))
        return
    raise Unsupported('undef long')


if __name__ == '__main__' and len(sys.argv) > 1 and sys.argv[1] == 'selftest':
    load_rom()
    import numpy as np
    z = np.load(sys.argv[2])
    hist = defaultdict(int); n_stop = defaultdict(int)
    for pc, n in zip(z['pc'].tolist(), z['n'].tolist()):
        if not in_code(pc): continue
        ins = decode(pc)
        if ins.flow == 'stop': n_stop[ins.why] += n
        hist[ins.flow] += n
    tot = sum(hist.values())
    print({k: '%.2f%%' % (100 * v / tot) for k, v in hist.items()})
    print(sorted(((k, '%.3f%%' % (100 * v / tot)) for k, v in n_stop.items()), key=lambda x: x[1]))
