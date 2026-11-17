"""Shared helpers for talking to the board over USB: finding it, opening its serial port, uploading files to the microSD card.

The board's USB port is a USB-Serial/JTAG device: opening it from a PC can reset the board, so every helper here waits for the
board to boot again before it sends anything.
"""
import os
import sys
import time
import zlib

try:
    import serial
    from serial.tools import list_ports
except ImportError:  # the installer installs it; this message is for people running a tool by hand
    sys.exit("pyserial is missing: run  python -m pip install pyserial esptool")

ESPRESSIF_VID = 0x303A


def list_serial_ports():
    """All serial ports as (device, description, looks_like_esp32) tuples, ESP32-S3 boards first."""
    ports = []
    for p in list_ports.comports():
        esp = p.vid == ESPRESSIF_VID
        ports.append((p.device, p.description or "serial port", esp))
    ports.sort(key=lambda t: (not t[2], t[0]))
    return ports


def _port_lines(ports):
    lines = ["Serial ports (this list updates by itself when you plug a board in or out):"]
    if not ports:
        lines.append("  (none yet - plug the board in with a USB cable)")
    for i, (device, description, esp) in enumerate(ports, 1):
        lines.append("  %d) %-8s %s%s" % (i, device, description, "   <-- This is your ESP32!" if esp else ""))
    if ports:
        lines.append("Press the number of your board (Enter = 1): ")
    return lines


def _key_reader():
    """Returns (a function giving the next key pressed or None without waiting, a function restoring the terminal)."""
    if os.name == "nt":
        import msvcrt
        return (lambda: msvcrt.getwch() if msvcrt.kbhit() else None), (lambda: None)
    import select
    import termios
    import tty
    fd = sys.stdin.fileno()
    saved = termios.tcgetattr(fd)
    tty.setcbreak(fd)
    reader = lambda: sys.stdin.read(1) if select.select([sys.stdin], [], [], 0)[0] else None
    return reader, (lambda: termios.tcsetattr(fd, termios.TCSADRAIN, saved))


def choose_port(preselected=None):
    """A live port list: it redraws when a serial device is plugged in or removed. Press a number (or Enter for the first) to choose.
    Returns the device name."""
    if preselected:
        return preselected
    if not sys.stdin.isatty():  # piped input: no live list
        ports = list_serial_ports()
        if not ports:
            sys.exit("No serial ports found. Plug the board in with a USB cable and try again.")
        return ports[0][0]
    if os.name == "nt":
        os.system("")  # lets the console understand the cursor movements below
    read_key, restore = _key_reader()
    shown = 0   # lines above the cursor that belong to the list
    last = None
    try:
        while True:
            ports = list_serial_ports()
            if ports != last:  # redraw the block in place
                lines = _port_lines(ports)
                out = ("\033[%dF" % shown) if shown else ""
                out += "\n".join("\033[2K" + line for line in lines)
                extra = shown - (len(lines) - 1)
                if extra > 0:  # the list got shorter: blank the leftover lines, then come back
                    out += "".join("\n\033[2K" for _ in range(extra)) + "\033[%dF" % extra + "\033[%dC" % len(lines[-1])
                sys.stdout.write(out)
                sys.stdout.flush()
                shown = len(lines) - 1
                last = ports
            key = read_key()
            if key in ("\r", "\n") and ports:
                choice = 1
            elif key and key.isdigit() and ports and 1 <= int(key) <= len(ports):
                choice = int(key)
            elif key == "\x03":
                raise KeyboardInterrupt
            else:
                time.sleep(0.2)
                continue
            sys.stdout.write("%s\n" % ports[choice - 1][0])
            return ports[choice - 1][0]
    finally:
        restore()


def open_port(device, baud=115200, timeout=0.3):
    """Opens the port without asserting DTR / RTS."""
    s = serial.Serial()
    s.port = device
    s.baudrate = baud
    s.timeout = timeout
    s.dtr = False
    s.rts = False
    s.open()
    return s


def wait_for_boot(s, max_seconds=25, quiet_seconds=1.5):
    """Reads boot output until the board has been quiet for a moment. Returns everything that was printed."""
    out = b""
    start = time.time()
    last_data = start
    saw_text = False
    while time.time() - start < max_seconds:
        chunk = s.read(4096)
        if chunk:
            out += chunk
            last_data = time.time()
            saw_text = True
        elif saw_text and time.time() - last_data > quiet_seconds:
            break
        elif not saw_text and time.time() - start > 8:
            break  # the board was already running and prints nothing until asked
    s.reset_input_buffer()
    return out.decode("utf-8", "replace")


def command(s, text, wait=1.0):
    """Sends one command line and returns what the board printed back within `wait` seconds."""
    s.reset_input_buffer()
    s.write((text + "\n").encode())
    s.flush()
    end = time.time() + wait
    out = b""
    while time.time() < end:
        out += s.read(4096)
    return out.decode("utf-8", "replace")


def card_listing(s):
    """The files the board sees on its card (top folder and /roms): ({lower-case path: size}, board_answered)."""
    reply = command(s, "J", wait=3.0)
    files = {}
    for line in reply.splitlines():
        line = line.strip()
        if line.startswith("[card]"):
            parts = line[len("[card]"):].split()
            if len(parts) >= 2 and parts[-1].isdigit():
                files[" ".join(parts[:-1]).lower()] = int(parts[-1])
    return files, "[roms] microSD" in reply


def upload_file(s, local_path, card_path, progress=None):
    """Copies a file to the card through the board's `F` command. Returns True when the board's CRC matches ours."""
    with open(local_path, "rb") as f:
        data = f.read()
    expected = zlib.crc32(data) & 0xFFFFFFFF
    s.reset_input_buffer()
    s.write(("F%s,%d\n" % (card_path, len(data))).encode())
    s.flush()
    reply = b""
    t = time.time()
    # ("[sdput] ready" in full: the Pix app's refusal says "... is on the card already", and the bytes must never follow that)
    while b"[sdput] ready" not in reply and b"FAILED" not in reply and time.time() - t < 15:
        reply += s.read(256)
    if b"[sdput] ready" not in reply or b"FAILED" in reply:
        print("  the board did not accept the file: %s" % reply.decode("utf-8", "replace").strip())
        return False
    chunk_size = 4096
    for offset in range(0, len(data), chunk_size):
        s.write(data[offset:offset + chunk_size])
        ack = b""
        for _ in range(100):  # up to 30 s for the board to write one chunk
            ack = s.read(1)
            if ack:
                break
        if ack != b".":  # the board acknowledges every chunk (it drops bytes if it falls behind)
            print("  no acknowledgement at byte %d: %r" % (offset, s.read(200)))
            return False
        if progress and (offset // chunk_size) % 64 == 0:
            progress(offset, len(data))
    tail = b""
    t = time.time()
    while b"[sdput] done" not in tail and b"FAILED" not in tail and time.time() - t < 90:
        tail += s.read(256)
    text = tail.decode("utf-8", "replace")
    if "[sdput] done" not in text:
        print("  the board reports: %s" % text.strip())
        return False
    got = text.split("crc ")[1].split(",")[0].strip() if "crc " in text else ""
    ok = got.lower() == "%08x" % expected
    if not ok:
        print("  checksum mismatch: board %s, file %08x" % (got, expected))
    return ok
