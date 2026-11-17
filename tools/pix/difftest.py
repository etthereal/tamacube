"""Checks the ARM core against Unicorn, one instruction at a time, on the Pix's own code.

Both run the same instruction from the same registers. A difference in a register, a flag or a stored value is reported
with the instruction. Instructions that touch hardware registers or the system registers, and exception entry and return,
are not compared (Unicorn has no model of them): there Unicorn is set to the core's state and the run goes on.

Usage: python difftest.py [instructions] [rom.bin]
"""
import sys, struct, collections
from unicorn import Uc, UcError, UC_ARCH_ARM, UC_MODE_THUMB, UC_MODE_MCLASS, UC_HOOK_MEM_WRITE, UC_HOOK_MEM_READ_UNMAPPED, \
    UC_HOOK_MEM_WRITE_UNMAPPED, UC_HOOK_MEM_FETCH_UNMAPPED, UC_HOOK_MEM_READ
from unicorn.arm_const import *
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_MCLASS
from pixpc import Pix

N = int(sys.argv[1]) if len(sys.argv) > 1 else 200000
pix = Pix(sys.argv[2] if len(sys.argv) > 2 else None)
pix.dll.arm_idle_at(0xffffffff)         # no idle skipping here: every instruction is compared
md = Cs(CS_ARCH_ARM, CS_MODE_THUMB | CS_MODE_MCLASS)

uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
for base, size in pix.maps:
    uc.mem_map(base, (size + 0xfff) & ~0xfff)
    uc.mem_write(base, pix.mem(base, size))
uc.mem_map(0xE0000000, 0x100000)

UREGS = [UC_ARM_REG_R0 + i for i in range(13)] + [UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC]
io = [False]
writes = []
def on_write(u, access, addr, size, value, user):
    if addr >= 0xE0000000: io[0] = True
    else: writes.append((addr, size, value & ((1 << (8 * size)) - 1)))
def on_read(u, access, addr, size, value, user):
    if addr >= 0xE0000000: io[0] = True
def on_unmapped(u, access, addr, size, value, user):
    io[0] = True
    return False
uc.hook_add(UC_HOOK_MEM_WRITE, on_write)
uc.hook_add(UC_HOOK_MEM_READ, on_read, begin=0xE0000000, end=0xE00FFFFF)
uc.hook_add(UC_HOOK_MEM_READ_UNMAPPED | UC_HOOK_MEM_WRITE_UNMAPPED | UC_HOOK_MEM_FETCH_UNMAPPED, on_unmapped)

def sync(r):
    for i in range(15):
        uc.reg_write(UREGS[i], r[i])
    uc.reg_write(UC_ARM_REG_XPSR, r[16] & 0xfe00fc00)       # flags and IT state; Unicorn stays in thread mode
    uc.reg_write(UC_ARM_REG_PC, r[15] | 1)

def uc_state():
    r = [uc.reg_read(x) for x in UREGS]
    return r + [uc.reg_read(UC_ARM_REG_XPSR)]

def is_system(pc):
    h1, h2 = struct.unpack('<HH', pix.mem(pc, 4))
    if (h1 & 0xffd0) in (0xf380, 0xf3c0) and (h2 & 0xd000) == 0x8000: return True     # MSR, MRS
    if (h1 & 0xfff0) == 0xf3a0 and (h2 & 0xd000) == 0x8000: return True                # WFI and friends
    if (h1 & 0xffe0) == 0xb660 or (h1 & 0xff00) in (0xdf00, 0xbe00) or h1 == 0xbf30: return True   # CPS, SVC, BKPT, WFI
    return False

def text(pc):
    for ins in md.disasm(pix.mem(pc, 4), pc):
        return '%-10s %s %s' % (ins.bytes.hex(), ins.mnemonic, ins.op_str)
    return pix.mem(pc, 4).hex()

sync(pix.regs())
bad = collections.OrderedDict()
compared = skipped = 0
for step in range(N):
    before = pix.regs()
    pc = before[15]
    was_sleeping = pix.reg(22)
    h1 = struct.unpack('<H', pix.mem(pc, 2))[0]
    block = 1
    if (h1 & 0xff00) == 0xbf00 and (h1 & 15) and not (before[16] & 0x0600fc00):
        block = 5 - ((h1 & 15) & -(h1 & 15)).bit_length() + 1       # Unicorn runs an IT block as one piece
    why = 0
    for _ in range(block):
        why = why or pix.run(1)
    if why:
        print('core stopped after %d instructions: %s' % (step, pix.stop_text(why)))
        print(pix.where()); print(text(pc))
        break
    after = pix.regs()
    ipsr_changed = (after[16] ^ before[16]) & 0x1ff
    if was_sleeping or pix.reg(22) or ipsr_changed or is_system(pc):
        if ipsr_changed and (after[16] & 0x1ff):                # exception entry: its stack frame is new memory
            lo = min(before[13], pix.reg(17), pix.reg(18)) - 0x40
            for sp in (pix.reg(17), pix.reg(18)):
                if pix.mem(sp - 0x40, 0x80): uc.mem_write(sp - 0x40, pix.mem(sp - 0x40, 0x80))
        sync(after); skipped += 1
        continue
    io[0] = False; del writes[:]
    try:
        uc.emu_start(pc | 1, 0, count=1)
    except UcError:
        io[0] = True
    if io[0]:
        sync(after); skipped += 1
        continue
    u = uc_state()
    if block > 1 and u[15] != after[15]:        # an IT block that ends in a taken branch: Unicorn runs on past it
        sync(after); skipped += 1
        for addr, size, value in writes:
            m = pix.mem(addr, size)
            if m: uc.mem_write(addr, m)
        continue
    diffs = []
    for i in range(16):
        if u[i] != after[i]: diffs.append('r%d core=%08x unicorn=%08x' % (i, after[i], u[i]))
    if (u[16] ^ after[16]) & 0xfe00fc00:
        diffs.append('xpsr core=%08x unicorn=%08x' % (after[16] & 0xfe00fc00, u[16] & 0xfe00fc00))
    for addr, size, value in writes:
        m = pix.mem(addr, size)
        mine = int.from_bytes(m, 'little') if m else None
        if mine != value: diffs.append('store [%08x] core=%s unicorn=%x' % (addr, 'unmapped' if mine is None else '%x' % mine, value))
    compared += 1
    if diffs:
        t = text(pc)
        key = t.split()[1]
        e = bad.setdefault(key, [0, []])
        e[0] += 1
        if len(e[1]) < 3:
            e[1].append('  %08x: %s  (xpsr before %08x)\n    ' % (pc, t, before[16]) + '\n    '.join(diffs))
        sync(after)
        for addr, size, value in writes:                        # keep the two memories the same
            m = pix.mem(addr, size)
            if m: uc.mem_write(addr, m)

print('%d instructions compared, %d not comparable, %d kinds of instruction differ' % (compared, skipped, len(bad)))
for k, (n, samples) in bad.items():
    print('%s: %d times' % (k, n))
    for s in samples: print(s)
print('hardware registers touched:')
for (addr, kind), (n, pc0, last) in pix.io_seen.items():
    print('  %08x %s x%-6d first at pc %08x, last value %08x' % (addr, kind, n, pc0, last))
