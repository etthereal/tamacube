"""Makes a copy of a Tamagotchi Smart ROM image that feels faster: shorter waits between screens, quicker taps, brisker animations.

    python tools/smart/speed_rom.py safe roms/smart_centred.bin roms/smart_fast_safe.bin
    python tools/smart/speed_rom.py full roms/smart_centred.bin roms/smart_fast_full.bin
    python tools/smart/speed_rom.py full-keepdelay roms/smart_centred.bin OUT -> "full" (or "safe-keepdelay": "safe") without the shorter save delay
    python tools/smart/speed_rom.py --check roms/smart_fast_full.bin          -> says what an image has

The input is never changed, and the output must be a different file. It works on the plain ROM or on one already made by
centre_pet_rom.py (the two tools touch different words). The clock, the pet's needs and the idle time-outs are not affected by any
of these: they follow the clock chip, or count frames against fixed limits.

"safe": how long things take, not how they play
  save delay   Before every save the game runs an empty loop, a 32-bit counter up to 1,000,000 (0x091a32..0x091a45, in the routine
               0x091a1f that stops the sound and the picture around a flash write). It is the black screen between screens, about
               1.5 s in the emulator. The count becomes 100,000.
  fades        Every fade starts through 0x0607e5 with a step of 3 (of 32) a frame, 11 frames each way. The step is doubled there.

"full": safe, and
  tap hold     A touch on a zone starts a 12-frame countdown (the ripple); the tap counts only if the finger is still down at the end.
               It becomes 6 frames. A swipe is two zones in a row: with a shorter hold it has to leave its first zone sooner.
  timers       Each scene's update passes a time step of 1/30 s (0x0888) to its timers: the pause after a tap, the menu's page slide.
               It becomes 1/20 s (0x0ccc).
  script waits The object scripts hold each command for a count of frames (15 for most of the pet's poses), one off per step at
               0x01aa5b. They now count down by 2, never below 0, so the animations run at twice the pace.

"touch": fades, timers and script waits as in "full", the game's own save delay, and taps that count when the finger is let go
  release taps A tap of any length counts, 5 frames after the release; a finger that rests does nothing; a finger that moves on to
               another zone is a swipe. See TOUCH below. This is the set to use on a real toy: "full" (with the shorter save delay)
               restarted in a loop on one, the same changes without it ran.

Checked on the PC emulator only (docs: the session notes "smart-speed-investigation.md"). Not known for a real toy: how long the save
delay really is there, whether a sound that is still playing at a save gets cut, and how the toy's own touch sensing adds to the tap time.

Addresses are CPU word addresses; the file offset is (address - 0x9000) * 2, little-endian words.
"""
import argparse
import hashlib
import os
import struct
import sys

SIZE = 16 * 1024 * 1024
SAVE_DELAY = 100000          # iterations of the delay loop before a save (the game: 1,000,000)
TAP_HOLD = 6                 # frames a zone must stay touched (the game: 12)
TIMER_STEP = 0x0CCC          # the scenes' time step, 16.16 seconds (the game: 0x0888 = 1/30 s)


def save_delay(count):
    last = count - 1         # the loop runs while the counter is <= this
    hi, lo = last >> 16, last & 0xFFFF
    assert hi < 0x40
    return [(0x091A36, 0x484F, 0x4840 | hi, "save delay: high word of the count"),
            (0x091A39, 0x484F, 0x4840 | hi, "save delay: high word of the count (second test)"),
            (0x091A3D, 0x423F, lo, "save delay: low word of the count")]


# (CPU word address, original word, new word, what it is)
FADES = [(0x060800, 0xB87F, 0x9944, "fades: the step is doubled (r4 &= 3f -> r4 <<= 1)")]
TAPS = [(a, 0x0C00, TAP_HOLD << 8, "tap hold, zone %d: frames in the high byte" % z) for a, z in ((0x020A82, 1), (0x020B0E, 8), (0x020B9A, 2), (0x020C26, 4))]
TIMERS = [(0x017494, 0x0888, TIMER_STEP, "timers: the scenes' time step")]
# Taps on release. Every screen lists its touch handlers by type; the type picks a routine from the table at 0x095889. Types 6..9 are
# the menus' and the home room's zone handlers: a 12-frame hold. Types 2..5 are the game's own release handlers for the same zones (in
# the same order: zones 1, 8, 2, 4): the zone is touched, everything is let go, and if nothing is touched for a while the tap counts;
# moving on to another zone cancels it, so a swipe never fires the icon under its start. The table entries of 6..9 are pointed at 2..5.
# The release handlers' own timers are 10 frames of no touch before a press counts and 10 after the release; they become 2 and
# TAP_GRACE. The swipe handlers of the same screens (types 10..13: one side let go, the other touched within 10 frames) get TAP_GRACE
# as their window too, so a tap and a swipe can never both fire.
TAP_GRACE = 4
TOUCH = ([(a, old, new, "release taps: handler of type %d" % t) for t, a, old, new in ((6, 0x095895, 0x0A50, 0x0588), (7, 0x095897, 0x0ADC, 0x06BA), (8, 0x095899, 0x0B68, 0x07EC), (9, 0x09589B, 0x0BF4, 0x091E))]
         + [(a, 0x0A00, 0x0200, "release taps: frames of no touch before a press counts") for a in (0x0205D2, 0x020704, 0x020836, 0x020968)]
         + [(a, 0x0A00, TAP_GRACE << 8, "release taps: frames after the release") for a in (0x020647, 0x020779, 0x0208AB, 0x0209DD)]
         + [(a, 0x0A00, TAP_GRACE << 8, "swipes: frames between the two sides") for a in (0x020CEB, 0x020DB0, 0x020E75, 0x020F3A)])
