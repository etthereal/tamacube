"""Copy a file from the board's microSD card to this PC over USB (the Smart app's `O` command).

    python tools/sdget.py [--port COM6] /smart.bin smart_live.bin     -> the Smart's ROM with its saved game

The Smart app saves its changed pages first and pauses the game while it sends (16 MB take about 75 s). The board's CRC is checked
against the received file. From Git Bash, card paths like /smart.bin are rewritten into Windows paths: run this from PowerShell or set
MSYS_NO_PATHCONV=1.
"""
import argparse
import sys
import time
import zlib

import boardlink


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("card_path", help="the file on the card, e.g. /smart.bin")
    ap.add_argument("out", help="where to put it on this PC")
    ap.add_argument("--port", help="serial port of the board, e.g. COM6 or /dev/ttyACM0")
    args = ap.parse_args()

    s = boardlink.open_port(boardlink.choose_port(args.port), timeout=0.5)
    time.sleep(0.3)
    s.reset_input_buffer()
    s.write(("O%s\n" % args.card_path).encode())
    s.flush()

    buf = b""
    t = time.time()
    while b"[sdget] " not in buf or b"\n" not in buf[buf.find(b"[sdget] "):]:
        buf += s.read(256)
        if time.time() - t > 30:
            sys.exit("no answer from the board (is the Smart app running?)")
    i = buf.find(b"[sdget] ")
    j = buf.find(b"\n", i)
    head = buf[i + 8:j].strip()
    if not head.isdigit():
        sys.exit("the board says: " + head.decode(errors="replace"))
    size = int(head)
    data = bytearray(buf[j + 1:])
    t0 = time.time()
    shown = 0
    while len(data) < size:
        data += s.read(65536)
        if len(data) - shown > 1 << 20:
            shown = len(data)
            print("\r  %3d%%" % (100 * len(data) // size), end="", flush=True)
        if time.time() - t0 > 1800:
            sys.exit("timed out")
    tail, data = bytes(data[size:]), bytes(data[:size])
    while b"crc " not in tail or b"\n" not in tail[tail.find(b"crc "):]:
        tail += s.read(256)
    s.close()
    board_crc = tail[tail.find(b"crc ") + 4:].split(b",")[0].decode()
    file_crc = "%08x" % (zlib.crc32(data) & 0xFFFFFFFF)
    open(args.out, "wb").write(data)
    print("\nreceived %d bytes in %.0f s; CRC board %s, file %s: %s" % (size, time.time() - t0, board_crc, file_crc,
                                                                     "OK" if board_crc == file_crc else "MISMATCH"))
    sys.exit(0 if board_crc == file_crc else 1)


if __name__ == "__main__":
    main()
