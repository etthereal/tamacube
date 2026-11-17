"""Models of the SNC7320's hardware blocks and of the chips on the Pix's board, for the PC core.

What is known about each block was worked out from the firmware's own drivers; README.md has the register notes.
"""
import time


class I2CBus:
    """The I2C controller (one per page at 0x40010000, 0x40011000, 0x40012000).
    +0 CTRL: 0x100 enable, 0x20 start, 0x10 stop, 0x04 ACK the next byte, 0x02 NACK the next byte (these four act once).
    +4 STAT: 0x01 byte received, 0x02 ACK seen, 0x04 NACK seen, 0x08 stop done, 0x10 start done, 0x20 bus master.
    +8 TXDATA, +0xC RXDATA; +0x20, +0x24 clock high / low time, +0x2C timeout."""
    def __init__(self, name):
        self.name = name
        self.devices = {}
        self.regs = {}
        self.ctrl = self.stat = self.rx = 0
        self.dev = None
        self.phase = 'idle'         # idle, address, write, read
        self.log = None             # a list collects (bus, text)

    def _log(self, text):
        if self.log is not None: self.log.append((self.name, text))

    def read(self, off, size):
        if off == 0: return self.ctrl
        if off == 4: return self.stat
        if off == 0xc: return self.rx
        return self.regs.get(off, 0)

    def write(self, off, size, v):
        if off == 0:
            self.ctrl = v & ~0x36
            if v & 0x20:
                self.phase = 'address'; self.stat = 0x30
            if v & 0x06 and self.phase == 'read':
                self.rx = self.dev.read() & 0xff if self.dev else 0xff
                self.stat = 0x21
                self._log('read %02x' % self.rx)
            if v & 0x10:
                if self.dev: self.dev.stop()
                self.dev = None; self.phase = 'idle'; self.stat = 0x08
        elif off == 8:
            if self.phase == 'address':
                self.dev = self.devices.get((v >> 1) & 0x7f)
                self._log('address %02x %s%s' % ((v >> 1) & 0x7f, 'read' if v & 1 else 'write', '' if self.dev else ' (nothing there)'))
                if self.dev is None:
                    self.stat = 0x24; self.phase = 'idle'
                else:
                    self.dev.start(v & 1)
                    self.stat = 0x22; self.phase = 'read' if v & 1 else 'write'
            elif self.phase == 'write':
                self._log('write %02x' % (v & 0xff))
                self.stat = 0x22 if self.dev.write(v & 0xff) else 0x24
        else:
            self.regs[off] = v


