"""Copy Tamagotchi Smart download cards (TamaSma Cards) onto the board's microSD card, where the Smart app's menu finds them.

    python tools/smart_cards.py --port COM9 "C:/path/to/Tamasmart_english_cards"     copy every card in the folder
    python tools/smart_cards.py --port COM9 --dry-run "C:/path/to/cards"             only say what it would do
    python tools/smart_cards.py --port COM9 --list                                    what the board has, and what is in its slot

The folder may hold card images (.bin) or zips with one inside; a zip is read in memory, nothing is unpacked. A card image is the
card's whole flash chip: 128 KB, 1 MB or 2 MB, with "BANDAINTPD_0_0_0TAMASUMA_TIM0000" at byte 16. Anything else is left out.
Each card becomes /dlc_smart/<name>.bin; the name is the file's, tidied ("TamaSmaCard_PuiPuiMolcarFriends_English.bin" ->
"Pui Pui Molcar Friends"). A card the board already has with the same size is not sent again (--overwrite sends it anyway).

The board must be running the Smart app. The game stands still while a file is copied (about 10 s per MB). Then, on the board: hold C
for the menu, TamaSma Card, pick one; in the game: Connect, TamaSma Card, Download.
"""
import argparse
import os
import re
import sys
import time
import zipfile
import zlib

import boardlink

CARD_FOLDER = "/dlc_smart"
MAGIC = b"BANDAINTPD_0_0_0TAMASUMA_TIM0000"
SIZES = (0x20000, 0x40000, 0x80000, 0x100000, 0x200000, 0x400000)
NAME_MAX = 40  # the board's menu shows this much


def is_card(data):
    return len(data) in SIZES and data[0x10:0x30] == MAGIC


def tidy_name(file_name):
    name = os.path.splitext(os.path.basename(file_name))[0]
    name = re.sub(r"^TamaSmaCard[_ ]*", "", name, flags=re.I)
    name = re.sub(r"[_ ]*English(V\d+)?$", "", name, flags=re.I)
    name = name.replace("_", " ")
    name = re.sub(r"(?<=[a-z0-9])(?=[A-Z])", " ", name)        # fooBar -> foo Bar, 1996Friends -> 1996 Friends
    name = re.sub(r"(?<=[A-Z])(?=[A-Z][a-z])", " ", name)      # VRHeadset -> VR Headset
    name = re.sub(r"[^A-Za-z0-9 '&+.-]", "", name)             # what a FAT name and the menu's font both take
    name = re.sub(r"\s+", " ", name).strip()
    return name[:NAME_MAX].strip() or "Card"


def find_cards(folder):
    """[(name, data, where it came from)], one per distinct card image, in name order."""
    found = {}
    skipped = []
    for root, _, files in os.walk(folder):
        for f in sorted(files):
            path = os.path.join(root, f)
            if f.lower().endswith(".bin"):
                with open(path, "rb") as h:
                    candidates = [(f, h.read())]
            elif f.lower().endswith(".zip"):
                candidates = []
                try:
                    with zipfile.ZipFile(path) as z:
                        for info in z.infolist():
                            if info.filename.lower().endswith(".bin") and info.file_size <= SIZES[-1]:
                                candidates.append((info.filename, z.read(info)))
                except zipfile.BadZipFile:
                    skipped.append((path, "not a zip that can be read"))
                    continue
            else:
                continue
            for inner, data in candidates:
                if not is_card(data):
                    skipped.append((path if inner == f else path + " : " + inner, "not a TamaSma Card image"))
                    continue
                name = tidy_name(inner)
                crc = zlib.crc32(data)
                if any(c == crc for _, c, _ in found.values()):
                    continue  # the same card twice
                while name.lower() in found:
                    name += " 2"
                found[name.lower()] = (name, crc, (data, path))
    cards = [(name, data, path) for name, _, (data, path) in found.values()]
    cards.sort(key=lambda c: c[0].lower())
    return cards, skipped


def read_reply(s, command, end_marker, wait=6.0):
    s.reset_input_buffer()
    s.write((command + "\n").encode())
    s.flush()
    out = b""
    end = time.time() + wait
    while time.time() < end and end_marker not in out:
        out += s.read(4096)
    return out.decode("utf-8", "replace")


