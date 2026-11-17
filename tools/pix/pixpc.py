"""Drives the Tamagotchi Pix PC core (pc_core/pix_win.dll) from Python.

Build the DLL first, in pc_core/:
    python -m ziglang cc -O2 -shared -target x86_64-windows-gnu -o pix_win.dll arm_core.c

The chip's hardware registers (0x40000000..0x5fffffff) are handled here, in Python, while the hardware is being worked out:
`Pix.rd_hooks[addr]` / `Pix.wr_hooks[addr]` override single registers; everything else reads back what was last written.
"""
import os, ctypes, collections, struct, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROM_DEFAULT = os.path.join(HERE, '..', '..', 'roms', 'pix_party.bin')
STOP = ['budget', 'undefined instruction', 'bus', 'bkpt', 'wfi', 'breakpoint', 'host', 'state', 'reset request', 'watch']

# Where the parts of the flash image go (file offset, address, size). See README.md.
BOOT_OFF, BOOT_ADDR, BOOT_SIZE = 0x1000, 0x00000000, 0x10000
MAIN_OFF, MAIN_ADDR = 0x11000, 0x10000000
FLASH_ADDR = 0x60000000
IDLE_LOOP = 0x6258              # the firmware's FreeRTOS idle task: it frees deleted tasks, then re-reads two counters
# The ROMs known by their rom_id (CRC-32 of flash 0x1000..0x20FFF, as the C machine names them; README "A second ROM"):
# the address of each one's idle task loop. An unknown ROM gets IDLE_LOOP.
IDLE_LOOPS = {0x58dbbbd0: 0x6258,       # the Pix Party
              0x81450a54: 0x6338}       # the earlier Pix (v3, March 2022)
# FreeRTOS's count of deleted tasks waiting for the idle task (uxDeletedTasksWaitingCleanUp): while it is not 0 the idle
# loop runs instead of being skipped (arm_idle_unless; README "The host's hook"), so the idle task frees them
IDLE_UNLESS = {0x58dbbbd0: 0x300012e8, 0x81450a54: 0x300011e4}
IDLE_EXTRA = []                 # guarded idle points (arm_idle_add), for a DLL that has them; empty = none (ccheck.py fills it)

MASKROM_ADDR = 0x08000000
FLASH_ID = 0x00c84017           # what the mask ROM's flash routine reports: a GigaDevice 8 MB part (a guess that passes)


def mask_rom():
    """A stand-in for the chip's 64 KB mask ROM, which the dump does not contain. The firmware uses three things in it:
    the word at 0xFFF8 (tells chip variants apart), a flash set-up routine at 0x603C that returns the flash's ID, and a
    routine at 0x1490 used when it records a fatal error. Everything else is BKPT, so a call into it is noticed."""
    rom = bytearray(bytes([0x00, 0xbe]) * 0x8000)
    rom[0xfff8:0xfffc] = struct.pack('<I', 0x99d648d9)
    rom[0x603c:0x6044] = struct.pack('<HHI', 0x4800, 0x4770, FLASH_ID)      # ldr r0, [pc]; bx lr; .word id
    rom[0x1490:0x1494] = struct.pack('<HH', 0x2000, 0x4770)                # movs r0, #0; bx lr
    return rom


MMIO_RD = ctypes.CFUNCTYPE(ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32)
MMIO_WR = ctypes.CFUNCTYPE(None, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32)


