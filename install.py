#!/usr/bin/env python3
"""Tama-emu32 installer: asks which board to use, puts the emulator firmware on it and copies the ROMs to its microSD card.

    python install.py                    interactive (this is what INSTALL.bat runs)
    python install.py --port COM6 --yes  no questions: firmware + ROMs on COM6

Options:
    --port PORT        serial port of the board (default: you are asked)
    --yes              answer every question with its default
    --smart            also install the Tamagotchi Smart app
    --pix              also install the Tamagotchi Pix app (it needs your dump on the card as /pix_party.bin: tools/sdput.py)
    --no-firmware      do not flash, only copy ROMs
    --no-roms          do not copy ROMs
    --overwrite-roms   replace ROMs that are already on the card (the saved games inside them are lost!)
    --flash-rom FILE   put one ROM of up to 4 MB in the chip's own flash, for a board without a card (replaces the one there and its saved game!)
    --flash-smart FILE pack the Smart ROM into the chip's own flash, for a board without a card (replaces its saved game!); use with --smart
    --console          open the serial console when done

What it needs: Python 3.8+, `pip install pyserial esptool` (it offers to do that for you), a USB cable, and a microSD card (FAT32)
in the board for the ROMs. Saved games, Wi-Fi/NVS settings and touch calibration on the board are kept.
"""
import argparse
import json
import os
import re
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "tools"))


def ensure_dependencies():
    missing = []
    for module, package in (("serial", "pyserial"), ("esptool", "esptool")):
        try:
            __import__(module)
        except ImportError:
            missing.append(package)
    if not missing:
        return
    print("This installer needs: %s" % ", ".join(missing))
    if input("Install them now with pip? [Y/n] ").strip().lower() in ("", "y", "yes"):
        subprocess.check_call([sys.executable, "-m", "pip", "install", "--user", *missing])
    else:
        sys.exit("Please install them (python -m pip install %s) and run the installer again." % " ".join(missing))


ensure_dependencies()
import boardlink  # noqa: E402  (needs pyserial)

# ROM files we know, and what they are
KNOWN_ROMS = {
    "plus_color.bin": "Tamagotchi Plus Color",
    "idl.bin": "Tamagotchi iD L",
    "ps_en.bin": "Tamagotchi P's",
    "meets.bin": "Tamagotchi Meets",
    "tamago.bin": "Tamagotchi Tama-Go",
    "friends.bin": "Tamagotchi Friends",
}
SMART_ROM = ("smart.bin", "Tamagotchi Smart")

DEFAULT_OFFSETS = {"bootloader": 0x0, "partitions": 0x8000, "tama": 0x10000, "smart": 0x310000, "pix": 0x210000}
# The app slots (partition table since 2026-11-11: app0 shrank from 0x2F0000 to 0x200000 and its end became app2, the Pix's).
APP_SLOTS = {"tama": ("app0", 0x10000, 0x200000), "smart": ("app1", 0x310000, 0x100000), "pix": ("app2", 0x210000, 0xF0000)}
OTADATA = (0x300000, 0x2000)  # erased so the board boots the Tamagotchi app first
ROM_PARTITION = (0x410000, 0x400000)  # the "rom" partition: a ROM that needs no card
SMART_PARTITION = (0x810000, 0x5F0000)  # the "smartrom" partition: the packed Smart ROM and its saves
STATE_PARTITION = (0xE00000, 0x200000)  # the "state" partition: snapshots of the running games
SMART_MIN_SAVE_ROOM = 0x100000  # keep this much of the partition free for the Smart's saves
# The partitions that hold the owner's saves and ROM copies, which a firmware update must never move: label -> (offset, size).
FIXED_PARTITIONS = {"nvs": (0x9000, 0x5000), "otadata": OTADATA, "app1": APP_SLOTS["smart"][1:], "rom": ROM_PARTITION,
                    "smartrom": SMART_PARTITION, "state": STATE_PARTITION}


def ask(question, default=True, assume_yes=False):
    if assume_yes:
        return default
    suffix = "[Y/n]" if default else "[y/N]"
    answer = input("%s %s " % (question, suffix)).strip().lower()
    return default if not answer else answer in ("y", "yes")


