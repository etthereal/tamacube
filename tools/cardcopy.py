"""The board's whole microSD card to this PC and onto another card, over USB, through the Pix app (no card reader needed).

    python tools/cardcopy.py --port COM9 pull   card_copy     every file from the card into the folder card_copy
    python tools/cardcopy.py --port COM9 check  card_copy     the card's files against the folder (the card's own checksums)
    python tools/cardcopy.py --port COM9 push   card_copy     every file of the folder onto the card, then checked as read back
    python tools/cardcopy.py --port COM9 move   card_copy     the three in one go, with the toy held still while the card is changed

The Pix app must be running with the toy switched off (its screen dark): the tool listens first and sends nothing to another app,
whose serial letters mean other things. The games' saves are inside their files on the card, so `pull` always takes the card's own
copies; `push` never writes over a file the card already has. The folder gets a list, cardcopy.json: every file's size and CRC in
the card's order, which `push` keeps.

From Git Bash, card paths like /smart.bin are rewritten into Windows paths: run this from PowerShell.
"""
import argparse
import json
import os
import re
import sys
import time
import zlib

import boardlink

LIST_NAME = "cardcopy.json"
BOARD_LOGS = ("/pix_battery.csv", "/pix_battery_old.csv", "/pix_power.txt")  # the board removes only these (its D command)


