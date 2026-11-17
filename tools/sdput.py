"""Copy a file onto the board's microSD card over USB.

    python tools/sdput.py [--port COM6] roms/plus_color.bin             -> /plus_color.bin on the card
    python tools/sdput.py [--port COM6] roms/smart.bin /smart.bin        -> an explicit name on the card

Without --port you are asked which serial port to use. Saved games live inside the ROM files on the card, so an existing
file is replaced only when you add --overwrite.
"""
import argparse
import os
import sys

import boardlink


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("file", help="the file on this PC")
    ap.add_argument("card_path", nargs="?", help="where to put it on the card (default: / plus the file name)")
    ap.add_argument("--port", help="serial port of the board, e.g. COM6 or /dev/ttyACM0")
    ap.add_argument("--overwrite", action="store_true", help="replace the file if the card already has one (its saves are lost)")
    args = ap.parse_args()

    port = boardlink.choose_port(args.port)
    card_path = args.card_path or "/" + os.path.basename(args.file)
    if not card_path.startswith("/"):
        card_path = "/" + card_path

    s = boardlink.open_port(port)
    print("Waiting for the board to start ...")
    boardlink.wait_for_boot(s)
    if not args.overwrite:
        files, _ = boardlink.card_listing(s)
        if card_path.lower() in files:
            sys.exit("%s is already on the card. Add --overwrite to replace it (the saved game inside it would be lost)." % card_path)

    def progress(done, total):
        print("\r  %3d%%" % (100 * done // total), end="", flush=True)

    print("Copying %s to %s ..." % (args.file, card_path))
    ok = boardlink.upload_file(s, args.file, card_path, progress)
    print()
    s.close()
    print("Done." if ok else "FAILED.")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