def board_cards(s):
    """({lower-case name: bytes}, the card in the slot or None, True when the Smart app answered)."""
    reply = read_reply(s, "V", b" cards in ")
    files = {}
    slot = None
    for line in reply.splitlines():
        line = line.strip()
        m = re.match(r"\[tamasma\] file (.+)\.bin (\d+)$", line)
        if m:
            files[m.group(1).lower()] = int(m.group(2))
        m = re.match(r"\[tamasma\] slot: (.+?), \d+ bytes", line)
        if m:
            slot = m.group(1)
    return files, slot, " cards in " in reply


def upload(s, data, card_path, progress):
    """Through the board's `F` command (as boardlink.upload_file, from memory). True when the board's checksum matches."""
    expected = zlib.crc32(data) & 0xFFFFFFFF
    s.reset_input_buffer()
    s.write(("F%s,%d\n" % (card_path, len(data))).encode())
    s.flush()
    reply = b""
    t = time.time()
    while b"ready" not in reply and time.time() - t < 15:
        reply += s.read(256)
    if b"ready" not in reply:
        print("  the board did not accept the file: %s" % reply.decode("utf-8", "replace").strip())
        return False
    for offset in range(0, len(data), 4096):
        s.write(data[offset:offset + 4096])
        ack = b""
        for _ in range(100):
            ack = s.read(1)
            if ack:
                break
        if ack != b".":
            print("  no acknowledgement at byte %d: %r" % (offset, s.read(200)))
            return False
        if (offset // 4096) % 16 == 0:
            progress(offset, len(data))
    tail = b""
    t = time.time()
    while b"[sdput] done" not in tail and b"FAILED" not in tail and time.time() - t < 60:
        tail += s.read(256)
    text = tail.decode("utf-8", "replace")
    if "[sdput] done" not in text:
        print("  the board reports: %s" % text.strip())
        return False
    got = text.split("crc ")[1].split(",")[0].strip() if "crc " in text else ""
    return got.lower() == "%08x" % expected


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("folder", nargs="?", help="a folder of card images (.bin) or zips of them")
    ap.add_argument("--port", help="serial port of the board, e.g. COM9")
    ap.add_argument("--dry-run", action="store_true", help="only say what would be copied")
    ap.add_argument("--list", action="store_true", help="show the cards on the board and the one in the slot")
    ap.add_argument("--overwrite", action="store_true", help="send cards the board already has")
    args = ap.parse_args()
    if not args.folder and not args.list:
        ap.error("give a folder of cards, or --list")

    cards, skipped = find_cards(args.folder) if args.folder else ([], [])
    for path, why in skipped:
        print("left out: %s (%s)" % (path, why))
    if args.folder:
        print("%d cards found" % len(cards))
    if args.dry_run:
        for name, data, path in cards:
            print("  %-40s %4d KB   from %s" % (name, len(data) // 1024, path))
        return

    s = boardlink.open_port(boardlink.choose_port(args.port))
    try:
        have, slot, answered = board_cards(s)
        if not answered:
            sys.exit("The board did not answer. It must be running the Smart app (this firmware's), with its microSD card in.")
        if args.list:
            print("On the board (%s):" % CARD_FOLDER)
            for name, size in sorted(have.items()):
                print("  %-40s %4d KB" % (name, size // 1024))
            print("In the slot: %s" % (slot or "nothing"))
        sent = failed = 0
        for name, data, path in cards:
            if not args.overwrite and have.get(name.lower()) == len(data):
                print("  %-40s already on the board" % name)
                continue

            def progress(done, total, name=name):
                print("\r  %-40s %3d%%" % (name, 100 * done // total), end="", flush=True)

            ok = upload(s, data, "%s/%s.bin" % (CARD_FOLDER, name), progress)
            print("\r  %-40s %s" % (name, "copied" if ok else "FAILED"))
            sent += ok
            failed += not ok
        if cards:
            print("%d copied, %d failed, %d already there." % (sent, failed, len(cards) - sent - failed))
            print("On the board: hold C for the menu, TamaSma Card, pick one. In the game: Connect, TamaSma Card, Download.")
        sys.exit(1 if failed else 0)
    finally:
        s.close()


if __name__ == "__main__":
    main()