def load_manifest():
    path = os.path.join(HERE, "prebuilt", "manifest.json")
    if os.path.exists(path):
        with open(path) as f:
            return json.load(f)
    return {"version": "?", "offsets": {}}


def esptool(args, port=None, check=True, capture=False):
    cmd = [sys.executable, "-m", "esptool"] + (["--port", port] if port else []) + args
    if capture:
        r = subprocess.run(cmd, capture_output=True, text=True)
        if check and r.returncode:
            raise RuntimeError(r.stdout + r.stderr)
        return r.stdout + r.stderr
    return subprocess.run(cmd, check=check).returncode


def identify_board(port):
    print("Looking at the board on %s ..." % port)
    try:
        text = esptool(["--chip", "esp32s3", "chip-id"], port, capture=True)
    except RuntimeError as e:
        print(e)
        print("\nCould not talk to the chip. Try: unplug the USB cable, hold the BOOT button (key A) while plugging it in,")
        print("then run this installer again. Make sure no other program (serial monitor) is using the port.")
        sys.exit(1)
    mac = re.search(r"MAC:\s*([0-9a-fA-F:]{17})", text)
    chip = re.search(r"Chip type:\s*(.+)", text)
    print("  chip: %s" % (chip.group(1).strip() if chip else "?"))
    print("  MAC:  %s" % (mac.group(1) if mac else "?"))
    if chip and "ESP32-S3" not in chip.group(1):
        sys.exit("This is not an ESP32-S3: the firmware is for the Waveshare ESP32-S3-Touch-AMOLED-2.16 only.")
    return mac.group(1) if mac else "?"


def read_partition_table(path):
    """prebuilt/partitions.bin as {label: (offset, size)}: 32-byte entries starting AA 50, until the first that does not."""
    table = {}
    with open(path, "rb") as f:
        data = f.read()
    for at in range(0, len(data) - 31, 32):
        entry = data[at:at + 32]
        if entry[:2] != b"\xaa\x50":
            break
        offset, size = struct.unpack_from("<II", entry, 4)
        table[entry[12:28].split(b"\0")[0].decode("ascii", "replace")] = (offset, size)
    return table


def check_layout(pre, parts):
    """Refuses to flash a partition table that moves the saves, or an image that is bigger than its slot."""
    table = read_partition_table(os.path.join(pre, "partitions.bin"))
    for label, where in FIXED_PARTITIONS.items():
        if table.get(label) != where:
            sys.exit("prebuilt/partitions.bin puts %s at %s, not at 0x%x size 0x%x as on the board: flashing it would lose saves." % (
                label, "nowhere" if label not in table else "0x%x size 0x%x" % table[label], where[0], where[1]))
    for key, name in parts:
        if key not in APP_SLOTS:
            continue
        label, offset, size = APP_SLOTS[key]
        if table.get(label) != (offset, size):
            sys.exit("prebuilt/partitions.bin does not have %s at 0x%x size 0x%x, where this installer puts %s." % (label, offset, size, name))
        image = os.path.getsize(os.path.join(pre, name))
        if image > size:
            sys.exit("prebuilt/%s is %d bytes, more than its slot %s (%d bytes)." % (name, image, label, size))


