"""Copy a folder of Tamagotchi P's, iD L, iD or 4U downloads onto the board's microSD card, sorted the way its download menu wants them.

    python tools/dlc_card.py --port COM9 "C:/path/to/Tamagotchi P's"                     copy everything that can be installed
    python tools/dlc_card.py --port COM9 --game idl "C:/path/to/Tamagotchi IDL"          the same for the iD L
    python tools/dlc_card.py --port COM9 --game id "C:/path/to/Tamagotchi iD"            the same for the iD
    python tools/dlc_card.py --port COM9 --game 4u --names dlc_names_4u.c "C:/path/to/Tamagotchi 4U"    the same for the 4U and 4U+
    python tools/dlc_card.py --port COM9 --dry-run "C:/path/to/Tamagotchi P's"           only say what it would do

The 4U's files are the record alone, named by a code. --names takes tamaemu's tools/dlc_names_4u.c for English names; without it, or for an
id it doesn't know, the item is called by its id.

A P's folder with a VDP+ pierce in it (a destination and its recipes) becomes one item. Exact duplicates, and what the game has no known
store for (P's Connection Play recipes and stamp cards, iD L Happy Mail), are left out. A file already copied by an earlier run is not sent again.
"""
import argparse
import json
import os
import re
import struct
import sys
import time
import zlib

import boardlink

CATEGORY = {(0x81, 0x02): "Meals", (0x81, 0x0D): "Snacks", (0x81, 0x33): "Clothing", (0x81, 0x34): "Accessories", (0x81, 0x35): "Accessories",
            (0x81, 0x2A): "Items", (0x81, 0x1F): "Wallpapers", (0x94, 0x47): "Destinations"}
IDL_CATEGORY = {(0x81, 0x02, 1): "Meals", (0x81, 0x0C, 2): "Snacks", (0x81, 0x0D, 2): "Snacks", (0x81, 0x1F, 0): "Wallpapers", (0x81, 0x29, 0): "Seeds",
                (0x81, 0x29, 2): "Daily Items", (0x81, 0x2A, 1): "Items", (0x81, 0x33, 0): "Clothing", (0x81, 0x34, 0): "Accessories",
                (0x81, 0x35, 0): "Accessories", (0x94, 0x47, 2): "Destinations", (0x94, 0x5B, 1): "Games", (0x81, 0x51, 1): "Letters"}
ID_CATEGORY = {(0x01, 0x01, 1): "Meals", (0x01, 0x01, 3): "Snacks", (0x01, 0x04, 1): "Toys", (0x01, 0x06, 0): "Letters", (0x01, 0x07, 0): "Interior",
               (0x01, 0x02, 0): "Accessories", (0x02, 0x03, 1): "Outfits", (0x02, 0x03, 2): "Backdrops"}
FOURU_CATEGORY = {(0x81, 0x01, 1): "Meals", (0x81, 0x02, 1): "Meals", (0x81, 0x01, 2): "Snacks", (0x81, 0x0D, 2): "Snacks", (0x81, 0x1F, 0): "Interior",
                  (0x81, 0x33, 0): "Clothes", (0x81, 0x34, 0): "Accessories", (0x81, 0x35, 0): "Accessories", (0x94, 0x5B, 1): "Game Center",
                  (0x94, 0x5B, 2): "Door Icon", (0x94, 0x47, 2): "Door Icon", (0x94, 0x48, 3): "Characters"}
# 4U games tamaemu has no English name for, by the name in the record: their ids hold raw Shift-JIS, which is no use as a name.
FOURU_RECORD_NAME = {"\u30ed\u30fc\u30e9\u3063\u3061\u30b3\u30fc\u30c7": "Rolatchi Coordinate", "\u30c6\u30a3\u30fc\u30bf\u30a4\u30e0": "Tea Time",
                     "\u30cf\u30ed\u30a6\u30a3\u30f3\u30ca\u30a4\u30c8": "Halloween Night", "\u30dd\u30c3\u30d7\u30b3\u30fc\u30f3": "Popcorn",
                     "\u306f\u3044\u30c1\u30fc\u30ba\u2605": "Say Cheese", "\u3086\u3081\u306e\u30de\u30a4\u30db\u30fc\u30e0": "Dream My Home"}
