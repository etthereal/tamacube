"""Puts the built firmware into webapp/firmware/, with the manifest the web app's Install button reads.

    python tools/webapp_release.py

Run it after tools/build.py. Raise the number in firmware/tama/src/app/version.h first: the page only sees that number.
The Smart app stays out: it contains code generated from a Smart dump (the same rule as publish_web in build.py).
"""
import hashlib
import json
import os
import shutil
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
DEST = os.path.join(ROOT, "webapp", "firmware")
# name in the release -> (build output, where it goes in the chip; firmware/tama/partitions.csv)
IMAGES = {
    "bootloader": ("tama/tama.ino.bootloader.bin", 0x0),
    "partitions": ("tama/tama.ino.partitions.bin", 0x8000),
    "tama": ("tama/tama.ino.bin", 0x10000),
    "meets": ("meets/tama.ino.bin", 0x610000),
    "pix": ("pix/pix.ino.bin", 0xB10000),
}


def main():
    os.makedirs(DEST, exist_ok=True)
    files = {}
    for name, (source, _) in IMAGES.items():
        path = os.path.join(BUILD, *source.split("/"))
        data = open(path, "rb").read()
        shutil.copy(path, os.path.join(DEST, name + ".bin"))
        files[name + ".bin"] = {"bytes": len(data), "md5": hashlib.md5(data).hexdigest()}
    version = open(os.path.join(ROOT, "firmware", "tama", "src", "app", "version.h")).read().split('"')[1]
    manifest = {"version": version, "built": time.strftime("%Y-%m-%d %H:%M"),
                "offsets": {name: "0x%x" % offset for name, (_, offset) in IMAGES.items()}, "files": files}
    with open(os.path.join(DEST, "manifest.json"), "w") as f:
        json.dump(manifest, f, indent=2)
    print("webapp/firmware/ holds release", version, "-", ", ".join(files))


if __name__ == "__main__":
    main()