def flash_firmware(port, with_smart, with_pix, manifest):
    pre = os.path.join(HERE, "prebuilt")
    offsets = dict(DEFAULT_OFFSETS)
    offsets.update({k: int(v, 0) if isinstance(v, str) else v for k, v in manifest.get("offsets", {}).items()})
    parts = [("bootloader", "bootloader.bin"), ("partitions", "partitions.bin"), ("tama", "tama.bin")]
    if with_smart and not os.path.exists(os.path.join(pre, "smart.bin")):
        print("prebuilt/smart.bin is not here (the Smart app needs code generated from your own Smart dump): installing without it.")
        with_smart = False
    if with_smart:
        parts.append(("smart", "smart.bin"))
    if with_pix and not os.path.exists(os.path.join(pre, "pix.bin")):
        print("prebuilt/pix.bin is not here: installing without the Pix app.")
        with_pix = False
    if with_pix:
        parts.append(("pix", "pix.bin"))
    for key, name in parts:
        path = os.path.join(pre, name)
        if not os.path.exists(path):
            sys.exit("%s is missing. Run  python tools/build.py  first." % path)
    check_layout(pre, parts)
    args = ["--chip", "esp32s3", "--baud", "921600", "write-flash", "--flash-mode", "keep", "--flash-freq", "keep", "--flash-size", "keep"]
    for key, name in parts:
        if key in APP_SLOTS and offsets[key] != APP_SLOTS[key][1]:
            sys.exit("prebuilt/manifest.json puts %s at 0x%x, the partition table at 0x%x: rebuild with tools/build.py." % (name, offsets[key], APP_SLOTS[key][1]))
        args += [hex(offsets[key]), os.path.join(pre, name)]
    print("\nFlashing the firmware (about a minute) ...")
    if esptool(args, port, check=False) != 0:
        sys.exit("Flashing failed. See the messages above.")
    # let the board boot the Tamagotchi app first, whatever was running before: with otadata blank the bootloader takes ota_0 (app0),
    # however many app slots there are. It also matters for a board flashed before app2 existed: its otadata counted two slots, and
    # the same count read against three could pick another app.
    esptool(["--chip", "esp32s3", "erase-region", hex(OTADATA[0]), hex(OTADATA[1])], port, check=False)
    esptool(["--chip", "esp32s3", "--after", "hard-reset", "chip-id"], port, check=False, capture=True)
    print("Firmware installed.")


def flash_rom(port, path):
    size = os.path.getsize(path)
    if size > ROM_PARTITION[1]:
        sys.exit("%s is %.1f MB: the flash has room for %.1f MB." % (path, size / 1048576, ROM_PARTITION[1] / 1048576))
    print("\nPutting %s in the chip's flash (about a minute) ..." % os.path.basename(path))
    # erased first: the board takes everything in the partition for the ROM, and erased granules for unused ones
    if esptool(["--chip", "esp32s3", "erase-region", hex(ROM_PARTITION[0]), hex(ROM_PARTITION[1])], port, check=False) != 0:
        sys.exit("Erasing failed. See the messages above.")
    args = ["--chip", "esp32s3", "--baud", "921600", "write-flash", "--flash-mode", "keep", "--flash-freq", "keep", "--flash-size", "keep",
            hex(ROM_PARTITION[0]), path]
    if esptool(args, port, check=False) != 0:
        sys.exit("Writing the ROM failed. See the messages above.")
    print("ROM installed.")


def flash_smart_rom(port, path):
    import smartpack
    with open(path, "rb") as f:
        rom = f.read()
    print("\nPacking %s ..." % os.path.basename(path))
    pack = smartpack.build_pack(rom)
    for i in range(smartpack.PAGE_COUNT):
        if smartpack.unpack_page(pack, i) != rom[i * smartpack.PAGE:(i + 1) * smartpack.PAGE].ljust(smartpack.PAGE, b"\xff"):
            sys.exit("Packing failed: page %d does not unpack to the original." % i)
    print("  %.2f MB packed, %.2f MB left for saved games" % (len(pack) / 1048576, (SMART_PARTITION[1] - len(pack)) / 1048576))
    if len(pack) + SMART_MIN_SAVE_ROOM > SMART_PARTITION[1]:
        sys.exit("That does not leave enough room in the flash for the saved games.")
    out = os.path.join(HERE, "build", "smart.pack")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "wb") as f:
        f.write(pack)
    print("Putting it in the chip's flash (about a minute) ...")
    # erased first: the save area behind the pack must be blank
    if esptool(["--chip", "esp32s3", "erase-region", hex(SMART_PARTITION[0]), hex(SMART_PARTITION[1])], port, check=False) != 0:
        sys.exit("Erasing failed. See the messages above.")
    args = ["--chip", "esp32s3", "--baud", "921600", "write-flash", "--flash-mode", "keep", "--flash-freq", "keep", "--flash-size", "keep",
            hex(SMART_PARTITION[0]), out]
    if esptool(args, port, check=False) != 0:
        sys.exit("Writing the Smart ROM failed. See the messages above.")
    print("Smart ROM installed.")