SKIP_FOLDERS = {"vdp_pack"}  # a second copy of packs that are in the folder anyway
CARD_FOLDER = {"ps": "/dlc", "idl": "/dlc_idl", "id": "/dlc_id", "4u": "/dlc_4u"}
PROGRESS_FILE = {"ps": ".dlc_card_done.json", "idl": ".dlc_card_idl_done.json", "id": ".dlc_card_id_done.json", "4u": ".dlc_card_4u_done.json"}


def checksum_ok(b):
    return len(b) >= 3 and (sum(b[:-2]) & 0xFFFF) == (b[-2] << 8 | b[-1])


def extract(data):
    """The record inside a download, or None."""
    if data[:6] == b"TAMAGO":
        blob = data
    else:
        eoi = data.find(b"\xff\xd9")
        at = data.find(b"TAMAGO", eoi + 2 if eoi >= 0 else 0)
        if at < 0:
            return None
        blob = data[at:]
    declared = 0
    if len(blob) >= 0x4C:
        n = struct.unpack(">I", blob[0x48:0x4C])[0]
        if 0x60 <= n <= len(blob):
            declared = n
    if declared and checksum_ok(blob[:declared]):
        return blob[:declared]
    for slack in range(17):
        c = len(blob) - slack
        if c >= 0x60 and c >= declared and checksum_ok(blob[:c]):
            return blob[:c]
    return None


def record_id(r):
    return r[0x34:0x48].split(b"\0")[0].decode("latin1")


def fouru_item_number(r):
    """The first run of two or more digits in the record's id: one digit would be the 4 of "t4u"."""
    m = re.search(r"\d{2,}", record_id(r))
    return int(m.group(0)) if m and int(m.group(0)) <= 0xFFFF else None


def fouru_label(r, english, file_stem):
    """English name, else a known record name, else the id if it is readable, else the file's own code."""
    rid = record_id(r)
    if (english or {}).get(rid):
        return english[rid]
    own = r[0x06:0x34].decode("utf-16-be", "replace").split("\0")[0].strip()
    own = re.sub(r"^DL_T4UA_", "", own)
    own = re.sub(r"\.jpg$", "", own, flags=re.I)
    if own in FOURU_RECORD_NAME:
        return FOURU_RECORD_NAME[own]
    return rid if rid and all(" " <= c <= "~" for c in rid) else file_stem


def load_names(path):
    """{id: English name} from tamaemu's dlc_names_4u.c."""
    with open(path, encoding="utf-8") as f:
        return dict(re.findall(r'\{ "([^"]+)", "([^"]+)" \}', f.read()))


def kind_of(r, game):
    """'Meals', 'Games', ... , 'pierce' for a part of a VDP pierce, or None when the game has no known store for it."""
    typ, cat, flag = r[0x4E], r[0x50], r[0x51]
    if game == "idl":
        return IDL_CATEGORY.get((typ, cat, flag))
    if game == "id":
        if (typ, r[0x4F], flag) == (0x14, 0x02, 0x00):
            return None if len(r) <= 0x64 else "Games" if r[0x64] == 0x37 else "Destinations"
        return ID_CATEGORY.get((typ, r[0x4F], flag))
    if game == "4u":
        number = fouru_item_number(r)
        within = -1 if number is None else number % 1000
        if (typ, cat, flag) == (0x81, 0x2A, 1):
            if number is None:
                return None
            return "Coupon" if 601 <= within <= 749 else "Decorations" if 801 <= within <= 949 else "TamaDepa"
        if (typ, cat, flag) == (0x81, 0x29, 0):
            return "Bingo" if 301 <= within <= 449 else "Gashapon" if 601 <= within <= 749 else None
        return FOURU_CATEGORY.get((typ, cat, flag))
    if typ == 0x94 and cat == 0x5B:
        return "Games" if flag == 1 else "pierce"
    if typ == 0x81 and cat == 0x29:
        return None if r[0x34:0x41].startswith(b"idn_rec") else "pierce"
    return CATEGORY.get((typ, cat))


def safe(name):
    return re.sub(r'[<>:"/\\|?*]', "", name).strip(" .")


def pack_name(folder):
    """'aikatsu-dream-academy-vdp-plus' -> 'Aikatsu Dream Academy'."""
    name = re.sub(r"\(\d+\)$", "", folder)
    name = re.sub(r"[- ]?vdp\+?(-plus)?(-r\d+|-v\d+)?\s*$", "", name, flags=re.I)
    if name == name.lower():
        name = name.replace("-", " ").title()
    return safe(name) or safe(folder)