def load_dll(path=None):
    dll = ctypes.CDLL(path or os.environ.get('PIX_DLL') or os.path.join(HERE, 'pc_core', 'pix_win.dll'))
    dll.arm_map.argtypes = [ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p, ctypes.c_int]; dll.arm_map.restype = ctypes.c_void_p
    dll.arm_set_mmio.argtypes = [MMIO_RD, MMIO_WR]
    dll.arm_reset.argtypes = [ctypes.c_uint32]
    dll.arm_run.argtypes = [ctypes.c_uint64]; dll.arm_run.restype = ctypes.c_int
    dll.arm_reg.argtypes = [ctypes.c_int]; dll.arm_reg.restype = ctypes.c_uint32
    dll.arm_set_reg.argtypes = [ctypes.c_int, ctypes.c_uint32]
    dll.arm_cycles.restype = ctypes.c_uint64
    dll.arm_fault_addr.restype = ctypes.c_uint32; dll.arm_fault_pc.restype = ctypes.c_uint32
    dll.arm_read.argtypes = [ctypes.c_uint32, ctypes.c_void_p, ctypes.c_uint32]; dll.arm_read.restype = ctypes.c_int
    dll.arm_write.argtypes = [ctypes.c_uint32, ctypes.c_char_p, ctypes.c_uint32]; dll.arm_write.restype = ctypes.c_int
    dll.arm_irq.argtypes = [ctypes.c_int, ctypes.c_int]
    dll.arm_line.argtypes = [ctypes.c_int, ctypes.c_int]
    dll.arm_idle_at.argtypes = [ctypes.c_uint32]
    dll.arm_idle_cycles.restype = ctypes.c_uint64
    dll.arm_flash_writes.restype = ctypes.c_uint64
    dll.arm_break_add.argtypes = [ctypes.c_uint32]
    dll.arm_watch.argtypes = [ctypes.c_uint32, ctypes.c_uint32]
    dll.arm_trace.argtypes = [ctypes.c_void_p, ctypes.c_int]; dll.arm_trace.restype = ctypes.c_int
    dll.arm_systick_rvr.restype = ctypes.c_uint32
    dll.arm_scs.argtypes = [ctypes.c_uint32]; dll.arm_scs.restype = ctypes.c_uint32
    return dll