def find_roms(with_smart):
    folder = os.path.join(HERE, "roms")
    found = []
    for name, title in KNOWN_ROMS.items():
        path = os.path.join(folder, name)
        if os.path.exists(path):
            found.append((path, "/" + name, title))
    if with_smart:
        path = os.path.join(folder, SMART_ROM[0])
        if os.path.exists(path):
            found.append((path, "/" + SMART_ROM[0], SMART_ROM[1]))
    return found


def copy_roms(port, with_smart, assume_yes, overwrite):
    roms = find_roms(with_smart)
    if not roms:
        print("\nNo ROM files in the roms folder (see roms/README.md). Copy your own .bin dumps there and run this again.")
        return
    print("\nROMs in the roms folder:")
    for path, card, title in roms:
        print("  %-16s %-24s %5.1f MB" % (os.path.basename(path), title, os.path.getsize(path) / 1e6))
    if not ask("Copy them to the microSD card in the board?", True, assume_yes):
        return
    s = boardlink.open_port(port)
    print("Waiting for the board to start ...")
    boardlink.wait_for_boot(s)
    on_card, card_ok = boardlink.card_listing(s)  # {path: size}
    if not card_ok:
        print("The board did not answer. Is the new firmware running? (A black screen with a message is fine.)")
    for path, card, title in roms:
        if card.lower() in on_card and not overwrite:
            print("  %-16s already on the card: kept (use --overwrite-roms to replace it)" % os.path.basename(path))
            continue
        print("  copying %s (%s) ..." % (os.path.basename(path), title))

        def progress(done, total):
            print("\r    %3d%%" % (100 * done // total), end="", flush=True)

        ok = boardlink.upload_file(s, path, card, progress)
        print("\r    %s" % ("done, checksum matches" if ok else "FAILED"))
    s.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port")
    ap.add_argument("--yes", action="store_true")
    ap.add_argument("--smart", action="store_true")
    ap.add_argument("--pix", action="store_true")
    ap.add_argument("--no-firmware", action="store_true")
    ap.add_argument("--no-roms", action="store_true")
    ap.add_argument("--overwrite-roms", action="store_true")
    ap.add_argument("--flash-rom", metavar="FILE")
    ap.add_argument("--flash-smart", metavar="FILE")
    ap.add_argument("--console", action="store_true")
    args = ap.parse_args()

    manifest = load_manifest()
    print("=" * 66)
    print(" Tama-emu32 Installer  -  Firmware version %s  -  by Cipt" % manifest.get("version", "?"))
    print("=" * 66)
    print("For the Waveshare ESP32-S3-Touch-AMOLED-2.16. Plug the board into this PC with a USB cable.\n")

    port = boardlink.choose_port(args.port)
    mac = identify_board(port)
    print()

    with_smart = args.smart
    if not args.no_firmware:
        if not ask("Put the Tamagotchi emulator firmware on %s (MAC %s)?" % (port, mac), True, args.yes):
            args.no_firmware = True
    if not args.no_firmware:
        if not args.smart and not args.yes:
            with_smart = ask("Also install the Tamagotchi Smart app (experimental, needs the Smart ROM)?", False)
        with_pix = args.pix
        if not args.pix and not args.yes and os.path.exists(os.path.join(HERE, "prebuilt", "pix.bin")):
            with_pix = ask("Also install the Tamagotchi Pix app (it needs your Pix dump on the card as /pix_party.bin)?", False)
        flash_firmware(port, with_smart, with_pix, manifest)

    if args.flash_rom:
        flash_rom(port, args.flash_rom)
    if args.flash_smart:
        flash_smart_rom(port, args.flash_smart)

    if not args.no_roms:
        copy_roms(port, with_smart, args.yes, args.overwrite_roms)

    print("\nAll done. Put the microSD card in the board if it is not in already; hold key C for 2 seconds in a game for the menu.")
    if args.console or (not args.yes and ask("Open the serial console now?", False)):
        import console
        sys.argv = ["console.py", "--port", port]
        console.main()


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        print("\nStopped.")