class Board:
    def __init__(self, port):
        self.s = boardlink.open_port(port, timeout=0.05)  # short: every answer is waited for in a loop, and 3,000 files make 0.3 s each an hour
        self.confirm_pix()

    def confirm_pix(self):
        """Nothing is sent before a line of the Pix app was seen: the other apps use the same letters for other things."""
        print("Listening for the Pix app ...")
        end = time.time() + 20
        buf = b""
        while time.time() < end:
            buf += self.s.read(4096)
            if b"[pix] toy o" in buf or b"[pix] card hold" in buf or b"[pix] stopped" in buf:
                return
        sys.exit("No line of the Pix app in 20 s: is it the app that is running? Nothing was sent.")

    def line_reply(self, text, marks, wait):
        """Sends a command; returns the first line holding one of `marks`."""
        self.s.reset_input_buffer()
        self.s.write(text.encode())
        self.s.flush()
        buf = b""
        end = time.time() + wait
        while time.time() < end:
            buf += self.s.read(4096)
            for raw in buf.split(b"\n")[:-1]:
                line = raw.decode("utf-8", "replace").strip()
                if any(m in line for m in marks):
                    return line
        return ""

    def when_off(self, action):
        """Runs action() again while the board answers that the toy is on (up to 30 minutes)."""
        told = False
        for _ in range(180):
            result = action()
            if not (isinstance(result, str) and "the toy is on" in result):
                return result
            if not told:
                print("  the toy is on: waiting until it has switched itself off ...")
                told = True
            time.sleep(10)
        sys.exit("The toy stayed on for 30 minutes.")

    def listing(self):
        """[(path, size or None for a folder)] in the card's order."""
        def ask():
            self.s.reset_input_buffer()
            self.s.write(b"l")
            self.s.flush()
            buf = b""
            last = time.time()
            while time.time() - last < 60:
                d = self.s.read(65536)
                if d:
                    buf += d
                    last = time.time()
                if b"the toy is on" in buf:
                    return "the toy is on"
                # (the end line whole, wherever it is: a held or stopped app says "[pix] card hold" right after it)
                if re.search(rb"\[ls\] end: [^\n]*\n", buf):
                    break
            entries = []
            end = None
            for raw in buf.split(b"\n"):
                line = raw.decode("utf-8", "replace").rstrip("\r")
                if not line.startswith("[ls] "):
                    continue
                rest = line[5:]
                if rest.startswith("end:"):
                    end = rest
                elif rest.startswith("dir "):
                    entries.append((rest[4:], None))
                elif rest.startswith("TOO DEEP"):
                    sys.exit("The card has folders deeper than the board lists: " + rest)
                else:
                    size, path = rest.split(" ", 1)
                    entries.append((path, int(size)))
            if end is None or "no card" in end:
                sys.exit("The board did not finish its list of the card (%s)." % (end or "no end line"))
            files = sum(1 for _, size in entries if size is not None)
            if files != int(end.split()[1]):
                sys.exit("The list is incomplete: %d files read, the board counted %s." % (files, end.split()[1]))
            return entries
        return self.when_off(ask)

    def card_crc(self, path):
        """(size, crc) of a file as the card gives it back, or None."""
        line = self.when_off(lambda: self.line_reply("o%s\n" % path, ("[sdcrc]",), 300))
        parts = line.split("[sdcrc] ", 1)[-1].split(" ", 2)
        if "FAILED" in line or len(parts) < 3 or not parts[0].isdigit():
            return None
        return int(parts[0]), parts[1].lower()

    def get(self, path):
        """The file's bytes, checked against the board's CRC; None if it did not arrive whole. 'the toy is on' if refused for that."""
        self.s.reset_input_buffer()
        self.s.write(("O%s\n" % path).encode())
        self.s.flush()
        buf = b""
        t = time.time()
        while True:
            i = buf.find(b"[sdget] ")
            if i >= 0 and b"\n" in buf[i:]:
                break
            buf += self.s.read(4096)
            if time.time() - t > 60:
                return None
        j = buf.find(b"\n", i)
        head = buf[i + 8:j].strip()
        if not head.isdigit():
            text = head.decode("utf-8", "replace")
            return "the toy is on" if "the toy is on" in text else None
        size = int(head)
        data = bytearray(buf[j + 1:])
        last = time.time()
        while len(data) < size:
            d = self.s.read(65536)
            if d:
                data += d
                last = time.time()
            elif time.time() - last > 15:
                return None
        tail, data = bytes(data[size:]), bytes(data[:size])
        t = time.time()
        while b"bytes left" not in tail:
            tail += self.s.read(256)
            if time.time() - t > 15:
                return None
        board = tail[tail.find(b"crc ") + 4:].split(b",")[0].decode("ascii", "replace").strip().lower()
        if board != "%08x" % (zlib.crc32(data) & 0xFFFFFFFF) or b" 0 bytes left" not in tail:
            return None
        return data

    def put(self, data, path):
        """True when the board took the file and its CRC of the bytes matches."""
        self.s.reset_input_buffer()
        self.s.write(("F%s,%d\n" % (path, len(data))).encode())
        self.s.flush()
        reply = b""
        t = time.time()
        # ("[sdput] ready" in full: a refusal says "... is on the card already", and the file's bytes must never follow that)
        while b"[sdput] ready" not in reply and b"FAILED" not in reply and b"can't" not in reply and time.time() - t < 20:
            reply += self.s.read(256)
        if b"[sdput] ready" not in reply or b"FAILED" in reply:
            text = reply.decode("utf-8", "replace").strip()
            if "the toy is on" in text:
                return "the toy is on"
            print("  the board did not take %s: %s" % (path, text))
            return False
        tail = reply[reply.find(b"[sdput] ready") + 13:]  # (a folder or an empty file is "done" in the same breath)
        for offset in range(0, len(data), 4096):
            self.s.write(data[offset:offset + 4096])
            t = time.time()
            ack = b""
            while ack in (b"", b"\r", b"\n") and time.time() - t < 30:  # (the end of the "ready" line may still be on its way)
                ack = self.s.read(1)
            if ack != b".":
                tail = ack + self.s.read(400)
                break
        t = time.time()
        while b"[sdput] done" not in tail and b"FAILED" not in tail and time.time() - t < 90:
            tail += self.s.read(256)
        while not tail.endswith(b"\n") and time.time() - t < 92:
            tail += self.s.read(256)
        text = tail.decode("utf-8", "replace")
        if "[sdput] done" not in text:
            print("  %s: the board reports: %s" % (path, text.strip()))
            return False
        got = text.split("crc ")[1].split(",")[0].strip().lower()
        return got == "%08x" % (zlib.crc32(data) & 0xFFFFFFFF)


def local(folder, path):
    return os.path.join(folder, *path.strip("/").split("/"))


