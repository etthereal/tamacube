"""A serial terminal for the board that understands screenshots.

    python tools/console.py [--port COM6]

Everything the board prints is shown. Type a command and press Enter to send it (type `h` for the board's list). Extra commands
that run on the PC:
    :shot [file.png]    ask the board for a screenshot of the handheld's picture ('L') and save it (default shot.png)
    :pshot [file.png]   the panel's picture area incl. the petting hearts ('$')
    :send file          send a file's lines as commands
    :quit               leave

Opening the port can reset the board; wait for it to start.
"""
import argparse
import re
import struct
import sys
import threading
import time
import zlib

import boardlink


def save_png(path, width, height, rgb565_le):
    """Writes little-endian RGB565 pixels as a PNG (no Pillow needed)."""
    rows = bytearray()
    for y in range(height):
        rows.append(0)
        for x in range(width):
            v = rgb565_le[2 * (y * width + x)] | (rgb565_le[2 * (y * width + x) + 1] << 8)
            rows += bytes((((v >> 11) & 31) << 3 | (v >> 13) & 7, ((v >> 5) & 63) << 2 | (v >> 9) & 3, (v & 31) << 3 | (v >> 2) & 7))

    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(rows), 6)) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)


class Reader(threading.Thread):
    """Prints the board's text and picks screenshots (a "[lcd] w h#" or "[shot] w h#" header plus raw pixels) out of the stream."""

    HEADER = re.compile(rb"\[(lcd|shot)\] (\d+) (\d+)[^#\n]*#")

    def __init__(self, port):
        super().__init__(daemon=True)
        self.port = port
        self.buffer = b""
        self.running = True
        self.pending_file = None
        self.done = threading.Event()

    def run(self):
        while self.running:
            data = self.port.read(4096)
            if data:
                self.buffer += data
            self._drain()

    def _drain(self):
        while True:
            m = self.HEADER.search(self.buffer)
            if m:
                w, h = int(m.group(2)), int(m.group(3))
                need = m.end() + w * h * 2
                self._print(self.buffer[:m.start()])
                self.buffer = self.buffer[m.start():]
                if len(self.buffer) < need - m.start():
                    return  # the pixels are still arriving
                header_length = m.end() - m.start()
                pixels = self.buffer[header_length:header_length + w * h * 2]
                self.buffer = self.buffer[header_length + w * h * 2:]
                path = self.pending_file or "shot.png"
                save_png(path, w, h, pixels)
                print("[console] saved %s (%dx%d)" % (path, w, h))
                self.pending_file = None
                self.done.set()
                continue
            # no header: show everything except the tail that might be the start of one
            cut = self.buffer.rfind(b"[")
            keep = cut if cut != -1 and len(self.buffer) - cut < 40 else len(self.buffer)
            self._print(self.buffer[:keep])
            self.buffer = self.buffer[keep:]
            return

    @staticmethod
    def _print(raw):
        if raw:
            sys.stdout.write(raw.decode("utf-8", "replace"))
            sys.stdout.flush()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port")
    ap.add_argument("--baud", type=int, default=115200)
    args = ap.parse_args()
    port = boardlink.open_port(boardlink.choose_port(args.port), args.baud)
    reader = Reader(port)
    reader.start()
    print("[console] connected. Type h for the board's commands, :quit to leave.")
    try:
        while True:
            try:
                line = input()
            except EOFError:
                break
            if line.startswith(":"):
                word, _, rest = line[1:].partition(" ")
                if word == "quit":
                    break
                if word in ("shot", "pshot"):
                    reader.pending_file = rest.strip() or ("shot.png" if word == "shot" else "panel.png")
                    reader.done.clear()
                    port.write(b"L\n" if word == "shot" else b"$\n")
                    reader.done.wait(20)
                elif word == "send":
                    with open(rest.strip()) as f:
                        for cmd in f:
                            port.write((cmd.strip() + "\n").encode())
                            time.sleep(0.2)
                continue
            port.write((line + "\n").encode())
    except KeyboardInterrupt:
        pass
    reader.running = False
    port.close()


if __name__ == "__main__":
    main()
