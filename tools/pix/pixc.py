"""Drives the C machine (pc_core/pixc_win.dll: the whole Pix in C) from Python.

Build it first, in pc_core/:
    python -m ziglang cc -O2 -shared -target x86_64-windows-gnu -o pixc_win.dll pix_cpu.c pix_machine.c pix_hw.c pix_ppu.c pix_audio.c pix_state.c pix_pchost.c

    m = PixC(seconds=...)        # the toy's clock start, seconds since 1970 (wall time, no time zone); audio_rate=48000
    m.camera(yuyv_bytes)         # what the camera sees: 320 x 240, Y Cb Y Cr (pixhw.yuyv gives these)
    m.buttons(down, shutter)     # down: bit 0 A, 1 B, 2 C
    m.frame()                    # one 60 Hz frame; 0 = fine
    m.picture()                  # 128 x 128 x 3 bytes, R G B
    m.audio()                    # the sound up to now: signed 16-bit mono samples, as bytes
"""
import os, ctypes

HERE = os.path.dirname(os.path.abspath(__file__))
ROM_DEFAULT = os.path.join(HERE, '..', '..', 'roms', 'pix_party.bin')
STATS = ['cycles', 'idle_cycles', 'ram_pages', 'ram_pages_peak', 'power_offs', 'erases', 'camera_frames', 'scaler_frames',
         'io_slots', 'io_lost', 'flash_pages_loaded', 'frames', 'ram_pages_lost', 'instructions', 'cache_ram_dropped', 'state_bytes', 'notes', 'audio_dropped', 'audio_split', 'photos']


STREAM = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint32)


def load_dll(path=None):
    d = ctypes.CDLL(path or os.environ.get('PIXC_DLL') or os.path.join(HERE, 'pc_core', 'pixc_win.dll'))
    d.pixpc_start.argtypes = [ctypes.c_void_p, ctypes.c_int64, ctypes.c_uint32]; d.pixpc_start.restype = ctypes.c_int
    d.pix_audio.argtypes = [ctypes.c_void_p, ctypes.c_int]; d.pix_audio.restype = ctypes.c_int
    d.pix_access_counts.argtypes = [ctypes.c_void_p]
    d.pix_window_probe.argtypes = [ctypes.c_uint32]
    d.pix_state_size.restype = ctypes.c_uint32
    d.pix_state_save.argtypes = [STREAM, ctypes.c_void_p]; d.pix_state_save.restype = ctypes.c_int
    d.pix_state_load.argtypes = [STREAM, ctypes.c_void_p]; d.pix_state_load.restype = ctypes.c_int
    d.pix_wake_frames.restype = ctypes.c_int64
    d.pixpc_pages_out.restype = ctypes.c_uint32
    d.pix_frame.restype = ctypes.c_int
    d.pix_buttons.argtypes = [ctypes.c_uint]
    d.pix_set_camera.argtypes = [ctypes.c_void_p]
    d.pix_set_adc.argtypes = [ctypes.c_int, ctypes.c_int]
    d.pix_picture888.argtypes = [ctypes.c_void_p]
    d.pix_picture565.argtypes = [ctypes.c_void_p]
    d.pix_clock.restype = ctypes.c_int64
    d.pix_set_clock.argtypes = [ctypes.c_int64]
    d.pix_rtc_get.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
    d.pix_flash_dirty.argtypes = [ctypes.c_int]; d.pix_flash_dirty.restype = ctypes.c_int
    d.pix_flash_clean.argtypes = [ctypes.c_int]
    d.pix_stat.argtypes = [ctypes.c_int]; d.pix_stat.restype = ctypes.c_uint64
    d.pix_io.argtypes = [ctypes.c_uint32]; d.pix_io.restype = ctypes.c_uint32
    d.pix_ram_pages.argtypes = [ctypes.c_void_p, ctypes.c_int]; d.pix_ram_pages.restype = ctypes.c_int
    d.pix_test_yuv.argtypes = [ctypes.c_void_p]
    d.pix_drop_cache_ram.argtypes = [ctypes.c_int]
    d.arm_reg.argtypes = [ctypes.c_int]; d.arm_reg.restype = ctypes.c_uint32
    d.arm_cycles.restype = ctypes.c_uint64
    d.arm_read.argtypes = [ctypes.c_uint32, ctypes.c_void_p, ctypes.c_uint32]; d.arm_read.restype = ctypes.c_int
    d.arm_fault_addr.restype = ctypes.c_uint32; d.arm_fault_pc.restype = ctypes.c_uint32
    return d