def crc_of_file(name):
    crc = 0
    with open(name, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            crc = zlib.crc32(block, crc)
    return "%08x" % (crc & 0xFFFFFFFF)


def load_list(folder):
    name = os.path.join(folder, LIST_NAME)
    if not os.path.exists(name):
        return None
    with open(name, encoding="utf-8") as f:
        return json.load(f)


def save_list(folder, entries):
    with open(os.path.join(folder, LIST_NAME), "w", encoding="utf-8") as f:
        json.dump(entries, f, indent=0)


def pull(board, folder):
    """Every file of the card into the folder. A file the folder already has is asked for again only if the card's checksum of it
    differs (so a second pull, right before the card is changed, only takes what was played since)."""
    os.makedirs(folder, exist_ok=True)
    listing = board.listing()
    total = sum(size for _, size in listing if size is not None)
    print("The card has %d files, %.1f MB." % (sum(1 for _, s in listing if s is not None), total / 1e6))
    entries, done, fetched, t0 = [], 0, 0, time.time()
    for path, size in listing:
        name = local(folder, path)
        if size is None:
            os.makedirs(name, exist_ok=True)
            entries.append({"path": path, "dir": True})
            continue
        os.makedirs(os.path.dirname(name), exist_ok=True)
        crc = None
        if os.path.exists(name) and os.path.getsize(name) == size:
            card = board.card_crc(path)
            if card and card == (size, crc_of_file(name)):
                crc = card[1]
        if crc is None:
            for attempt in range(3):
                data = board.when_off(lambda: board.get(path))
                if data is not None and len(data) == size:
                    break
                print("  %s did not arrive whole: again" % path)
                time.sleep(2)
            else:
                sys.exit("%s could not be read from the card." % path)
            with open(name, "wb") as f:
                f.write(data)
            crc = "%08x" % (zlib.crc32(data) & 0xFFFFFFFF)
            fetched += 1
        entries.append({"path": path, "size": size, "crc": crc})
        save_list(folder, entries)
        done += size
        print("\r  %5.1f%%  %s%s" % (100.0 * done / max(total, 1), path[-60:], " " * 20), end="", flush=True)
    save_list(folder, entries)
    print("\nPulled: %d files fetched, %d already the same, in %.0f s. The list is %s." %
          (fetched, sum(1 for e in entries if "size" in e) - fetched, time.time() - t0, os.path.join(folder, LIST_NAME)))
    return entries


def check(board, folder):
    """The card against the folder: the same files, each with the folder's size and checksum. True if they are the same."""
    entries = load_list(folder)
    if entries is None:
        sys.exit("No %s in %s: pull first." % (LIST_NAME, folder))
    listing = board.listing()
    on_card = {path: size for path, size in listing}
    wanted = {e["path"]: e.get("size") for e in entries}
    bad = []
    for path in wanted:
        if path not in on_card:
            bad.append("missing on the card: " + path)
    for path in on_card:
        if path not in wanted:
            bad.append("only on the card: " + path)
    total = sum(e["size"] for e in entries if "size" in e)
    done = 0
    for e in entries:
        if "size" not in e or e["path"] not in on_card:
            continue
        card = board.card_crc(e["path"])
        if card != (e["size"], e["crc"]):
            bad.append("differs: %s (card %s, folder %s)" % (e["path"], card, (e["size"], e["crc"])))
        if crc_of_file(local(folder, e["path"])) != e["crc"]:
            bad.append("the folder's own copy is not what was pulled: " + e["path"])
        done += e["size"]
        print("\r  %5.1f%%  %s%s" % (100.0 * done / max(total, 1), e["path"][-60:], " " * 20), end="", flush=True)
    print()
    for line in bad:
        print("  " + line)
    print("The card and the folder are the same: %d files, %.1f MB." % (sum(1 for e in entries if "size" in e), total / 1e6)
          if not bad else "%d differences." % len(bad))
    return not bad


def push(board, folder):
    """Every file of the folder onto the card, in the list's order, skipping what the card already has with the same contents."""
    entries = load_list(folder)
    if entries is None:
        sys.exit("No %s in %s: pull first." % (LIST_NAME, folder))
    on_card = {path: size for path, size in board.listing()}
    total = sum(e["size"] for e in entries if "size" in e)
    done, sent, t0 = 0, 0, time.time()
    for e in entries:
        path = e["path"]
        if "size" not in e:  # a folder, made where it was in the card's order
            if path not in on_card and board.when_off(lambda: board.put(b"", path + "/")) is not True:
                sys.exit("The folder %s could not be made on the card." % path)
            continue
        with open(local(folder, path), "rb") as f:
            data = f.read()
        if "%08x" % (zlib.crc32(data) & 0xFFFFFFFF) != e["crc"] or len(data) != e["size"]:
            sys.exit("%s in the folder is not what was pulled: nothing more is sent." % path)
        if path in on_card and path in BOARD_LOGS and board.card_crc(path) != (e["size"], e["crc"]):
            board.line_reply("D%s" % path + chr(10), ("[card]",), 20)  # the new card's own few minutes of log
            del on_card[path]
        if path in on_card:
            if board.card_crc(path) != (e["size"], e["crc"]):
                sys.exit("%s is on the card already with other contents: the board does not write over it. Nothing more is sent." % path)
        else:
            for attempt in range(3):
                ok = board.when_off(lambda: board.put(data, path))
                if ok and board.card_crc(path) == (e["size"], e["crc"]):
                    break
                print("  %s did not get there whole: again" % path)
                time.sleep(3)
                if path in {p for p, _ in board.listing()}:
                    sys.exit("%s is on the card but not whole, and the board does not write over it: stopping." % path)
            else:
                sys.exit("%s could not be written to the card." % path)
            sent += 1
        done += e["size"]
        print("\r  %5.1f%%  %s%s" % (100.0 * done / max(total, 1), path[-60:], " " * 20), end="", flush=True)
    print("\nPushed: %d files sent, %d were there already, in %.0f s." % (sent, sum(1 for e in entries if "size" in e) - sent, time.time() - t0))


def keep_alive_until_enter(board, text):
    """Waits for Enter, sending a byte the board ignores every 30 s so that its hold does not run out."""
    import threading
    pressed = threading.Event()
    threading.Thread(target=lambda: (input(text), pressed.set()), daemon=True).start()
    while not pressed.wait(30):
        board.s.write(b"\n")
        board.s.flush()


def move(board, folder):
    line = board.when_off(lambda: board.line_reply("H", ("[card]",), 60))
    if "hold: the toy stands still" not in line:
        sys.exit("The board did not hold the toy: %s" % line)
    print("The toy is held still.")
    try:
        pull(board, folder)
        print(board.line_reply("E", ("[card]",), 20))
        keep_alive_until_enter(board, "Take the card out, put the new one in, then press Enter here ... ")
        line = board.line_reply("m", ("[card] mounted",), 30)
        print(line)
        if "type 0" in line or "card 0 MB" in line:
            sys.exit("The board cannot read the new card (it must be FAT32). Put the old card back and run:  cardcopy.py resume")
        push(board, folder)
        line = board.line_reply("m", ("[card] mounted",), 30)
        print(line)
        if "NOT open" in line:
            sys.exit("The game's image did not open on the new card. Put the old card back and run:  cardcopy.py resume")
        if not check(board, folder):
            sys.exit("The new card is not the same as the folder. The toy is still held; put the old card back and run:  cardcopy.py resume")
    except SystemExit:
        print("The toy is still held (for 15 minutes). With the card it should run from in the slot:  cardcopy.py resume")
        raise
    print(board.line_reply("H", ("[card]",), 20))


def resume(board):
    """After a move that stopped half-way: the card in the slot is started and the toy goes on."""
    print(board.line_reply("m", ("[card] mounted", "[card] FAILED"), 30))
    line = board.line_reply("H", ("[card]",), 20)
    if "hold: the toy stands still" in line:  # it was not held: that H held it, so once more
        line = board.line_reply("H", ("[card]",), 20)
    print(line)


def main():
    sys.stdout.reconfigure(errors="replace")  # whatever the board printed can be shown
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("what", choices=["pull", "check", "push", "move", "resume", "list"])
    ap.add_argument("folder", nargs="?", help="the folder on this PC")
    ap.add_argument("--port", help="serial port of the board, e.g. COM9")
    args = ap.parse_args()
    if args.what not in ("resume", "list") and not args.folder:
        ap.error("the folder is missing")
    board = Board(boardlink.choose_port(args.port))
    if args.what == "list":
        for path, size in board.listing():
            print("%12s  %s" % ("folder" if size is None else size, path))
    elif args.what == "pull":
        pull(board, args.folder)
    elif args.what == "check":
        sys.exit(0 if check(board, args.folder) else 1)
    elif args.what == "push":
        push(board, args.folder)
    elif args.what == "move":
        move(board, args.folder)
    else:
        resume(board)


if __name__ == "__main__":
    main()