def plan(root, game, english=None):
    """[(local path, card path)], the names file's text, and what was left out."""
    files, names, seen, taken = [], [], set(), set()
    extensions = (".bin",) if game == "4u" else (".jpg",)
    left_out = {"no known store": 0, "damaged": 0, "duplicate": 0}
    for folder, subfolders, entries in os.walk(root):
        subfolders[:] = sorted(d for d in subfolders if d not in SKIP_FOLDERS)
        rel = os.path.relpath(folder, root)
        top = "" if rel == "." else rel.split(os.sep)[0]
        for entry in sorted(entries):
            if not entry.lower().endswith(extensions) or entry.startswith("_"):
                continue
            path = os.path.join(folder, entry)
            with open(path, "rb") as f:
                record = extract(f.read())
            if record is None:
                left_out["damaged"] += 1
                continue
            if game != "ps" and record_id(record).startswith("DecoPierce"):  # VDP+ pierce parts: the P's alone (on the iD L they read as Seeds)
                left_out["for the P's"] = left_out.get("for the P's", 0) + 1
                continue
            kind = kind_of(record, game)
            if kind is None:
                left_out["no known store"] += 1
                continue
            if record in seen:
                left_out["duplicate"] += 1
                continue
            seen.add(record)
            stem = safe(entry[:-4])
            if game == "4u":
                stem = safe(fouru_label(record, english, stem))
            if kind == "pierce":
                pack = pack_name(top) if top else stem
                card = "%s/VDP Pierces/%s/%s" % (CARD_FOLDER[game], pack, safe(entry))
                part = re.search(r"(\d-\d)$", stem)
                label = "%s %s" % (pack, part.group(1)) if part else pack
            else:
                extension = entry[-4:].lower()
                label = stem
                n = 1
                while (kind, label.lower()) in taken:  # two different items with one name: the card can only hold one of a file name
                    n += 1
                    label = "%s %d" % (stem, n)
                taken.add((kind, label.lower()))
                card = "%s/%s/%s%s" % (CARD_FOLDER[game], kind, label, extension)
            files.append((path, card))
            names.append("%08x\t%s\n" % (zlib.crc32(record) & 0xFFFFFFFF, label))
    return files, "".join(names), left_out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("folder", help="the folder of downloads on this PC")
    ap.add_argument("--port", help="serial port of the board, e.g. COM9")
    ap.add_argument("--game", choices=sorted(CARD_FOLDER), default="ps", help="whose downloads these are")
    ap.add_argument("--names", help="4U: tamaemu's tools/dlc_names_4u.c, for English names")
    ap.add_argument("--dry-run", action="store_true", help="only say what would be copied")
    args = ap.parse_args()

    files, names, left_out = plan(args.folder, args.game, load_names(args.names) if args.names else None)
    counts = {}
    for _, card in files:
        c = card.split("/")[2]
        counts[c] = counts.get(c, 0) + 1
    print("to copy: %d files, %.1f MB" % (len(files), sum(os.path.getsize(p) for p, _ in files) / 1e6))
    for c in sorted(counts):
        print("  %-14s %d" % (c, counts[c]))
    print("left out:", left_out)
    if args.dry_run:
        return

    done_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), PROGRESS_FILE[args.game])
    done = set(json.load(open(done_path))) if os.path.exists(done_path) else set()
    temp = done_path + ".names"
    with open(temp, "w", encoding="utf-8", newline="\n") as f:
        f.write(names)
    s = boardlink.open_port(boardlink.choose_port(args.port))
    t0 = time.time()
    failed = 0
    todo = [x for x in files if x[1] not in done]
    for i, (path, card) in enumerate(todo):
        if boardlink.upload_file(s, path, card):
            done.add(card)
        else:
            failed += 1
            print("FAILED:", card)
            if failed >= 3:
                break
        if i % 20 == 0 or i == len(todo) - 1:
            print("%d of %d, %.0f s" % (i + 1, len(todo), time.time() - t0), flush=True)
            with open(done_path, "w") as f:
                json.dump(sorted(done), f)
    with open(done_path, "w") as f:
        json.dump(sorted(done), f)
    ok = not failed and boardlink.upload_file(s, temp, CARD_FOLDER[args.game] + "/names.txt")
    os.remove(temp)
    s.close()
    print("Done." if ok else "Not finished: run it again to carry on.")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
