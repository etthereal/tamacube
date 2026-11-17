"""Makes a copy of a Tamagotchi Smart ROM image in which the pet stands in the middle of the home room.

    python tools/smart/centre_pet_rom.py roms/smart.bin roms/smart_centred.bin
    python tools/smart/centre_pet_rom.py --check roms/smart_centred.bin        -> says which of the six words an image has

The input is never changed, and the output must be a different file. The image can be the clean ROM or a dump with a saved game in it: the
six words are in the game's script data, which the game never rewrites.

What is patched. The home room starts one "controller" script by the pet's condition (the switch at 0x02e0xx..0x02e5b4 and a few other
callers, all through the object spawn at 0x019e0c, at the room's middle 64,64). The controller then spawns the pet's animation at a place
relative to that middle. Most conditions already use x 0 (the middle) at floor height y 56; these four put the pet to the right:

    script 0x16f  normal idle             spawn 0x1ab at (38, 56)
    script 0x171  happy, hearts above     spawn 0x1ad at (38, 56), and the hearts (command 0x0f, effect 0x0d) at x 38
    script 0x174  with a speech bubble    spawn 0x1b5 at (38, 56)
    script 0x16e  crying, speech bubble   spawn 0x1aa at (30, 56), twice

Each x becomes 0. The animations themselves (0x1ab, 0x1ad, 0x1b5, 0x1aa) only move in relative steps, so the pet stays where it was
spawned, and its accessory is part of the same sprites. Left alone on purpose: script 0x170 (the pet sitting on the sofa, at -28,10), the
egg and baby scripts, and every other scene (meals, the toilet, items, deliveries, visitors...), where the pet stands at the right
because something else stands at the left. Touch is not affected: the game reads four fixed zones, not the pet's place.

The six commands are found by their words, not by address: the script data sits at different places in different builds (the English
patch 1.4 has the normal idle's x at CPU word 0x37b681, "TMGC_Smart_FW_RAW_[ENG]" at 0x37b210). Each must be there exactly once.
Addresses printed are CPU word addresses; the file offset is (address - 0x9000) * 2, little-endian words. Script ids map to addresses
through an offset table (address = base + 2 * table[id]; in the 1.4 patch the table is at 0x379384 and the base 0x379c94).
"""
import argparse
import hashlib
import os
import struct
import sys

SIZE = 16 * 1024 * 1024
# (the command's words, index of the x word in them, the original x, what it is). The x word is matched as the original or as 0.
SITES = [
    ([0x0091, 0xA810, 0x01AA, None, 0x0038], 3, 0x001E, "script 0x16e (crying): pet x, first spawn"),
    ([0x0091, 0xAA10, 0x01AA, None, 0x0038], 3, 0x001E, "script 0x16e (crying): pet x, second spawn"),
    ([0x0091, 0xA810, 0x01AB, None, 0x0038], 3, 0x0026, "script 0x16f (normal idle): pet x"),
    ([0x0091, 0xAA10, 0x01AD, None, 0x0038], 3, 0x0026, "script 0x171 (happy): pet x"),
    ([0x01AD, None, 0x0038, 0x003C, 0xA00F, 0x000D, None, 0x0200], 6, 0x0026, "script 0x171 (happy): hearts x"),
    ([0x0091, 0xA810, 0x01B5, None, 0x0038], 3, 0x0026, "script 0x174 (speech bubble): pet x"),
]


def find_all(data, words):
    """word-aligned places where the words occur (None matches any word): CPU word addresses of the first word"""
    first = next(i for i, w in enumerate(words) if w is not None)
    run = []
    for w in words[first:]:
        if w is None: break
        run.append(w)
    key = struct.pack("<%dH" % len(run), *run)
    out = []
    at = data.find(key)
    while at >= 0:
        start = at - first * 2
        if at % 2 == 0 and start >= 0 and start + len(words) * 2 <= len(data):
            got = struct.unpack_from("<%dH" % len(words), data, start)
            if all(w is None or w == g for w, g in zip(words, got)):
                out.append(start // 2 + 0x9000)
        at = data.find(key, at + 2)
    return out


def locate(data):
    """per site: (address of the x word or None, 'original' / 'patched' / why not, what it is)"""
    out = []
    for words, xi, old, what in SITES:
        hits = []
        for value, state in ((old, "original"), (0x0000, "patched")):
            w = list(words); w[xi] = value
            # in the hearts command the pet's x just before is free: it may be patched or not
            hits += [(a + xi, state) for a in find_all(data, w)]
        if len(hits) == 1: out.append((hits[0][0], hits[0][1], what))
        else: out.append((None, "not found" if not hits else "found %d times" % len(hits), what))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--check", action="store_true", help="only report what the image has")
    ap.add_argument("rom", help="the ROM image to read (16 MB)")
    ap.add_argument("out", nargs="?", help="the patched copy to write")
    args = ap.parse_args()

    data = bytearray(open(args.rom, "rb").read())
    if len(data) != SIZE:
        sys.exit("%s is %d bytes, not the Smart's 16 MB image" % (args.rom, len(data)))
    sites = locate(data)
    for addr, state, what in sites:
        where = "%06x (file 0x%06x)" % (addr, (addr - 0x9000) * 2) if addr is not None else "-" * 22
        print("  %s  %-14s %s" % (where, state, what))
    if args.check:
        return
    if not args.out:
        sys.exit("give the output file too (or --check)")
    if os.path.exists(args.out) and os.path.samefile(args.rom, args.out):
        sys.exit("the output must be a different file: the input is never changed")
    if any(state != "original" for _, state, _ in sites):
        sys.exit("not patched: the six commands are not all there, unpatched and exactly once (see above)")
    for addr, _, _ in sites:
        struct.pack_into("<H", data, (addr - 0x9000) * 2, 0x0000)
    with open(args.out, "wb") as f:
        f.write(data)
    print("wrote %s: %d words changed, md5 %s" % (args.out, len(sites), hashlib.md5(data).hexdigest()))


if __name__ == "__main__":
    main()