class Pix:
    # RAM the program was seen to use (base, size). Sizes are generous guesses until the chip's map is known.
    RAM = [(0x18000000, 0x00040000), (0x20000000, 0x00001000), (0x30000000, 0x00800000)]

    def __init__(self, rom=None, dll=None):
        self.rom = bytearray(open(rom or ROM_DEFAULT, 'rb').read() if not isinstance(rom, (bytes, bytearray)) else rom)
        self.rom_id = zlib.crc32(bytes(self.rom[0x1000:0x21000]))
        self.dll = dll or load_dll()
        self.io_seen = collections.OrderedDict()    # (address, 'r' or 'w') -> [count, first pc, last value]
        self.note_all = False                       # True also records accesses that a device model handled
        self.io_trace = None                        # a list collects (kind, addr, size, value, pc)
        self._rd, self._wr = MMIO_RD(self._mmio_rd), MMIO_WR(self._mmio_wr)
        self.power_cycle()

    def power_cycle(self):
        """The chip as it is when power comes on: RAM cleared, code loaded from the flash as it is now, CPU at reset,
        no hardware models attached. The flash contents (self.rom) are kept."""
        d = self.dll
        d.arm_init()
        self.maps = []
        self.map(BOOT_ADDR, 0x40000, self.rom[BOOT_OFF:BOOT_OFF + BOOT_SIZE])     # program RAM to 0x3FFFF (README "The C machine")
        main = self.rom[MAIN_OFF:0xc0000]
        self.map(MAIN_ADDR, 0x100000, main)
        for base, size in self.RAM:
            self.map(base, size)
        self.map(MASKROM_ADDR, 0x10000, mask_rom(), writable=0)
        self.flash = (ctypes.c_uint8 * len(self.rom)).from_buffer(self.rom)
        d.arm_map(FLASH_ADDR, len(self.rom), ctypes.addressof(self.flash), 2)
        self.maps.append((FLASH_ADDR, len(self.rom)))
        self.io = {}                                # address -> last value written (word granularity)
        self.rd_hooks, self.wr_hooks = {}, {}
        self.pages = {}                             # register page (address >> 12) -> device model
        d.arm_set_mmio(self._rd, self._wr)
        d.arm_idle_at(IDLE_LOOPS.get(self.rom_id, IDLE_LOOP))
        if hasattr(d, 'arm_idle_unless'): d.arm_idle_unless(ctypes.c_uint32(IDLE_UNLESS.get(self.rom_id, 0)))
        for a in IDLE_EXTRA: d.arm_idle_add(a)
        d.arm_reset(BOOT_ADDR)

    def map(self, base, size, data=None, writable=1):
        p = self.dll.arm_map(base, size, None, writable)
        if data:
            ctypes.memmove(p, bytes(data), min(len(data), size))
        self.maps.append((base, size))
        return p

    # ---- hardware registers
    def _note(self, kind, addr, size, value):
        k = (addr, kind)
        e = self.io_seen.get(k)
        if e is None:
            self.io_seen[k] = [1, self.dll.arm_reg(15), value]
        else:
            e[0] += 1; e[2] = value
        if self.io_trace is not None:
            self.io_trace.append((kind, addr, size, value, self.dll.arm_reg(15)))

    def attach(self, base, dev):
        """Routes the 4 KB register page at `base` to `dev` (an object with read(off, size) and write(off, size, value))."""
        self.pages[base >> 12] = dev
        return dev

    def _mmio_rd(self, addr, size):
        dev = self.pages.get(addr >> 12)
        h = self.rd_hooks.get(addr)
        if h is not None:
            v = h(addr, size) & 0xffffffff
        elif dev is not None:
            v = (dev.read(addr & 0xffc, 4) >> (8 * (addr & 3))) & ((1 << (8 * size)) - 1)
        else:
            v = (self.io.get(addr & ~3, 0) >> (8 * (addr & 3))) & ((1 << (8 * size)) - 1)
        if dev is None or self.note_all: self._note('r', addr, size, v)
        return v

    def _mmio_wr(self, addr, size, value):
        dev = self.pages.get(addr >> 12)
        if dev is None or self.note_all: self._note('w', addr, size, value)
        h = self.wr_hooks.get(addr)
        if h is not None:
            h(addr, size, value)
            return
        if dev is not None:
            if size != 4:                           # a narrow write becomes a word write of the changed register
                sh = 8 * (addr & 3); mask = ((1 << (8 * size)) - 1) << sh
                value = (dev.read(addr & 0xffc, 4) & ~mask) | ((value << sh) & mask)
            dev.write(addr & 0xffc, 4, value & 0xffffffff)
            return
        w = addr & ~3; sh = 8 * (addr & 3); mask = ((1 << (8 * size)) - 1) << sh
        self.io[w] = (self.io.get(w, 0) & ~mask) | ((value << sh) & mask)

    # ---- running and looking
    def run(self, cycles):
        return self.dll.arm_run(cycles)

    def reg(self, n): return self.dll.arm_reg(n)
    @property
    def pc(self): return self.dll.arm_reg(15)
    def regs(self): return [self.dll.arm_reg(i) for i in range(17)]

    def mem(self, addr, n):
        buf = (ctypes.c_uint8 * n)()
        if self.dll.arm_read(addr, buf, n):
            return None
        return bytes(buf)

    def u32(self, addr):
        b = self.mem(addr, 4)
        return None if b is None else struct.unpack('<I', b)[0]

    def write(self, addr, data): return self.dll.arm_write(addr, bytes(data), len(data))

    def trace(self, n=32):
        buf = (ctypes.c_uint32 * n)()
        k = self.dll.arm_trace(buf, n)
        return list(buf[:k])

    def where(self):
        r = self.regs()
        s = ' '.join('r%d=%08x' % (i, r[i]) for i in range(13))
        return '%s\n sp=%08x lr=%08x pc=%08x xpsr=%08x cycles=%d' % (s, r[13], r[14], r[15], r[16], self.dll.arm_cycles())

    def stop_text(self, why):
        return '%s at pc=%08x (address %08x)' % (STOP[why], self.dll.arm_fault_pc(), self.dll.arm_fault_addr())

    def dis(self, addr, n=12):
        from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_MCLASS
        md = Cs(CS_ARCH_ARM, CS_MODE_THUMB | CS_MODE_MCLASS)
        b = self.mem(addr & ~1, 4 * n + 4) or b''
        out = []
        for ins in md.disasm(b, addr & ~1):
            out.append('%08x: %-10s %-7s %s' % (ins.address, ins.bytes.hex(), ins.mnemonic, ins.op_str))
            if len(out) >= n: break
        return '\n'.join(out)


def backtrace(pix, depth=24, span=0x400):
    """Return addresses found on the stack: words that point just past a BL or BLX in the code."""
    sp = pix.reg(13)
    out = []
    raw = pix.mem(sp, span) or b''
    for i in range(0, len(raw) - 3, 4):
        v = struct.unpack_from('<I', raw, i)[0]
        if not (v & 1): continue
        a = v & ~1
        if not (a < 0x10000 or 0x10000000 <= a < 0x10100000): continue
        b = pix.mem(a - 4, 4)
        if not b: continue
        h1, h2 = struct.unpack('<HH', b)
        if ((h1 & 0xf800) == 0xf000 and (h2 & 0xd000) == 0xd000) or (h2 & 0xff87) == 0x4780:
            out.append(a)
            if len(out) >= depth: break
    return out