def bcd(n): return (n // 10) << 4 | n % 10


class ToyClock:
    """The time of day in the toy's world, in seconds since 1970. `frame` moves it on by one frame each call, also while
    the toy is switched off, so a run that goes faster than real time keeps a consistent clock."""
    def __init__(self, t=None):
        self.t = time.time() if t is None else t


class RtcPCF8563:
    """Real-time clock at I2C address 0x51, with its own battery: it keeps running while the toy is off. The firmware's
    use fits a PCF8563: register 2 bit 7 = clock lost power, 2..8 the time in BCD, and the countdown timer (0x0E bit 7 on,
    bits 1:0 the rate; 0x0F the count; register 1 bit 2 = timer ran out, bit 0 = that raises the interrupt pin).
    The interrupt pin switches the toy's power back on: before it powers down the firmware sets the timer (54 s was seen)."""
    RATE = {0: 4096.0, 1: 64.0, 2: 1.0, 3: 1 / 60.0}

    def __init__(self, clock=None):
        self.clock = clock or ToyClock()
        self.now = lambda: self.clock.t
        self.regs = bytearray(16)
        self.ptr = 0
        self.first = False
        self.timer_from = None      # when the countdown was started
        self.alarm_checked = None   # the minute the alarm was last compared in
        self.offset = 0.0           # the chip's time minus the toy clock: set when the firmware writes the time
        self.setting = False

    def _timer(self):
        """Moves the countdown on; sets the 'ran out' flag when it reaches zero."""
        if self.timer_from is None or not self.regs[0x0e] & 0x80 or not self.regs[0x0f]: return
        period = self.regs[0x0f] / self.RATE[self.regs[0x0e] & 3]
        if self.now() - self.timer_from >= period:
            self.regs[1] |= 0x04
            self.timer_from += period * int((self.now() - self.timer_from) / period)

    def _alarm(self):
        """Sets the alarm flag (register 1 bit 3) when the time reaches the alarm: registers 9 minute, 0xA hour, 0xB day,
        0xC weekday, in BCD, each ignored when its bit 7 is set. It is checked once per minute of the clock."""
        minute = int(self.time() // 60)
        if minute == self.alarm_checked: return
        self.alarm_checked = minute
        t = time.localtime(self.time())
        now = (bcd(t.tm_min), bcd(t.tm_hour), bcd(t.tm_mday), (t.tm_wday + 1) % 7)
        used = [(self.regs[9 + i] & 0x7f, now[i]) for i in range(4) if not self.regs[9 + i] & 0x80]
        if used and all(a == b for a, b in used): self.regs[1] |= 0x08

    def interrupt(self):
        """True while the chip pulls its interrupt pin: the timer ran out or the alarm time came, and that one's
        interrupt is enabled (register 1 bit 0 for the timer, bit 1 for the alarm)."""
        self._timer(); self._alarm()
        return bool(self.regs[1] & 0x04 and self.regs[1] & 0x01) or bool(self.regs[1] & 0x08 and self.regs[1] & 0x02)

    def start(self, reading):
        self.first = not reading
        self._timer(); self._alarm()
        if reading: self._load()

    def time(self):
        return self.now() + self.offset

    def _load(self):
        t = time.localtime(self.time())
        self.regs[2:9] = bytes([bcd(t.tm_sec), bcd(t.tm_min), bcd(t.tm_hour), bcd(t.tm_mday), (t.tm_wday + 1) % 7,
                                bcd(t.tm_mon), bcd(t.tm_year % 100)])

    def write(self, b):
        if self.first:
            self.ptr = b & 15; self.first = False
        else:
            self.regs[self.ptr] = b
            if self.ptr in (0x0e, 0x0f): self.timer_from = self.now()
            if 2 <= self.ptr <= 8: self.setting = True
            self.ptr = (self.ptr + 1) & 15
        return True

    def read(self):
        b = self.regs[self.ptr]; self.ptr = (self.ptr + 1) & 15
        return b

    def stop(self):
        if not self.setting: return
        self.setting = False                    # the firmware set the time: keep it as an offset to the toy clock
        r = self.regs
        unbcd = lambda v: (v >> 4) * 10 + (v & 15)
        try:
            t = time.mktime((2000 + unbcd(r[8]), unbcd(r[7] & 0x1f), unbcd(r[5] & 0x3f), unbcd(r[4] & 0x3f), unbcd(r[3] & 0x7f),
                             unbcd(r[2] & 0x7f), 0, 0, -1))
        except (ValueError, OverflowError):
            return
        self.offset = t - self.now()
        self.alarm_checked = None



class Power:
    """The toy's power switch. The firmware switches the toy off by raising port 4 bit 10 (0x4001C000; it then keeps
    toggling it until the power is gone). It does that about 25 s after the last button press, having saved its state.
    A button, the shutter or the clock chip's interrupt pin switches the power on again and the chip starts from reset."""
    def __init__(self, pix):
        self.pix = pix
        self.on = True
        self.offs = 0               # times the toy switched itself off
        pix.wr_hooks[0x4001c000] = self._write

    def _write(self, addr, size, value):
        w = addr & ~3; sh = 8 * (addr & 3); mask = ((1 << (8 * size)) - 1) << sh
        v = (self.pix.io.get(w, 0) & ~mask) | ((value << sh) & mask)
        self.pix.io[w] = v
        if v & 0x400 and self.on:
            self.on = False; self.offs += 1
            self.pix.dll.arm_stop()


class CameraSensor:
    """The camera chip on I2C bus 0, address 0x21: a GalaxyCore GC0308 by its ID (register 0 reads 0x9B) and its reset
    sequence (0xFE = 0x80, 0xFE = 0). Only its register file is modelled (first byte written = register number): the
    picture comes from the sensor interface, not from here. `ids` are registers that read a fixed value."""
    def __init__(self):
        self.regs = {}
        self.ids = {0x00: 0x9b}
        self.ptr = 0
        self.first = False
        self.reads = []             # register numbers read, in order (what the firmware checks)
        self.writes = []            # (register, value) in order

    def start(self, reading):
        self.first = not reading

    def write(self, b):
        if self.first:
            self.ptr = b; self.first = False
        else:
            self.regs[self.ptr] = b
            if len(self.writes) < 2000: self.writes.append((self.ptr, b))
            self.ptr = (self.ptr + 1) & 0xff
        return True

    def read(self):
        if len(self.reads) < 2000: self.reads.append(self.ptr)
        v = self.ids.get(self.ptr, self.regs.get(self.ptr, 0))
        self.ptr = (self.ptr + 1) & 0xff
        return v

    def stop(self): pass


CAM_W, CAM_H = 320, 240        # what the firmware asks of the sensor: 640 x 480 window, halved (page 1 0x53/0x54)
CAM_FPS = 30                    # frames the sensor sends per second: a guess
CAM_LINES = 250                 # line periods per sensor frame, blanking included: a guess


def yuyv(picture, w=CAM_W, h=CAM_H):
    """A picture (a PIL image, or the name of a picture file) as the sensor sends it: w x h, Y Cb Y Cr bytes (the
    GC0308's output format 2, which the firmware selects with register 0x24 = 0xA2), full-range BT.601."""
    import numpy as np
    from PIL import Image
    img = picture if hasattr(picture, 'convert') else Image.open(picture)
    img = img.convert('RGB').resize((w, h))
    rgb = np.asarray(img, dtype=np.float32)
    r, g, b = rgb[..., 0], rgb[..., 1], rgb[..., 2]
    y = 0.299 * r + 0.587 * g + 0.114 * b
    cb = 128 + (b - y) * 0.564
    cr = 128 + (r - y) * 0.713
    out = np.empty((h, w * 2), np.uint8)
    out[:, 0::2] = np.clip(y + 0.5, 0, 255)
    out[:, 1::4] = np.clip((cb[:, 0::2] + cb[:, 1::2]) / 2 + 0.5, 0, 255)
    out[:, 3::4] = np.clip((cr[:, 0::2] + cr[:, 1::2]) / 2 + 0.5, 0, 255)
    return out.tobytes()


def test_picture(w=CAM_W, h=CAM_H):
    """A picture to point the camera at: a colour gradient with a white circle and a black arrow pointing up and left."""
    from PIL import Image, ImageDraw
    img = Image.new('RGB', (w, h))
    px = img.load()
    for y in range(h):
        for x in range(w):
            px[x, y] = (x * 255 // (w - 1), y * 255 // (h - 1), 255 - x * 255 // (w - 1))
    d = ImageDraw.Draw(img)
    d.ellipse((w // 2 - 50, h // 2 - 50, w // 2 + 50, h // 2 + 50), fill=(255, 255, 255))
    d.polygon([(w // 2 - 30, h // 2 - 30), (w // 2 + 10, h // 2 - 30), (w // 2 - 30, h // 2 + 10)], fill=(0, 0, 0))
    d.line((w // 2 - 30, h // 2 - 30, w // 2 + 30, h // 2 + 30), fill=(0, 0, 0), width=12)
    return img


class Capture:
    """The camera (sensor) interface at 0x40025000, interrupts 10 and 11. Worked out from the firmware's driver
    (0x1006BC0C..0x1006C12C) and checked by running it; how the real block counts lines is a guess that the driver fits.
    +0 CTRL: bit 15 on; bit 12 = strip mode (the only one used); bit 9 = 8 lines per strip (0 = 16); bits 7:5 'buffer
      full' flags of a three-buffer mode that is not used (read 0 here). The rest is set from the driver's settings.
    +4 where the next line goes. +0x10 width in pixels (0x140). Its DMA (channel 5) is at +0x110: +4 the frame's length in
      bytes (0x25800 = 320 x 240 x 2), +8 bit 0 = running.
    Each line of the sensor (Y Cb Y Cr, 2 bytes a pixel) is stored and raises interrupt 11; the firmware counts them and
    every 8 lines hands the strip on and points +4 at the other half of a 2 x 0x1400-byte buffer. With 8-line strips (bit 9,
    always set) a strip holds Y Cb Cr 4:2:2 MCUs (`_line`; README "Download codes"), else the lines one after another. When the DMA's
    length is done, bit 0 of +0x118 drops and interrupt 10 says the frame is complete; the firmware starts it again.
    Lines arrive at CAM_FPS frames a second, through `run`, which `frame` uses instead of `pix.run` while this is on."""
    def __init__(self, pix, picture=None):
        self.pix = pix
        self.regs = {}
        self.ptr = 0                # where the next line goes
        self.line = 0               # line of the sensor frame being sent
        self.frame_at = None        # cycle at which the last sensor frame started
        self.started = None         # start of the frame being sent (None = not started yet)
        self.frames = 0             # frames delivered
        self.set_picture(picture if picture is not None else test_picture())

    def set_picture(self, picture):
        """What the camera sees from now on: a PIL image or a picture file (any size; it is stretched to 320 x 240)."""
        self.data = yuyv(picture)

    def read(self, off, size):
        return self.regs.get(off, 0)

    def write(self, off, size, v):
        if off == 4: self.ptr = v
        if off == 0x118 and v & 1 and not self.regs.get(0x118, 0) & 1:
            self.line = 0; self.started = None
        self.regs[off] = v

    def on(self):
        return bool(self.regs.get(0, 0) & 0x8000 and self.regs.get(0x118, 0) & 1)

    def _line(self):
        n = (self.regs.get(0x10, 0) or CAM_W) * 2
        a = self.line * n
        if a + n <= len(self.data):
            if self.regs.get(0, 0) & 0x200 and not n % 32:
                # 8-line strips (+0 bit 9) are stored as Y Cb Cr 4:2:2 MCUs, as the JPEG blocks take them (README
                # "Download codes": the firmware's code reader reads the strips so): line r of the strip gives row r of
                # each 16 x 8 piece's four 8 x 8 blocks (Y left, Y right, Cb, Cr) at piece * 256 + block * 64 + r * 8
                base = self.ptr - (self.line & 7) * n; r8 = (self.line & 7) * 8; ln = self.data[a:a + n]
                for p in range(n // 32):
                    q = ln[32 * p:32 * p + 32]; at = base + 256 * p + r8
                    self.pix.write(at, q[0:16:2]); self.pix.write(at + 64, q[16:32:2])
                    self.pix.write(at + 128, q[1:32:4]); self.pix.write(at + 192, q[3:32:4])
            else: self.pix.write(self.ptr, self.data[a:a + n])
        self.ptr += n; self.line += 1
        self.pix.dll.arm_irq(11, 1)
        if self.line * n >= self.regs.get(0x114, 0):
            self.regs[0x118] = self.regs.get(0x118, 0) & ~1
            self.frames += 1; self.line = 0; self.started = None
            self.pix.dll.arm_irq(10, 1)

    def _due(self, now):
        """Cycle at which the next line is due. A frame starts on the sensor's own frame clock, so one that is armed
        late waits for the next frame start."""
        period = cpu_hz(self.pix) // (CAM_FPS * CAM_LINES)
        if self.started is None:
            whole = period * CAM_LINES
            t = self.frame_at if self.frame_at is not None else now
            if t < now: t += -(-(now - t) // whole) * whole
            self.frame_at = self.started = t
        return self.started + self.line * period

    def run(self, cycles):
        """Runs the CPU for `cycles`, sending the sensor's lines on time while the interface is on."""
        pix = self.pix
        end = pix.dll.arm_cycles() + cycles
        while True:
            now = pix.dll.arm_cycles()
            if now >= end: return 0
            due = self._due(now) if self.on() else None
            if due is None or due >= end: return pix.run(end - now)
            if due > now:
                why = pix.run(due - now)
                if why: return why
            if self.on(): self._line()


class Scaler:
    """The picture scaler at 0x40026000 (interrupts 50 and 51, shared with the blocks at 0x40027000 and 0x40028000).
    Worked out from the firmware's driver (0x1006C158..0x1006C71C, 0x10072E00); what the block does to the pixels is
    a guess that fits how the firmware uses the result.
    +0 CTRL: bit 15 on (the firmware clears it to stop and waits for it to read 0); bits 13:12 mode (2 = from the camera,
      Y Cb Y Cr in; 3 = RGB565 to Y Cb Cr for the JPEG encoder, `_mode3`). +0x18 / +0x1C: low and high halves of where the input is read from.
    +0x28 input line length in pixels; +0x2C / +0x30 output width and height (192 x 144); +0x50 / +0x54 input width and
    height (320 x 240); +0x48 / +0x4C = 128 x input / output (0xD5); +0x58 / +0x5C = 0x60 x 0x48, meaning not known.
    DMA channel 6 at +0x100 feeds the input (+4 length, +8 bit 0 start): one 8-line strip (0x1400 bytes, in MCU order:
    `mcu_strip`) at a time, and interrupt 50 says it has been taken. Channel 7 at +0x110 takes the output (+0 address, +4 length): 0xC00 bytes =
    8 lines of 192 RGB565 pixels, little-endian; interrupt 51 says they are there. An output strip is finished only once
    enough input has come in for it."""
    def __init__(self, pix):
        self.pix = pix
        self.regs = {}
        self.inp = bytearray()      # input received this frame
        self.out_line = 0           # next output line
        self.pending = None         # (address, length) of an output transfer waiting for input
        self.frames = 0
        self.m3_in = None           # mode 3: (address, length) of the RGB565 input taken, not yet converted
        self.m3_out = None          # mode 3: (address, length) of an output transfer waiting for input
        self.m3_strips = 0          # mode 3: strips converted

    def read(self, off, size):
        return self.regs.get(off, 0)

    def write(self, off, size, v):
        if off == 0 and v & 0x8000 and not self.regs.get(0, 0) & 0x8000:
            self.inp = bytearray(); self.out_line = 0; self.pending = None; self.m3_in = self.m3_out = None
        if off == 0 and self.regs.get(0, 0) & 0x40 and not v & 0x40:
            # bit 6 dropping (the driver's set-up does it before it waits for channel 7 to be free) ends an output
            # transfer still waiting for input: one is left when the camera stops mid-frame (README "The C machine")
            self.inp = bytearray(); self.out_line = 0; self.pending = None; self.m3_in = self.m3_out = None
            self.regs[0x118] = self.regs.get(0x118, 0) & ~1
        self.regs[off] = v
        if self.regs.get(0, 0) >> 12 & 3 == 3 and off in (0x108, 0x118) and v & 1:
            self._mode3(off)
            return
        if self.regs.get(0, 0) & 0x3040 == 0x2000 and off in (0x108, 0x118) and v & 1:
            self._plain(off)
            return
        if off == 0x108 and v & 1:
            src = (self.regs.get(0x18, 0) & 0xffff) | (self.regs.get(0x1c, 0) & 0xffff) << 16
            self.inp += mcu_strip(self.pix.mem(src, self.regs.get(0x104, 0)) or b'')
            self.regs[0x108] = v & ~1
            self.pix.dll.arm_irq(50, 1)
            if self.pending: self._output()
        elif off == 0x118 and v & 1:
            self.pending = (self.regs.get(0x110, 0), self.regs.get(0x114, 0))
            self._output()

    def _output(self):
        import numpy as np
        dst, n = self.pending
        iw = self.regs.get(0x50, 0) or CAM_W; ih = self.regs.get(0x54, 0) or CAM_H
        ow = self.regs.get(0x2c, 0) or 192; oh = self.regs.get(0x30, 0) or 144
        lines = max(1, n // (2 * ow))
        last = min(self.out_line + lines, oh)
        need = min(ih, -(-last * ih // oh))                     # input lines this output strip draws on
        if len(self.inp) < need * iw * 2: return                # wait for more input
        ys = np.arange(self.out_line, last) * ih // oh
        xs = np.arange(ow) * iw // ow
        src = np.frombuffer(bytes(self.inp[:need * iw * 2]), np.uint8).reshape(need, iw * 2)[ys]
        y = src[:, 0::2].astype(np.float32)[:, xs]
        cb = src[:, 1::4].astype(np.float32)[:, xs // 2] - 128
        cr = src[:, 3::4].astype(np.float32)[:, xs // 2] - 128
        out = _yuv565(y, cb, cr)
        self.pix.write(dst, out[:n] + bytes(max(0, n - len(out))))
        self.out_line = last
        self.pending = None
        self.regs[0x118] = self.regs.get(0x118, 0) & ~1
        self.pix.dll.arm_irq(51, 1)
        if self.out_line >= oh: self.frames += 1

    def _plain(self, off):
        """Mode 2 without scaling (+0 bits 13:12 = 2, bit 6 clear: the album's 0xE100, or 0xE1B0 after the camera; the
        camera's 0xE1F0 scales). The driver's set-up (0x1006C370) clears bit 6 and sets bits 6, 5, 4 only when it scales;
        it never clears bits 7, 5, 4, so they stay from the camera and do not say "scale". Bit 6 does.
        Y Cb Y Cr to RGB565, pixel for pixel, as `_output` converts. Channel 6's transfer (source +0x18 / +0x1C, length
        +0x104; MCU order, `mcu_strip`) is copied in at once and taken (interrupt 50): the decoder writes its next strip into the same buffer
        right after. Channel 7's transfer (+0x110, +0x114) takes as many input bytes as it writes, oldest first, once
        they are there, then stops and raises interrupt 51. At most CAM_BYTES of input wait (more is dropped)."""
        r = self.regs
        if off == 0x108:
            src = (r.get(0x18, 0) & 0xffff) | (r.get(0x1c, 0) & 0xffff) << 16
            n = r.get(0x104, 0)
            k = min(n, max(0, CAM_W * CAM_H * 2 - len(self.inp)))
            self.inp += mcu_strip(self.pix.mem(src, n) or bytes(n))[:k]
            r[0x108] = r[0x108] & ~1
            self.pix.dll.arm_irq(50, 1)
        else:
            self.pending = (r.get(0x110, 0), r.get(0x114, 0))
        if self.pending is None or len(self.inp) < self.pending[1]: return
        import numpy as np
        dst, n = self.pending
        self.pending = None
        src = np.frombuffer(bytes(self.inp[:n // 4 * 4]), np.uint8).reshape(-1, 4)
        del self.inp[:n]
        y = src[:, 0::2].astype(np.float32)
        cb = src[:, 1:2].astype(np.float32) - 128
        cr = src[:, 3:4].astype(np.float32) - 128
        out = _yuv565(y, cb, cr)
        self.pix.write(dst, out + bytes(n - len(out)))
        r[0x118] = r.get(0x118, 0) & ~1
        self.pix.dll.arm_irq(51, 1)

    def _mode3(self, off):
        """Mode 3 (+0 bits 13:12 = 3): colour conversion for the JPEG encoder (README "Taking a photo"). Channel 6's
        transfer (+0x100 address, +0x104 length) is RGB565 input, lines of +0x28 pixels; it is taken at once (interrupt 50)
        and read when the output is made. Channel 7's transfer (+0x114 length; its address +0x110 is 0, the output goes
        to +0x20 / +0x24) makes, once there is input, the same picture in Y Cb Cr 4:2:2 in the encoder's order and
        raises interrupt 51."""
        r = self.regs
        if off == 0x108:
            self.m3_in = (r.get(0x100, 0), r.get(0x104, 0))
            r[0x108] &= ~1
            self.pix.dll.arm_irq(50, 1)
        else:
            self.m3_out = ((r.get(0x20, 0) & 0xffff) | (r.get(0x24, 0) & 0xffff) << 16, r.get(0x114, 0))
        if self.m3_in is None or self.m3_out is None: return
        (src, n_in), (dst, n) = self.m3_in, self.m3_out
        self.m3_in = self.m3_out = None
        out = rgb565_to_mcus(self.pix.mem(src, n_in) or bytes(n_in), r.get(0x28, 0) or 128)
        self.pix.write(dst, out[:n] + bytes(max(0, n - len(out))))
        r[0x118] &= ~1
        self.m3_strips += 1
        self.pix.dll.arm_irq(51, 1)


def mcu_strip(data):
    """Scaler mode 2's input as it comes in (channel 6): a transfer of 16 w bytes (w a multiple of 16) is one 8-line
    strip of w pixels in Y Cb Cr 4:2:2 MCU order (per 16 x 8 piece 64 Y left, 64 Y right, 64 Cb, 64 Cr, each block row
    by row: what the camera interface and the JPEG decoder write). Returned as raster lines of Y Cb Y Cr. Other lengths
    are taken as they are (not seen)."""
    n = len(data)
    if not n or n % 256: return data
    w = n // 16
    out = bytearray(n)
    for p in range(w // 16):
        b = data[256 * p:256 * p + 256]
        for r in range(8):
            o = r * 2 * w + 32 * p
            out[o:o + 16:2] = b[8 * r:8 * r + 8]; out[o + 16:o + 32:2] = b[64 + 8 * r:72 + 8 * r]
            out[o + 1:o + 32:4] = b[128 + 8 * r:136 + 8 * r]; out[o + 3:o + 32:4] = b[192 + 8 * r:200 + 8 * r]
    return bytes(out)


def _yuv565(y, cb, cr):
    """The scaler's colour conversion (numpy float32: y, and cb and cr less 128, broadcast together) to little-endian
    RGB565 bytes, row by row."""
    import numpy as np
    r = np.clip(y + 1.402 * cr, 0, 255).astype(np.uint16)
    g = np.clip(y - 0.344 * cb - 0.714 * cr, 0, 255).astype(np.uint16)
    b = np.clip(y + 1.772 * cb, 0, 255).astype(np.uint16)
    px = (r >> 3) << 11 | (g >> 2) << 5 | b >> 3
    return px.astype('<u2').tobytes()


def rgb565_to_mcus(data, w):
    """Scaler mode 3's conversion: RGB565 lines (little-endian, w pixels each) to Y Cb Cr in the encoder's order: for
    each band of 8 lines, for each 16 x 8 piece left to right, 64 Y of its left half, 64 Y of its right half, 64 Cb, 64
    Cr, each block row by row. RGB565 widens to 8 bits by repeating its top bits; Y = (77 R + 150 G + 29 B + 128) >> 8;
    Cb and Cr from the sum of two neighbouring pixels: (-43 R - 85 G + 128 B + 256) >> 9 and (128 R - 107 G - 21 B +
    256) >> 9, plus 128, at most 255 (shifts round down). A band or piece that is not whole is left out."""
    lines = len(data) // (2 * w) if w else 0
    out = bytearray()
    for band in range(lines // 8):
        rgb = []
        for y in range(8):
            row = data[2 * w * (band * 8 + y):2 * w * (band * 8 + y + 1)]
            line = []
            for x in range(w):
                v = row[2 * x] | row[2 * x + 1] << 8
                r, g, b = v >> 11, v >> 5 & 63, v & 31
                line.append((r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2))
            rgb.append(line)
        for m in range(w // 16):
            x0 = 16 * m
            for half in (0, 8):
                for y in range(8):
                    for x in range(8):
                        R, G, B = rgb[y][x0 + half + x]
                        out.append((77 * R + 150 * G + 29 * B + 128) >> 8)
            cb = bytearray(); cr = bytearray()
            for y in range(8):
                for x in range(8):
                    R0, G0, B0 = rgb[y][x0 + 2 * x]; R1, G1, B1 = rgb[y][x0 + 2 * x + 1]
                    R, G, B = R0 + R1, G0 + G1, B0 + B1
                    cb.append(min(255, (-43 * R - 85 * G + 128 * B + 256 + 65536) >> 9))
                    cr.append(min(255, (128 * R - 107 * G - 21 * B + 256 + 65536) >> 9))
            out += cb + cr
    return bytes(out)


# ---------------------------------------------------------------- JPEG (the encoder at 0x40027000)

# zigzag position -> natural (row-major) index
ZIGZAG = (0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21,
          28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54,
          47, 55, 62, 63)

# The standard Huffman tables (ITU T.81 Annex K.3), the ones the firmware's own header lists: (bits, values)
_HUFF = {
    'dc0': ((0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0), bytes(range(12))),
    'dc1': ((0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0), bytes(range(12))),
    'ac0': ((0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d), bytes.fromhex(
        '01020300041105122131410613516107227114328191a1082342b1c11552d1f02433627282090a161718191a25262728292a3435363738393a'
        '434445464748494a535455565758595a636465666768696a737475767778797a838485868788898a92939495969798999aa2a3a4a5a6a7a8'
        'a9aab2b3b4b5b6b7b8b9bac2c3c4c5c6c7c8c9cad2d3d4d5d6d7d8d9dae1e2e3e4e5e6e7e8e9eaf1f2f3f4f5f6f7f8f9fa')),
    'ac1': ((0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77), bytes.fromhex(
        '000102031104052131061241510761711322328108144291a1b1c109233352f0156272d10a162434e125f11718191a262728292a3536'
        '3738393a434445464748494a535455565758595a636465666768696a737475767778797a82838485868788898a92939495969798999aa2a3'
        'a4a5a6a7a8a9aab2b3b4b5b6b7b8b9bac2c3c4c5c6c7c8c9cad2d3d4d5d6d7d8d9dae2e3e4e5e6e7e8e9eaf2f3f4f5f6f7f8f9fa')),
}


def _codes(bits, vals):
    """Symbol -> (code, length) of a canonical Huffman table (T.81 Annex C)."""
    out = {}; code = 0; k = 0
    for length in range(1, 17):
        for _ in range(bits[length - 1]):
            out[vals[k]] = (code, length); code += 1; k += 1
        code <<= 1
    return out


HUFF_CODES = {k: _codes(*v) for k, v in _HUFF.items()}


def _descale(x, n): return (x + (1 << (n - 1))) >> n


def fdct_islow(d):
    """The forward DCT of 64 samples (already less 128, row by row), in place: the IJG "islow" integer DCT (jfdctint.c,
    13-bit constants, 2 extra bits in the first pass). The results are 8 times the true DCT."""
    CB, PB = 13, 2
    for p in range(2):
        for i in range(8):
            o, s = (8 * i, 1) if p == 0 else (i, 8)
            d0, d1, d2, d3, d4, d5, d6, d7 = (d[o + s * k] for k in range(8))
            t0 = d0 + d7; t7 = d0 - d7; t1 = d1 + d6; t6 = d1 - d6
            t2 = d2 + d5; t5 = d2 - d5; t3 = d3 + d4; t4 = d3 - d4
            t10 = t0 + t3; t13 = t0 - t3; t11 = t1 + t2; t12 = t1 - t2
            if p == 0:
                d[o] = (t10 + t11) << PB; d[o + 4 * s] = (t10 - t11) << PB; sh = CB - PB
            else:
                d[o] = _descale(t10 + t11, PB); d[o + 4 * s] = _descale(t10 - t11, PB); sh = CB + PB
            z1 = (t12 + t13) * 4433
            d[o + 2 * s] = _descale(z1 + t13 * 6270, sh)
            d[o + 6 * s] = _descale(z1 - t12 * 15137, sh)
            z1 = t4 + t7; z2 = t5 + t6; z3 = t4 + t6; z4 = t5 + t7
            z5 = (z3 + z4) * 9633
            t4 *= 2446; t5 *= 16819; t6 *= 25172; t7 *= 12299
            z1 *= -7373; z2 *= -20995; z3 = z3 * -16069 + z5; z4 = z4 * -3196 + z5
            d[o + 7 * s] = _descale(t4 + z1 + z3, sh)
            d[o + 5 * s] = _descale(t5 + z2 + z4, sh)
            d[o + 3 * s] = _descale(t6 + z2 + z3, sh)
            d[o + 1 * s] = _descale(t7 + z1 + z4, sh)
    return d


class JpegEncoder:
    """The JPEG encoder at 0x40027000 (interrupts 55 and 56), worked out from the firmware's driver (0x1006E448 ..
    0x1006E914) and its photo routine (0x1004719A); README "Taking a photo" has the registers. What it computes is a
    baseline JPEG scan; the real block's DCT and rounding are not known, so this is one correct encoder (integer only).
    It makes only the entropy-coded data and FF D9: the firmware writes the header (SOF 4:2:2, the standard Huffman
    tables, DRI 0) in front of the output buffer itself, with the quantization tables it also gives the block.
    Input arrives through channel 8 (+0x100) in 256-byte MCUs of Y Cb Cr 4:2:2 (scaler mode 3's output) and is encoded
    at once, an MCU at a time, as long as there is room in channel 9's (+0x110) output transfer. When channel 8's input
    is all encoded it stops and interrupt 55 says so; when channel 9's buffer is full it stops (+0x114 then reads the
    bytes written) and interrupt 56 says so. With +0 bit 10 (last input) set and no input left, the scan is finished: the
    bits are padded with 1s, FF D9 follows, and once that is written +4 bit 15 says done (channel 9 stops, +0x114 = the
    bytes written into its buffer)."""
    def __init__(self, pix):
        self.pix = pix
        self.regs = {}
        self.table = bytearray(128)    # quantization: 64 for Y, 64 for Cb and Cr, in zigzag order (written through +0x10)
        self.tpos = 0
        self.out = None                 # (address, length) of channel 9's buffer; self.written = bytes into it
        self.written = 0
        self._reset()
        self.encoded = 0                # photos finished

    def _reset(self):
        self.dc = [0, 0, 0]
        self.bits = self.nbits = 0
        self.fifo = bytearray()         # output made but not yet written (at most one MCU's and the end)
        self.inp = None                 # (address, length) of channel 8's input; self.pos = bytes of it encoded
        self.pos = 0
        self.finished = self.done = False
        self.mcus = 0

    def read(self, off, size):
        return self.regs.get(off, 0)

    def write(self, off, size, v):
        r = self.regs
        old = r.get(off, 0)
        if off == 0x10:
            if r.get(0, 0) & 0x800:
                self.table[self.tpos & 127] = v & 0xff; self.tpos += 1
            r[off] = v
            return
        r[off] = v
        if off == 0:
            if v & 0x800 and not old & 0x800: self.tpos = 0
            if v & 0x8000 and not old & 0x8000:
                self._reset()
                r[4] = r.get(4, 0) & ~0x8000
        elif off == 0x108:
            if not v & 1: return
            self.inp = (r.get(0x100, 0), r.get(0x104, 0)); self.pos = 0
        elif off == 0x118:
            if not v & 1: return
            self.out = (r.get(0x110, 0), r.get(0x114, 0)); self.written = 0
        else:
            return
        self._step()

    def _step(self):
        r = self.regs
        while True:
            self._drain()
            if self.fifo: return
            if self.finished:
                if not self.done:
                    self.done = True; self.encoded += 1
                    r[4] = r.get(4, 0) | 0x8000
                    if r.get(0x118, 0) & 1:
                        r[0x114] = self.written; r[0x118] &= ~1
                return
            if not r.get(0, 0) & 0x8000: return
            if self.inp is not None:
                a, n = self.inp
                if self.pos + 256 <= n:
                    self._mcu(self.pix.mem(a + self.pos, 256) or bytes(256)); self.pos += 256
                    continue
                self.inp = None
                r[0x108] = r.get(0x108, 0) & ~1
                self.pix.dll.arm_irq(55, 1)
                continue
            if r.get(0, 0) & 0x400:
                if self.nbits: self._put((1 << (8 - self.nbits)) - 1, 8 - self.nbits)
                self.fifo += b'\xff\xd9'
                self.finished = True
                continue
            return

    def _drain(self):
        r = self.regs
        if not self.fifo or self.out is None or not r.get(0x118, 0) & 1: return
        a, n = self.out
        k = min(len(self.fifo), n - self.written)
        if k > 0:
            self.pix.write(a + self.written, bytes(self.fifo[:k]))
            del self.fifo[:k]; self.written += k
        if self.written >= n:
            r[0x114] = self.written; r[0x118] &= ~1
            self.pix.dll.arm_irq(56, 1)

    def _put(self, code, size):
        self.bits = self.bits << size | code & ((1 << size) - 1); self.nbits += size
        while self.nbits >= 8:
            b = self.bits >> (self.nbits - 8) & 0xff
            self.fifo.append(b)
            if b == 0xff: self.fifo.append(0)
            self.nbits -= 8
        self.bits &= (1 << self.nbits) - 1

    def _mcu(self, data):
        for blk, comp in ((0, 0), (1, 0), (2, 1), (3, 2)):
            d = [b - 128 for b in data[64 * blk:64 * blk + 64]]
            fdct_islow(d)
            q = self.table[64 if comp else 0:128 if comp else 64]
            zz = []
            for k in range(64):
                c = d[ZIGZAG[k]]; qv = (q[k] or 1) << 3
                zz.append(-((-c + (qv >> 1)) // qv) if c < 0 else (c + (qv >> 1)) // qv)
            t = 1 if comp else 0
            dc, ac = HUFF_CODES['dc%d' % t], HUFF_CODES['ac%d' % t]
            diff = max(-2047, min(2047, zz[0] - self.dc[comp])); self.dc[comp] = zz[0]
            m = abs(diff); nb = m.bit_length()
            self._put(*dc[nb])
            if nb: self._put(diff if diff >= 0 else diff - 1, nb)
            run = 0
            for k in range(1, 64):
                c = zz[k]
                if not c: run += 1; continue
                while run > 15: self._put(*ac[0xf0]); run -= 16
                c = max(-1023, min(1023, c)); m = abs(c); nb = m.bit_length()
                self._put(*ac[run << 4 | nb]); self._put(c if c >= 0 else c - 1, nb)
                run = 0
            if run: self._put(*ac[0])
        self.mcus += 1


# ---------------------------------------------------------------- JPEG (the decoder at 0x40028000)

def _dec_table(bits, vals):
    """T.81 F.2.2.3: per code length L (1..16) the smallest code, the largest (-1: none) and where its values start."""
    mincode, maxcode, valptr = [0] * 17, [-1] * 17, [0] * 17
    code = k = 0
    for length in range(1, 17):
        n = bits[length - 1]
        if n:
            valptr[length], mincode[length] = k, code
            code += n; k += n
            maxcode[length] = code - 1
        code <<= 1
    return mincode, maxcode, valptr, vals


HUFF_DEC = {k: _dec_table(*v) for k, v in _HUFF.items()}


def _idct_1d(d, sh):
    """One pass of the IJG "islow" inverse DCT (jidctint.c, 13-bit constants): 8 values in, 8 out, descaled by sh."""
    z2, z3 = d[2], d[6]
    z1 = (z2 + z3) * 4433
    t2 = z1 - z3 * 15137
    t3 = z1 + z2 * 6270
    t0 = (d[0] + d[4]) << 13
    t1 = (d[0] - d[4]) << 13
    t10, t13, t11, t12 = t0 + t3, t0 - t3, t1 + t2, t1 - t2
    o0, o1, o2, o3 = d[7], d[5], d[3], d[1]
    z1, z2, z3, z4 = o0 + o3, o1 + o2, o0 + o2, o1 + o3
    z5 = (z3 + z4) * 9633
    o0 *= 2446; o1 *= 16819; o2 *= 25172; o3 *= 12299
    z1 *= -7373; z2 *= -20995; z3 = z3 * -16069 + z5; z4 = z4 * -3196 + z5
    o0 += z1 + z3; o1 += z2 + z4; o2 += z2 + z3; o3 += z1 + z4
    r = 1 << (sh - 1)
    return ((t10 + o3 + r) >> sh, (t11 + o2 + r) >> sh, (t12 + o1 + r) >> sh, (t13 + o0 + r) >> sh,
            (t13 - o0 + r) >> sh, (t12 - o1 + r) >> sh, (t11 - o2 + r) >> sh, (t10 - o3 + r) >> sh)


def idct_islow(c):
    """The inverse DCT of 64 dequantized coefficients (natural order) to 64 samples 0..255, row by row: the IJG "islow"
    integer IDCT (jidctint.c: columns first, descaled by 11 so 2 extra bits stay; then rows, descaled by 18; a descale
    adds half and shifts right, rounding down), plus 128, clamped to 0..255. Exact integer arithmetic: the C machine does
    the same in 64 bits, which no input can overflow (coefficients are at most 32767 x 255)."""
    ws = [0] * 64
    for x in range(8):
        col = _idct_1d([c[8 * k + x] for k in range(8)], 11)
        for k in range(8): ws[8 * k + x] = col[k]
    out = []
    for y in range(8):
        for v in _idct_1d(ws[8 * y:8 * y + 8], 18):
            v += 128
            out.append(0 if v < 0 else 255 if v > 255 else v)
    return out


class _Underflow(Exception): pass      # the input given so far ends inside what is being decoded
class _Marker(Exception): pass         # the entropy-coded data ran into a marker


JDEC_IN = 4096                          # the decoder's input buffer: entropy-coded bytes taken and not yet read


class JpegDecoder:
    """The JPEG decoder at 0x40028000 (interrupts 13 and 14), worked out from the firmware's driver (0x1006DC88 ..
    0x1006E440) and its album (0x10047648); README "The album". A baseline Huffman decoder with the standard tables
    (T.81 Annex K.3, the encoder's), dequantization with the tables written through +0x10, the IJG islow inverse DCT, and
    output of Y Cb Y Cr 4:2:2 strips. The firmware parses the header itself and never gives the picture's size: the
    width comes from the output transfer's length (a strip is 8 lines x width x 2 bytes), the end from the FF D9 in the
    data. What the real block does inside (its IDCT, its buffers) is not known; this is one correct decoder.
    +0: bit 15 on (a rising edge starts a picture: predictions, input, status cleared), bit 12 sampling (1 = 4:2:2; 0 =
    4:2:0 is not modelled: error), bit 11 table port open, bits 7:0 = 0x20 (not looked at). +4: bit 15 done, bit 0 error.
    +0x10 the quantization table port: 128 bytes, Y then chroma, zigzag order. +0x14 bits 5:4 not looked at.
    Channel 10 (+0x100 address, +0x104 length, +0x108 bit 0 start): entropy-coded data. A transfer is taken (bit 0
    cleared, interrupt 13) as soon as the input buffer (JDEC_IN bytes) has room for it; the bit position carries over.
    Channel 11 (+0x110 address, +0x114 length, +0x118 bit 0 start): one strip, one MCU row. It is written when the input
    holds the whole row and shows what follows it; then bit 0 is cleared and interrupt 14 raised. A row followed by a
    marker other than RSTn (normally FF D9) is the last: +4 bit 15 is set before interrupt 14, so the firmware's
    interrupt 50 handler does not start channel 11 again. Data that runs into a marker inside an MCU: that MCU and the
    rest of its row are grey (all coefficients 0) and the row is the last. RSTn between MCUs resets the predictions.
    An invalid Huffman code (16 bits matching nothing) decodes as symbol 0. All of it happens in the register write
    that makes it possible, as with the encoder."""
    def __init__(self, pix):
        self.pix = pix
        self.regs = {}
        self.table = bytearray(128)
        self.tpos = 0
        self.decoded = 0                # pictures finished (done) since power-up
        self.strips = 0                 # strips written since power-up
        self._reset()

    def _reset(self):
        self.buf = bytearray()          # input taken and not yet read: self.buf[self.bp:]
        self.bp = 0
        self.cur = self.nb = 0          # the byte being read and its bits left
        self.dc = [0, 0, 0]
        self.marker = False             # the data ran into a marker
        self.inp = None                 # channel 10's transfer waiting for room: (address, length)
        self.out = None                 # channel 11's strip being made: (address, length)
        self.mx = 0                     # MCUs of the strip made
        self.done = self.error = False

    def read(self, off, size):
        return self.regs.get(off, 0)

    def write(self, off, size, v):
        r = self.regs
        old = r.get(off, 0)
        if off == 0x10:
            if r.get(0, 0) & 0x800:
                self.table[self.tpos & 127] = v & 0xff; self.tpos += 1
            r[off] = v
            return
        r[off] = v
        if off == 0:
            if v & 0x800 and not old & 0x800: self.tpos = 0
            if v & 0x8000 and not old & 0x8000:
                self._reset()
                r[4] = r.get(4, 0) & ~0x8001
                if not v & 0x1000:              # 4:2:0 is not modelled
                    self.error = True; r[4] |= 1
        elif off == 0x108:
            self.inp = (r.get(0x100, 0), r.get(0x104, 0)) if v & 1 else None
        elif off == 0x118:
            if v & 1: self.out = (r.get(0x110, 0), r.get(0x114, 0)); self.mx = 0
            else: self.out = None
        else:
            return
        self._step()

    def _take(self):
        """Channel 10's transfer into the input buffer, if it fits (all of it, or as much as fits an empty buffer)."""
        r = self.regs
        if self.inp is None or not r.get(0, 0) & 0x8000: return
        a, n = self.inp
        left = len(self.buf) - self.bp
        if left and left + n > JDEC_IN: return
        n = min(n, JDEC_IN - left)
        del self.buf[:self.bp]; self.bp = 0
        self.buf += self.pix.mem(a, n) or bytes(n)
        self.inp = None
        r[0x108] = r.get(0x108, 0) & ~1
        self.pix.dll.arm_irq(13, 1)

    def _step(self):
        r = self.regs
        while True:
            self._take()
            if self.done or self.error or not r.get(0, 0) & 0x8000 or self.out is None: return
            a, n = self.out
            per = n // 256                          # MCUs a strip: 16 x 8 pixels, 256 bytes each
            if not per:
                self.error = True; r[4] = r.get(4, 0) | 1
                return
            if self.mx < per:
                if self.marker: blocks = None
                else:
                    try: blocks = self._mcu()
                    except _Underflow: return       # wait for more input
                    except _Marker: self.marker = True; blocks = None
                self._put(a, n // 8, self.mx, blocks)
                self.mx += 1
                continue
            last = self._end()
            if last is None: return                 # what follows the row is not there yet
            self.out = None; self.strips += 1
            r[0x118] = r.get(0x118, 0) & ~1
            if last:
                self.done = True; self.decoded += 1
                r[4] = r.get(4, 0) | 0x8000
            self.pix.dll.arm_irq(14, 1)
            return

    def _end(self):
        """After a row: True when a marker other than RSTn follows (the end), False when data follows, None when the
        input does not show it yet. Bits left in the byte being read are padding if a marker follows."""
        if self.marker: return True
        b, p = self.buf, self.bp
        if p >= len(b): return None
        if b[p] != 0xff: return False
        if p + 1 >= len(b): return None
        return not (b[p + 1] == 0 or 0xd0 <= b[p + 1] <= 0xd7)

    def _bit(self):
        if not self.nb:
            b, p = self.buf, self.bp
            if p >= len(b): raise _Underflow
            v = b[p]
            if v == 0xff:
                if p + 1 >= len(b): raise _Underflow
                if b[p + 1]: raise _Marker
                p += 1
            self.bp = p + 1; self.cur = v; self.nb = 8
        self.nb -= 1
        return self.cur >> self.nb & 1

    def _bits(self, n):
        v = 0
        for _ in range(n): v = v << 1 | self._bit()
        return v

    def _symbol(self, t):
        mincode, maxcode, valptr, vals = t
        code = 0
        for length in range(1, 17):
            code = code << 1 | self._bit()
            if code <= maxcode[length]: return vals[valptr[length] + code - mincode[length]]
        return 0

    def _mcu(self):
        """One MCU (Y left, Y right, Cb, Cr: 4:2:2) as 4 lists of 64 samples. If the input runs out inside it
        (_Underflow) nothing has changed. An RSTn in front of it is passed over and resets the predictions."""
        save = (self.bp, self.cur, self.nb, list(self.dc))
        try:
            b, p = self.buf, self.bp
            if p < len(b) and b[p] == 0xff:
                if p + 1 >= len(b): raise _Underflow
                if 0xd0 <= b[p + 1] <= 0xd7: self.bp = p + 2; self.nb = 0; self.dc = [0, 0, 0]
            out = []
            for comp in (0, 0, 1, 2):
                t = 1 if comp else 0
                q = self.table[64 * t:64 * t + 64]
                dct, act = HUFF_DEC['dc%d' % t], HUFF_DEC['ac%d' % t]
                c = [0] * 64
                s = self._symbol(dct)
                diff = self._bits(s) if s else 0
                if s and diff < 1 << (s - 1): diff -= (1 << s) - 1
                v = max(-32768, min(32767, self.dc[comp] + diff)); self.dc[comp] = v
                c[0] = v * q[0]
                k = 1
                while k < 64:
                    rs = self._symbol(act)
                    run, s = rs >> 4, rs & 15
                    if not s:
                        if run != 15: break
                        k += 16; continue
                    k += run
                    v = self._bits(s)
                    if v < 1 << (s - 1): v -= (1 << s) - 1
                    if k < 64: c[ZIGZAG[k]] = v * q[k]
                    k += 1
                out.append(idct_islow(c))
            return out
        except _Underflow:
            self.bp, self.cur, self.nb, self.dc = save
            raise

    def _put(self, a, stride, mx, blocks):
        """MCU mx of the strip at a as its four blocks (Y left, Y right, Cb, Cr, 64 bytes each) at a + 256 mx: the MCU
        order scaler mode 2 reads (`mcu_strip`); blocks None = grey. `stride` (the strip's line length) is not used."""
        self.pix.write(a + 256 * mx, bytes(b'\x80' * 256) if blocks is None else bytes(blocks[0] + blocks[1] + blocks[2] + blocks[3]))


class Panel:
    """The LCD panel behind the display interface: an ST77xx-style controller (0x2A column range, 0x2B row range,
    0x2C pixel data as RGB565, high byte first, 0x2E reading its memory back).
    Reading back (the firmware's screenshot, 0x10047B8C, used for photos): after 0x2E the first byte read is a dummy,
    then 3 bytes a pixel, R G B, each colour's 6 bits in bits 7:2, through the window from (x0, y0) on. The panel's
    memory is taken to hold the picture unit's picture, its pixel (x, y) at column 2 + x, row 1 + y (README "The picture
    unit"); RGB565 widens to 6 bits by repeating red's and blue's top bit. A row's pixels are the picture as it is when
    the read reaches that row (`source(y)`: 128 RGB565 values); outside the picture they read 0. The colour mode (0x3A)
    is not looked at: the firmware reads only in 18-bit mode."""
    W, H = 320, 320                 # room for whatever window the firmware sets; the real size shows in x1, y1

    def __init__(self):
        self.fb = bytearray(self.W * self.H * 2)
        self.cmd = 0
        self.args = []
        self.x0 = self.y0 = 0
        self.x1 = self.y1 = 0
        self.x = self.y = 0
        self.half = None
        self.cmds = []              # (command, first parameters) in the order sent
        self.pixels = 0
        self.frames = 0
        self.on = False
        self.source = None          # y -> the picture's row y in RGB565 (set by build)
        self.rd = None              # reading back: [byte of the pixel (-1 = the dummy), x, y]
        self.row, self.row_y = None, None

    def command(self, c):
        self.cmd = c; self.args = []; self.half = None
        if len(self.cmds) < 4000: self.cmds.append([c, self.args])
        self.rd = None
        if c == 0x2c:
            self.x, self.y = self.x0, self.y0
            self.frames += 1
        elif c == 0x2e:
            self.rd = [-1, self.x0, self.y0]; self.row_y = None
        elif c == 0x29: self.on = True
        elif c == 0x28: self.on = False

    def data(self, b):
        if self.cmd == 0x2c:
            if self.half is None:
                self.half = b
                return
            if self.x < self.W and self.y < self.H:
                o = (self.y * self.W + self.x) * 2
                self.fb[o] = b; self.fb[o + 1] = self.half     # stored little-endian
            self.half = None
            self.pixels += 1
            self.x += 1
            if self.x > self.x1:
                self.x = self.x0; self.y += 1
                if self.y > self.y1: self.y = self.y0
            return
        if len(self.args) < 16: self.args.append(b)
        if self.cmd == 0x2a and len(self.args) == 4:
            self.x0 = self.args[0] << 8 | self.args[1]; self.x1 = self.args[2] << 8 | self.args[3]
        elif self.cmd == 0x2b and len(self.args) == 4:
            self.y0 = self.args[0] << 8 | self.args[1]; self.y1 = self.args[2] << 8 | self.args[3]

    def read(self):
        """A byte read from the panel: its memory after 0x2E, else 0."""
        if self.rd is None: return 0
        k, x, y = self.rd
        if k < 0:
            self.rd[0] = 0
            return 0
        px, py = x - 2, y - 1
        v = 0
        if 0 <= px < 128 and 0 <= py < 128:
            if self.row_y != py:
                self.row = self.source(py) if self.source else [0] * 128; self.row_y = py
            c = self.row[px]
            v = ((c >> 11) << 1 | c >> 15, c >> 5 & 63, (c & 31) << 1 | (c >> 4 & 1))[k] << 2
        k += 1
        if k == 3:
            k = 0; x += 1
            if x > self.x1:
                x = self.x0; y += 1
                if y > self.y1: y = self.y0
        self.rd[:] = [k, x, y]
        return v

    def image(self, w=None, h=None):
        """The picture as a PIL image (the window last set, unless a size is given)."""
        from PIL import Image
        w = w or self.x1 + 1; h = h or self.y1 + 1
        img = Image.new('RGB', (w, h))
        px = img.load()
        for y in range(h):
            for x in range(w):
                o = (y * self.W + x) * 2
                v = self.fb[o] | self.fb[o + 1] << 8
                px[x, y] = ((v >> 11) * 255 // 31, ((v >> 5) & 63) * 255 // 63, (v & 31) * 255 // 31)
        return img


class Display:
    """The display interface at 0x40050000.
    +0xC0 CTRL: bit 0 starts a transfer and reads 1 until it is done; bit 1 = data (0 = command); bit 2 = write (0 = read);
    bits 4:3 = width of the transfer (0 = 1 byte, 1 = 2 bytes, 3 = 4 bytes). +0xC8 DATA: what is sent, or what was read.
    +0xB4 bit 1: the end-of-frame flag (write 1 to clear) and, when read, also the blanking itself: up through the last
    sixteenth of the frame whatever the handler cleared (the clock switch at 0x10047CF8 polls it with the frame interrupt
    on; README "The display's blanking bit")."""
    def __init__(self, panel):
        self.panel = panel
        self.regs = {}
        self.log = None             # a list collects (offset, value) of every write
        self.blank = False          # inside the last sixteenth of the frame (set by _frame)

    def read(self, off, size):
        if off == 0xb4: return self.regs.get(0xb4, 0) | (2 if self.blank else 0)
        return self.regs.get(off, 0)

    def write(self, off, size, v):
        if off == 0xc0 and v & 1:
            d = self.regs.get(0xc8, 0)
            n = {0: 1, 1: 2, 2: 3, 3: 4}[(v >> 3) & 3]
            if v & 4:
                for i in range(n):
                    b = (d >> (8 * (n - 1 - i))) & 0xff
                    if v & 2: self.panel.data(b)
                    else: self.panel.command(b)
            else:
                d = 0
                for i in range(n): d = d << 8 | self.panel.read()
                self.regs[0xc8] = d
            v &= ~1
        if off == 0x54: v &= ~0x8000               # a transfer inside the block: done at once (what it moves is not known yet)
        if off == 0xb4:                             # interrupt flags: write 1 to clear
            self.regs[0xb4] = self.regs.get(0xb4, 0) & ~v
            if self.log is not None: self.log.append((off, v))
            return
        if self.log is not None: self.log.append((off, v))
        self.regs[off] = v


class Ram:
    """A page of plain memory inside a hardware block (the picture unit's tables at 0x40051000)."""
    def __init__(self, size):
        self.mem = bytearray(size)

    def read(self, off, size):
        return int.from_bytes(self.mem[off:off + 4], 'little')

    def write(self, off, size, v):
        self.mem[off:off + 4] = v.to_bytes(4, 'little')


class Dma:
    """DMA channels 0 and 1 at 0x40020000 / 0x40020010 (the firmware's table at 0x1007175C): +0 destination, +4 length
    in bytes, +8 control (bit 0 start, reads 1 while busy; bit 1 a mode; bits 24:16 the burst), +0xC source. A start
    copies at once and is done: the firmware's copy (0x10050584) waits on bit 0 with no time-out, and nothing it has been
    seen to do depends on the copy taking time. An address that is not memory reads as zeros and is not written."""
    def __init__(self, pix):
        self.pix, self.regs = pix, {}

    def read(self, off, size):
        return self.regs.get(off, 0)

    def write(self, off, size, v):
        self.regs[off] = v
        if off in (0x08, 0x18) and v & 1:
            b = off - 8
            dst, n, src = self.regs.get(b, 0), self.regs.get(b + 4, 0), self.regs.get(b + 0xc, 0)
            if 0 < n <= 0x1000000:
                data = self.pix.mem(src, n) or bytes(n)
                if self.pix.mem(dst, n) is not None: self.pix.write(dst, data)
            self.regs[off] = v & ~1


class Regs:
    """A block that only remembers what is written, with start-up values."""
    def __init__(self, initial=None):
        self.regs = dict(initial or {})

    def read(self, off, size):
        return self.regs.get(off, 0)

    def write(self, off, size, v):
        self.regs[off] = v


# System control at 0x45000000 as the chip's boot ROM leaves it: +4 PLL = 12 MHz x 16 (bits 9:4 = multiplier, the low
# 4 bits and the top 16 a fraction), +0xC bits 2:0 = clock source (4 = PLL / 2), +0x10 = divider shift. That is 96 MHz.
# +0x300 bit 15 is the shutter button (see Buttons).
SYS0_AT_BOOT = {0x04: 16 << 4, 0x0c: 4, 0x10: 0}


class Forced(Regs):
    """Registers that remember what is written, with some bits that always read as set (status the firmware waits for)."""
    def __init__(self, forced, initial=None):
        Regs.__init__(self, initial)
        self.forced = forced

    def read(self, off, size):
        return self.regs.get(off, 0) | self.forced.get(off, 0)


# The RAM controller at 0x40040000: the status bits its set-up routine (0x3982) waits for.
DRAM_READY = {0x00: 0x00020000, 0x18: 0x03000000, 0xe0: 0x00000002, 0xec: 0x80000000}


class RamPage:
    """One 4 KB page of a larger Ram."""
    def __init__(self, ram, base):
        self.ram, self.base = ram, base

    def read(self, off, size):
        return self.ram.read(self.base + off, size)

    def write(self, off, size, v):
        self.ram.write(self.base + off, size, v)


class Adc:
    """The analogue converter at 0x4003A000 (interrupt 9 when a conversion is done). +0 bits 15:13 = channel, +4 bit 15 = on,
    bit 0 = start (reads 0 when done), +8 bits 15:6 = the 10-bit result. `levels` gives the reading per channel; the battery is one of them."""
    def __init__(self, pix):
        self.pix = pix
        self.regs = {}
        self.levels = {}
        self.default = 0x3ff
        self.used = {}              # channel -> number of conversions

    def read(self, off, size):
        if off == 8: self.pix.dll.arm_line(9, 0)    # collecting the result drops the interrupt
        return self.regs.get(off, 0)

    def write(self, off, size, v):
        if off == 4 and v & 1:
            ch = self.regs.get(0, 0) >> 13 & 7
            self.used[ch] = self.used.get(ch, 0) + 1
            self.regs[8] = (self.levels.get(ch, self.default) & 0x3ff) << 6
            v &= ~1
            self.pix.dll.arm_line(9, 1)             # the result is collected in interrupt 9
        self.regs[off] = v


class FlashCtl:
    """The flash controller at 0x40022000. Reading and programming go straight through the flash's memory window at
    0x60000000 (the core lets a write there only clear bits); this block does the rest.
    +4 command bits, each reads 0 when done: bit 10 erase the 4 KB sector, bit 9 the 64 KB block, bit 8 the whole chip, at the
    address in +8 (high) and +0xC (low), which is the window address shifted right once; bit 11 write the flash's
    status register from +0x10; bit 14 read it into +0x14 (bit 0 = busy); bit 12 is used when write access is switched on."""
    def __init__(self, pix):
        self.pix = pix
        self.regs = {}
        self.erases = []            # (flash offset, size)

    def read(self, off, size):
        return self.regs.get(off, 0)

    def write(self, off, size, v):
        if off == 4:
            size = 0x1000 if v & 0x400 else 0x10000 if v & 0x200 else len(self.pix.rom) if v & 0x100 else 0
            if size:
                a = (((self.regs.get(8, 0) << 16 | self.regs.get(0xc, 0)) << 1) & 0x00ffffff) & ~(size - 1)
                self.pix.rom[a:a + size] = bytes([0xff]) * min(size, len(self.pix.rom) - a)
                self.erases.append((a, size))
            if v & 0x4000: self.regs[0x14] = 0
            v &= ~0x5f02
        self.regs[off] = v


class Timer:
    """A 16-bit timer (pages 0x40000000..0x40007000; timer n is interrupt 38 + n).
    +0 CTRL: bit 0 run, bit 1 reset (reads 0 when done). +4 COUNT, +8 PRESCALE, +0x14 match control (per match register n:
    bit 3n interrupt, 3n+1 reset the count, 3n+2 stop), +0x18..+0x24 match registers 0..3.
    The count is derived from the CPU's cycle counter: one count per (PRESCALE + 1) cycles."""
    def __init__(self, pix, n):
        self.pix, self.n = pix, n
        self.regs = {}
        self.running = False
        self.t0 = 0                 # cycle at which the count was `base`
        self.base = 0

    def _count(self):
        if not self.running: return self.base
        return self.base + (self.pix.dll.arm_cycles() - self.t0) // (self.regs.get(8, 0) + 1)

    def read(self, off, size):
        if off == 4:
            c = self._count()
            m = self.regs.get(0x18, 0)
            if self.regs.get(0x14, 0) & 2 and m: c %= m + 1
            return c & 0xffff
        return self.regs.get(off, 0)

    def write(self, off, size, v):
        if off == 0:
            if v & 2:
                self.base = 0; self.t0 = self.pix.dll.arm_cycles(); v &= ~2
            if bool(v & 1) != self.running:
                self.base = self._count(); self.t0 = self.pix.dll.arm_cycles(); self.running = bool(v & 1)
        elif off == 4:
            self.base = v; self.t0 = self.pix.dll.arm_cycles()
        self.regs[off] = v


class Speaker:
    """The toy's sound: a square wave from PWM channel 1 of timer 6 (0x40006000) driving the speaker. There is no sample
    playback, DMA or sound interrupt; the firmware plays a note by programming the timer (driver 0x1004FB5C ->
    0x1007065C, from the note player 0x10047DBA, which a 9 ms FreeRTOS software timer calls). See README "Sound".
    Timer registers used: +0 bit 0 run, bit 1 reset; +8 prescale; +0x24 match 3 = the period in timer counts (reset on
    match, +0x14 bit 10); +0x18 + 4 n = where channel n's output switches; +0x34 bit n (with bit 20 + n) = channel n's
    output on. The firmware names (period - match) / period the duty (10% for every note); the pin is taken to be high
    for that part (a guess: the other polarity sounds the same).
    This sits in front of the Timer on the 0x40006000 page (the Timer still does everything it did) and only notes
    when the output changes. `take()` returns the samples since the last call: signed 16-bit mono at RATE, each the
    pin's average level over the sample with the note's mean removed (a speaker does not pass DC), 0 when the output
    is off. Time is the CPU's cycle counter at the clock the firmware has selected."""
    RATE = 48000
    AMP = 16000                 # sample value for the pin fully high (minus the note's mean)

    def __init__(self, pix, timer, ch=1, base=0x40006000):
        self.pix, self.timer, self.ch = pix, timer, ch
        self.state = None           # (period, switch point, cycle when the count was 0) in CPU cycles, None = silent
        self.events = []            # (cycle, state) not yet turned into samples
        self.at = float(pix.dll.arm_cycles())       # cycle at which the next sample starts
        self.cur = None             # the state at self.at
        self.notes = 0              # notes started (a change from silent or of pitch)
        self.log = None             # a list collects (cycle, period in cycles, switch point) of every change
        pix.attach(base, self)

    def read(self, off, size):
        return self.timer.read(off, size)

    def write(self, off, size, v):
        was = self.timer.regs.get(0, 0) & 1
        self.timer.write(off, size, v)
        if off not in (0, 8, 0x14, 0x18 + 4 * self.ch, 0x24, 0x34): return
        r = self.timer.regs
        now = self.pix.dll.arm_cycles()
        zero = self.state[2] if self.state else now
        if off == 0 and (v & 2 or (v & 1 and not was)): zero = now      # the count starts again from 0
        k = r.get(8, 0) + 1
        period, switch = r.get(0x24, 0) * k, r.get(0x18 + 4 * self.ch, 0) * k
        on = r.get(0, 0) & 1 and r.get(0x34, 0) & (1 << self.ch) and period
        state = (period, min(switch, period), zero) if on else None
        if state == self.state: return
        if state and (not self.state or self.state[:2] != state[:2]): self.notes += 1
        self.state = state
        self.events.append((now, state))
        if self.log is not None: self.log.append((now, period if on else 0, switch))

    @staticmethod
    def _high(st, t):
        """Cycles the pin has been high from the state's zero up to the times t (a numpy array)."""
        import numpy as np
        period, switch, zero = st
        x = t - zero
        n = np.floor(x / period)
        return n * (period - switch) + np.clip(x - n * period - switch, 0, None)

    def take(self):
        """The samples (numpy int16) from the last call up to the CPU's current cycle."""
        import numpy as np
        now = self.pix.dll.arm_cycles()
        cps = cpu_hz(self.pix) / self.RATE                  # CPU cycles per sample
        n = int((now - self.at) // cps)
        if n <= 0: return np.zeros(0, np.int16)
        end = self.at + n * cps
        if self.cur is None and not self.events:
            self.at = end
            return np.zeros(n, np.int16)
        b = self.at + np.arange(n + 1) * cps                # sample boundaries
        acc = np.zeros(n)
        st, s0 = self.cur, self.at
        k = 0
        while True:
            s1 = self.events[k][0] if k < len(self.events) and self.events[k][0] < end else end
            if st is not None and s1 > s0:
                c = np.clip(b, s0, s1)
                hi = self._high(st, c)
                acc += np.diff(hi) - np.diff(c) * (st[0] - st[1]) / st[0]
            if s1 >= end: break
            st, s0 = self.events[k][1], s1
            k += 1
        self.events = self.events[k:]
        self.cur, self.at = st, end
        return np.clip(np.round(acc * (self.AMP / cps)), -32768, 32767).astype(np.int16)


FPS = 75                        # frame rate of the picture unit: measured against a real toy (README, "The frame rate")


def cpu_hz(pix):
    """The CPU clock the firmware has selected, taken from its 1 ms SysTick reload (96 MHz, 162 MHz in the code-reading
    screens: README "The clock switch and the timers' clock"). Timers, SysTick and the sound count at this clock."""
    rvr = pix.dll.arm_systick_rvr()
    return (rvr + 1) * 1000 if rvr else 96000000


def power_on(pix, hw):
    """Switches the toy on again: the chip starts from reset with empty RAM. The flash, the clock chip, the buttons held
    and the camera's picture carry over; `hw` is refilled with the new hardware."""
    old = dict(hw)
    pix.power_cycle()
    hw.clear()
    hw.update(build(pix, old['clock'], old['rtc']))
    hw['buttons'].down, hw['buttons'].shutter = old['buttons'].down, old['buttons'].shutter
    hw['capture'].data = old['capture'].data
    hw['flashctl'].erases = old['flashctl'].erases
    hw['power'].offs = old['power'].offs


def frame(pix, hw):
    """Runs one frame's worth of CPU time, then sets the picture unit's end-of-frame flag (+0xB4 bit 1) and raises its
    interrupt (interrupt 4) if that is enabled (+0xB0 bit 1). While the toy is switched off only the clock moves, until a
    button or the clock chip switches it on again. Returns the core's stop reason, 0 normally."""
    hw['clock'].t += 1.0 / FPS
    if not hw['power'].on:
        b = hw['buttons']
        if not (b.down or b.shutter or hw['rtc'].interrupt()): return 0
        power_on(pix, hw)
    why = _frame(pix, hw)
    return 0 if not hw['power'].on else why     # the stop that switching off causes is not an error


def _frame(pix, hw):
    d = hw['display']
    run = hw['capture'].run if 'capture' in hw else pix.run     # the camera sends its lines while the CPU runs
    n = cpu_hz(pix) // FPS
    d.regs[0xb4] = d.regs.get(0xb4, 0) & ~2 if not d.regs.get(0xb0, 0) & 2 else d.regs.get(0xb4, 0)
    d.blank = False
    why = run(n - n // 16)
    d.regs[0xb4] = d.regs.get(0xb4, 0) | 2      # with the interrupt off the firmware polls the flag: it is up for the
    d.blank = True                              # last sixteenth of the frame and drops by itself; reads see the blanking
    if d.regs.get(0xb0, 0) & 2:                 # then whatever the handler cleared
        pix.dll.arm_irq(4, 1)
    why = why or run(n // 16)
    d.blank = False
    return why


class Buttons:
    """The three touch buttons: inputs on port 2 (0x4001A000), bits 0, 1, 2, high while touched. The shutter button on
    top of the toy is bit 15 of system control register 0x45000300, low while pressed (the firmware takes three low
    readings in a row as a press, and waits for it to go high again before it powers down)."""
    def __init__(self, pix, sys0):
        self.pix, self.sys0 = pix, sys0
        self.down = 0               # bit n = button n is touched
        self.shutter = False
        pix.rd_hooks[0x4001a000] = self._read
        pix.rd_hooks[0x45000300] = self._read_shutter

    def _read(self, addr, size):
        return (self.pix.io.get(0x4001a000, 0) & ~7) | (self.down & 7)

    def _read_shutter(self, addr, size):
        return (self.sys0.regs.get(0x300, 0) & ~0x8000) | (0 if self.shutter else 0x8000)


def _picture_row(pix, hw, y):
    """Row y of the picture unit's picture in RGB565 (ppu.py's picture cut to 5, 6, 5 bits)."""
    import ppu
    img = ppu.render(pix, hw).tobytes()[y * 128 * 3:(y + 1) * 128 * 3]
    return [(img[3 * x] >> 3) << 11 | (img[3 * x + 1] >> 2) << 5 | img[3 * x + 2] >> 3 for x in range(128)]


def build(pix, clock=None, rtc=None):
    """Attaches every modelled block to a Pix and returns them by name. `clock` and `rtc` carry over a power cycle."""
    hw = {}
    hw['clock'] = clock or ToyClock()
    hw['power'] = Power(pix)
    hw['panel'] = Panel()
    hw['panel'].source = lambda y: _picture_row(pix, hw, y)
    hw['display'] = pix.attach(0x40050000, Display(hw['panel']))
    hw['ppuram'] = Ram(0x7000)                  # the picture unit's own memory, 0x40051000..0x40057fff
    for i in range(7):
        pix.attach(0x40051000 + 0x1000 * i, RamPage(hw['ppuram'], 0x1000 * i))
    hw['sys0'] = pix.attach(0x45000000, Regs(SYS0_AT_BOOT))
    hw['buttons'] = Buttons(pix, hw['sys0'])
    hw['flashctl'] = pix.attach(0x40022000, FlashCtl(pix))
    hw['dma'] = pix.attach(0x40020000, Dma(pix))
    hw['adc'] = pix.attach(0x4003a000, Adc(pix))
    hw['dram'] = pix.attach(0x40040000, Forced(DRAM_READY))
    for i in range(8):
        hw['timer%d' % i] = pix.attach(0x40000000 + 0x1000 * i, Timer(pix, i))
    for i, base in enumerate((0x40010000, 0x40011000, 0x40012000)):
        hw['i2c%d' % i] = pix.attach(base, I2CBus('i2c%d' % i))
    hw['rtc'] = hw['i2c1'].devices[0x51] = rtc or RtcPCF8563(hw['clock'])
    hw['sensor'] = hw['i2c0'].devices[0x21] = CameraSensor()
    hw['capture'] = pix.attach(0x40025000, Capture(pix))      # the picture it sees: hw['capture'].set_picture(...)
    hw['scaler'] = pix.attach(0x40026000, Scaler(pix))
    hw['jpegenc'] = pix.attach(0x40027000, JpegEncoder(pix))
    hw['jpegdec'] = pix.attach(0x40028000, JpegDecoder(pix))
    hw['audio'] = Speaker(pix, hw['timer6'])                  # sits in front of timer 6: hw['audio'].take() = samples
    return hw