# r4 -= 1 and the store through a recomputed pointer become: r4 -= 2; jge +1; r4 = 0; ds:[r3] = r4; bp -= 0x47; three nops
SCRIPT_OLD = [0x2841, 0x9400, 0x9601, 0x2B0D, 0x0047, 0x044D, 0x1640, 0xF02B, 0xD8E2]
SCRIPT_NEW = [0x2842, 0x2E01, 0x9840, 0xD8E3, 0x2B0D, 0x0047, 0xF165, 0xF165, 0xF165]
SCRIPTS = [(0x01AA5B + i, SCRIPT_OLD[i], SCRIPT_NEW[i], "script waits count down by 2 (word %d of 9)" % (i + 1)) for i in range(9) if SCRIPT_OLD[i] != SCRIPT_NEW[i]]
# words that must be as expected around the patches, so another ROM version is refused instead of being patched in the wrong place
CONTEXT = [(0x091A32, [0x9800, 0xD802, 0x9801, 0xD803]), (0x091A3C, [0x490C]), (0x091A3E, [0x9E07]),
           (0x0607FF, [0x9806]), (0x060801, [0xFE00, 0x970B, 0x0B28]),
           (0x020A81, [0xA50C]), (0x020B0D, [0xA50C]), (0x020B99, [0xA50C]), (0x020C25, [0xA50C]),
           (0x017493, [0x950A]), (0x017495, [0x9640]),
           (0x095889, [0x02B2, 0x0002, 0x041D, 0x0002, 0x0588, 0x0002, 0x06BA, 0x0002, 0x07EC, 0x0002, 0x091E, 0x0002]), (0x095896, [0x0002]), (0x095898, [0x0002]), (0x09589A, [0x0002]), (0x09589C, [0x0002]),
           (0x0205D1, [0xA50C]), (0x020703, [0xA50C]), (0x020835, [0xA50C]), (0x020967, [0xA50C]), (0x020646, [0xA50C]), (0x020778, [0xA50C]), (0x0208AA, [0xA50C]), (0x0209DC, [0xA50C]),
           (0x020CEA, [0xA50C]), (0x020DAF, [0xA50C]), (0x020E74, [0xA50C]), (0x020F39, [0xA50C]),
           (0x01AA53, [0x0B0D, 0x0047, 0x9600, 0x9801, 0x064D, 0x1840, 0xF02C, 0x98E3]), (0x01AA64, [0x0B0D, 0x0047, 0x9600, 0x9801])]
SETS = {"safe": save_delay(SAVE_DELAY) + FADES, "full": save_delay(SAVE_DELAY) + FADES + TAPS + TIMERS + SCRIPTS}
# for finding which change a real toy does not take: the same sets with the game's own save delay left in
SETS["safe-keepdelay"] = FADES
SETS["full-keepdelay"] = FADES + TAPS + TIMERS + SCRIPTS
# what a real toy took (10 November 2026: "full-keepdelay" ran, "full" restarted in a loop), with taps on release instead of a shorter hold
SETS["touch"] = FADES + TIMERS + SCRIPTS + TOUCH
GROUPS = [("save delay", save_delay(SAVE_DELAY)), ("fades", FADES), ("tap hold", TAPS), ("timers", TIMERS), ("script waits", SCRIPTS), ("release taps", TOUCH)]


def word(data, addr):
    return struct.unpack_from("<H", data, (addr - 0x9000) * 2)[0]


def report(data):
    """per group: 'original', 'patched', or 'other'; and whether the words around the patches are the expected ones"""
    out = []
    for name, patches in GROUPS:
        if all(word(data, a) == old for a, old, new, _ in patches): out.append((name, "original"))
        elif all(word(data, a) == new for a, old, new, _ in patches): out.append((name, "patched"))
        else: out.append((name, "other (" + " ".join("%06x=%04x" % (a, word(data, a)) for a, old, new, _ in patches if word(data, a) not in (old, new)) + ")"))
    context_ok = all(word(data, base + i) == v for base, ws in CONTEXT for i, v in enumerate(ws))
    return out, context_ok


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--check", action="store_true", help="only report what the image has")
    ap.add_argument("args", nargs="+", help="safe|full IN OUT, or with --check: IMAGE")
    a = ap.parse_args()
    if a.check:
        if len(a.args) != 1: sys.exit("--check takes one image")
        which, rom, out = None, a.args[0], None
    else:
        if len(a.args) != 3 or a.args[0] not in SETS: sys.exit("usage: speed_rom.py %s IN OUT" % "|".join(SETS))
        which, rom, out = a.args

    data = bytearray(open(rom, "rb").read())
    if len(data) != SIZE:
        sys.exit("%s is %d bytes, not the Smart's 16 MB image" % (rom, len(data)))
    groups, context_ok = report(data)
    for name, state in groups:
        print("  %-13s %s" % (name, state))
    if not context_ok:
        print("  the words around the patches are not the expected ones: another ROM version?")
    if a.check:
        return
    if os.path.exists(out) and os.path.samefile(rom, out):
        sys.exit("the output must be a different file: the input is never changed")
    if not context_ok or any(state != "original" for _, state in groups):
        sys.exit("not patched: this is not a ROM without speed patches that this tool knows (see above)")
    for addr, old, new, what in SETS[which]:
        struct.pack_into("<H", data, (addr - 0x9000) * 2, new)
    with open(out, "wb") as f:
        f.write(data)
    print("wrote %s (%s): %d words changed, md5 %s" % (out, which, len(SETS[which]), hashlib.md5(data).hexdigest()))


if __name__ == "__main__":
    main()