class PixC:
    def __init__(self, rom=None, seconds=0, dll=None, audio_rate=48000):
        self.dll = dll or load_dll()
        data = open(rom or ROM_DEFAULT, 'rb').read() if not isinstance(rom, (bytes, bytearray)) else rom
        self.rom = (ctypes.c_uint8 * len(data)).from_buffer_copy(data)      # the flash: the machine writes into it
        self._cam = None
        self._abuf = (ctypes.c_int16 * 65536)()
        if self.dll.pixpc_start(ctypes.addressof(self.rom), int(seconds), audio_rate):
            raise RuntimeError('pix_init failed')

    def camera(self, yuyv):
        self._cam = ctypes.create_string_buffer(bytes(yuyv), len(yuyv))
        self.dll.pix_set_camera(ctypes.addressof(self._cam))

    def buttons(self, down=0, shutter=False):
        self.dll.pix_buttons((down & 7) | (8 if shutter else 0))

    def frame(self): return self.dll.pix_frame()

    def audio(self):
        """The samples ready now (signed 16-bit mono), as bytes."""
        out = b''
        while True:
            n = self.dll.pix_audio(self._abuf, len(self._abuf))
            out += ctypes.string_at(self._abuf, 2 * n)
            if n < len(self._abuf): return out

    def save_state(self):
        """The machine's state (pix_state_save) as bytes."""
        parts = []
        def w(ctx, data, n):
            parts.append(ctypes.string_at(data, n)); return 0
        cb = STREAM(w)
        err = self.dll.pix_state_save(cb, None)
        if err: raise RuntimeError('pix_state_save: %d' % err)
        return b''.join(parts)

    def load_state(self, data):
        """pix_state_load from bytes; returns its result (0 = loaded)."""
        pos = [0]
        def r(ctx, buf, n):
            if pos[0] + n > len(data): return 1
            ctypes.memmove(buf, data[pos[0]:pos[0] + n], n); pos[0] += n; return 0
        cb = STREAM(r)
        return self.dll.pix_state_load(cb, None)

    def access_counts(self):
        out = (ctypes.c_uint32 * 38)()
        self.dll.pix_access_counts(out)
        return list(out)
    @property
    def on(self): return bool(self.dll.pix_power())

    def picture(self):
        buf = (ctypes.c_uint8 * (128 * 128 * 3))()
        self.dll.pix_picture888(buf)
        return bytes(buf)

    def picture565(self):
        buf = (ctypes.c_uint16 * (128 * 128))()
        self.dll.pix_picture565(buf)
        return bytes(buf)

    def image(self):
        from PIL import Image
        return Image.frombytes('RGB', (128, 128), self.picture())

    def clock(self): return self.dll.pix_clock() / (1 << 22)
    def stats(self): return {k: self.dll.pix_stat(i) for i, k in enumerate(STATS)}
    def regs(self): return [self.dll.arm_reg(i) for i in range(17)]
    @property
    def pc(self): return self.dll.arm_reg(15)

    def rtc(self):
        regs = (ctypes.c_uint8 * 16)(); off = ctypes.c_int64()
        self.dll.pix_rtc_get(regs, ctypes.byref(off))
        return bytes(regs), off.value

    def mem(self, addr, n):
        buf = (ctypes.c_uint8 * n)()
        return None if self.dll.arm_read(addr, buf, n) else bytes(buf)

    def dirty_pages(self):
        out, n = [], self.dll.pix_flash_dirty(0)
        while n >= 0:
            out.append(n); n = self.dll.pix_flash_dirty(n + 1)
        return out
