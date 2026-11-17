"""Writes a linear disassembly of the Pix's two code blocks (boot.asm, main.asm) into a folder, for reading and searching.
Literal-pool loads are annotated with the value loaded. Usage: python disasm.py out_folder [rom.bin]"""
import sys, os, struct
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_MCLASS
from pixpc import ROM_DEFAULT, BOOT_OFF, MAIN_OFF
out = sys.argv[1]
d = open(sys.argv[2] if len(sys.argv) > 2 else ROM_DEFAULT, 'rb').read()
md = Cs(CS_ARCH_ARM, CS_MODE_THUMB | CS_MODE_MCLASS)
md.skipdata = True
def strz(off):
    e = off
    while e < len(d) and 32 <= d[e] < 127 and e - off < 60: e += 1
    return d[off:e].decode() if e - off >= 4 and d[e] == 0 else None
def run(name, off, end, base):
    def f2o(a): return a - base + off if base <= a < base + (end - off) else None
    with open(os.path.join(out, name), 'w') as f:
        for ins in md.disasm(d[off:end], base):
            note = ''
            if ins.mnemonic.startswith('ldr') and '[pc' in ins.op_str and ins.op_str.endswith(']'):
                try:
                    imm = int(ins.op_str.split('#')[1].rstrip(']'), 0) if '#' in ins.op_str else 0
                    a = ((ins.address + 4) & ~3) + imm
                    o = f2o(a)
                    if o is not None:
                        v = struct.unpack_from('<I', d, o)[0]
                        note = '   ; =0x%08x' % v
                        for b2, o2, e2 in ((0, BOOT_OFF, 0xda74), (0x10000000, MAIN_OFF, 0x95774)):
                            if b2 <= v < b2 + (e2 - o2):
                                s = strz(v - b2 + o2)
                                if s: note += ' "%s"' % s
                except ValueError:
                    pass
            f.write('%08x: %-9s %-7s %s%s\n' % (ins.address, ins.bytes.hex(), ins.mnemonic, ins.op_str, note))
os.makedirs(out, exist_ok=True)
run('boot.asm', BOOT_OFF, 0xda74, 0)
run('main.asm', MAIN_OFF, 0x95774, 0x10000000)
