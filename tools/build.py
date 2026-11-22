"""Builds the firmware with arduino-cli and copies the results to prebuilt/ (which install.py flashes).

    python tools/build.py            build every app
    python tools/build.py tama       only the Tamagotchi app
    python tools/build.py smart      only the Tamagotchi Smart app
    python tools/build.py pix        only the Tamagotchi Pix app (copies its core from tools/pix/pc_core first)
    python tools/build.py --setup    also install the ESP32 core and the display library if they are missing
    python tools/build.py tama --board devkit
                                     the breadboard test unit (ESP32-S3 dev board + 1.8" ST7735, see board_pins.h); its files go to
                                     prebuilt/devkit/ and the release in prebuilt/ and web/ is left alone

Each image is checked against the size of its slot in the partition table (arduino-cli does not know the slots of a custom table).

Needs arduino-cli (https://arduino.github.io/arduino-cli/). The first build takes several minutes.
"""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FIRMWARE = os.path.join(ROOT, "firmware")
BUILD = os.path.join(ROOT, "build")
PREBUILT = os.path.join(ROOT, "prebuilt")
WEB_FIRMWARE = os.path.join(ROOT, "web", "firmware")

ESP32_CORE = "esp32:esp32@3.3.12"
ESP32_INDEX = "https://espressif.github.io/arduino-esp32/package_esp32_index.json"
DISPLAY_LIBRARY = "GFX Library for Arduino@1.6.6"
FQBN = "esp32:esp32:esp32s3:FlashSize=16M,PSRAM=opi,PartitionScheme=custom,CDCOnBoot=cdc,USBMode=hwcdc"
FLAGS = "-DESP32=ESP32 -DCORE_DEBUG_LEVEL=0 -DARDUINO_USB_MODE=1 -DARDUINO_USB_CDC_ON_BOOT=1 -DARDUINO_USB_MSC_ON_BOOT=0 -DARDUINO_USB_DFU_ON_BOOT=0"
APPS = ["tama", "meets", "smart", "pix"]
APP_PARTITIONS = {"tama": "app0", "meets": "app3", "smart": "app1", "pix": "app2"}  # which slot of the partition table each app goes into
# The Meets / On app is the Tamagotchi app's sketch built a second time with a flag (firmware/tama/src/flavor.h says why).
APP_SKETCH = {"meets": "tama"}  # app -> the sketch folder it is built from, where that is not its own name
APP_FLAGS = {"meets": " -DTAMA_APP_MEETS"}


def read_partitions(path):
    """The partition table as {label: (offset, size)}."""
    table = {}
    for line in open(path):
        line = line.split("#")[0].strip()
        if line:
            cells = [c.strip() for c in line.split(",")]
            table[cells[0]] = (int(cells[3], 0), int(cells[4], 0))
    return table


# Where each image goes, and how big its slot is: from the partition table, so it is written down in one place only.
PARTITIONS = read_partitions(os.path.join(FIRMWARE, "tama", "partitions.csv"))
OFFSETS = {"bootloader": "0x0", "partitions": "0x8000"}
OFFSETS.update({app: hex(PARTITIONS[label][0]) for app, label in APP_PARTITIONS.items()})
SLOTS = {app: hex(PARTITIONS[label][1]) for app, label in APP_PARTITIONS.items()}


def run(cmd, **kw):
    print("+", " ".join(cmd))
    return subprocess.run(cmd, **kw)


def cli(*args, check=True):
    exe = shutil.which("arduino-cli")
    if not exe:
        sys.exit("arduino-cli was not found. Install it from https://arduino.github.io/arduino-cli/ and try again.")
    r = run([exe, *args])
    if check and r.returncode:
        sys.exit("arduino-cli failed (exit code %d)" % r.returncode)
    return r


def setup():
    cli("config", "init", check=False)
    cli("config", "add", "board_manager.additional_urls", ESP32_INDEX, check=False)
    cli("core", "update-index")
    cli("core", "install", ESP32_CORE)
    cli("lib", "install", DISPLAY_LIBRARY)


def md5(path):
    h = hashlib.md5()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


# The Pix's emulator core has one home, tools/pix/pc_core (where it is checked against the Python machine). Every build of the Pix app
# copies it into firmware/pix/pc_core unchanged and writes one small wrapper per source file into firmware/pix/src/core, which is what
# the Arduino build compiles (it compiles src/ and nothing else): the wrapper includes the board's settings
# (firmware/pix/src/app/core_board.h) and then the source. Never edit the copies: the next build replaces them.
PIX_CORE_HOME = os.path.join(ROOT, "tools", "pix", "pc_core")
PIX_CORE_COPY = os.path.join(FIRMWARE, "pix", "pc_core")
PIX_CORE_WRAPPERS = os.path.join(FIRMWARE, "pix", "src", "core")
PIX_CORE_LEFT_OUT = {"pix_pchost.c",       # the PC's host, not part of the core
                     "pix_cpu_prof.c"}     # the measuring build of the ARM core (the PC's, in place of pix_cpu.c)
PIX_CORE_INCLUDED_ONLY = {"arm_core.c"}    # built through pix_cpu.c, which includes it with ARM_PAGED_MEM
PIX_CORE_REQUIRED = ["pix_machine.h", "pix_machine.c", "pix_internal.h", "pix_cpu.c", "arm_core.c", "arm_core.h", "arm_mem.h"]
PIX_WRAPPER = """// Generated by tools/build.py from tools/pix/pc_core/%s: do not edit, the next build writes it again.
// The core is built unchanged; ../app/core_board.h is what the board sets around it, and why (core_board_after.h: what it adds after).
#include "../app/core_board.h"
#include "../../pc_core/%s"
#include "../app/core_board_after.h"
"""


def sync_pix_core():
    missing = [f for f in PIX_CORE_REQUIRED if not os.path.exists(os.path.join(PIX_CORE_HOME, f))]
    if missing:
        sys.exit("The Pix core is not complete in tools/pix/pc_core (missing: %s): the Pix app cannot be built." % ", ".join(missing))
    sources = sorted(f for f in os.listdir(PIX_CORE_HOME) if f.endswith((".c", ".h")) and f not in PIX_CORE_LEFT_OUT)
    for folder in (PIX_CORE_COPY, PIX_CORE_WRAPPERS):  # what an earlier build put there (a file the core no longer has must go)
        os.makedirs(folder, exist_ok=True)
        for f in os.listdir(folder):
            if f.endswith((".c", ".h")):
                os.remove(os.path.join(folder, f))
    for f in sources:
        shutil.copy2(os.path.join(PIX_CORE_HOME, f), os.path.join(PIX_CORE_COPY, f))
        if f.endswith(".c") and f not in PIX_CORE_INCLUDED_ONLY:
            with open(os.path.join(PIX_CORE_WRAPPERS, f), "w", newline="\n") as out:
                out.write(PIX_WRAPPER % (f, f))
    print("Pix core: %d files from tools/pix/pc_core; built: %s" % (
        len(sources), ", ".join(f for f in sources if f.endswith(".c") and f not in PIX_CORE_INCLUDED_ONLY)))


def build(app, board="waveshare"):
    sketch = os.path.join(FIRMWARE, APP_SKETCH.get(app, app))
    out = os.path.join(BUILD, app if board == "waveshare" else "%s-%s" % (app, board))
    flags = FLAGS + APP_FLAGS.get(app, "") + (" -DTAMA_BOARD_DEVKIT" if board == "devkit" else "")
    extra = []
    if os.path.exists(os.path.join(sketch, "hot.ld")):  # code placed in internal instruction RAM (smart: the translated firmware; pix: the ARM interpreter)
        extra = ["--build-property", "compiler.c.elf.extra_flags=-Wl,-T,%s" % os.path.join(sketch, "hot.ld").replace("\\", "/")]
    start = time.time()
    cli("compile", "--fqbn", FQBN, "--libraries", os.path.join(FIRMWARE, "libraries"), "--build-path", out,
        "--build-property", "build.extra_flags=" + flags, "--build-property", "compiler.optimization_flags=-Os", *extra, sketch)
    print("built %s in %.0f s" % (app, time.time() - start))
    return out


def publish_web(manifest):
    """Copies the release the web page offers into web/firmware/. The Smart app stays out: it contains code generated from a Smart dump."""
    os.makedirs(WEB_FIRMWARE, exist_ok=True)
    public = dict(manifest, files={k: v for k, v in manifest["files"].items() if k != "smart.bin"})
    for name in public["files"]:
        shutil.copy(os.path.join(PREBUILT, name), os.path.join(WEB_FIRMWARE, name))
    public["offsets"] = {k: v for k, v in manifest["offsets"].items() if k != "smart"}
    with open(os.path.join(WEB_FIRMWARE, "manifest.json"), "w") as f:
        json.dump(public, f, indent=2)
    print("web/firmware/ holds release", public["version"])


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("app", nargs="?", default="all", choices=["all", *APPS])
    ap.add_argument("--setup", action="store_true")
    ap.add_argument("--board", default="waveshare", choices=["waveshare", "devkit"])
    ap.add_argument("--sync-pix-core", action="store_true", help="only copy the Pix core into firmware/pix, build nothing")
    args = ap.parse_args()
    if args.board == "devkit":
        if args.app != "tama":
            sys.exit("--board devkit builds only the Tamagotchi app: python tools/build.py tama --board devkit")
        out = build("tama", "devkit")
        dest = os.path.join(PREBUILT, "devkit")
        os.makedirs(dest, exist_ok=True)
        for src, name in (("tama.ino.bin", "tama.bin"), ("tama.ino.bootloader.bin", "bootloader.bin"), ("tama.ino.partitions.bin", "partitions.bin")):
            shutil.copy(os.path.join(out, src), os.path.join(dest, name))
        print("prebuilt/devkit/ holds the test unit's firmware (flash: bootloader 0x0, partitions 0x8000, tama 0x10000)")
        return

    sketches = [a for a in APPS if a not in APP_SKETCH]
    first = open(os.path.join(FIRMWARE, sketches[0], "partitions.csv")).read()
    for other in sketches[1:]:
        if open(os.path.join(FIRMWARE, other, "partitions.csv")).read() != first:
            sys.exit("firmware/%s/partitions.csv and firmware/%s/partitions.csv must be identical (the apps share the chip)." % (APPS[0], other))
    if args.setup:
        setup()
    os.makedirs(PREBUILT, exist_ok=True)
    apps = list(APPS) if args.app == "all" else [args.app]
    if "smart" in apps and not os.path.exists(os.path.join(FIRMWARE, "smart", "src", "core", "smart_tr_gen.h")):
        if args.app == "smart":
            sys.exit("The Smart app needs the code generated from the Smart firmware (see tools/smart/README.md).")
        print("Skipping the Smart app: its generated code is missing (see tools/smart/README.md).")
        apps.remove("smart")
    if args.sync_pix_core:  # only the copy of the Pix core (for building by hand)
        sync_pix_core()
        return
    if "pix" in apps:
        sync_pix_core()
    manifest_path = os.path.join(PREBUILT, "manifest.json")
    manifest = json.load(open(manifest_path)) if os.path.exists(manifest_path) else {}
    files = manifest.get("files", {})
    for app in apps:
        out = build(app)
        image = os.path.join(out, "%s.ino.%s" % (APP_SKETCH.get(app, app), "bin"))
        size, slot = os.path.getsize(image), int(SLOTS[app], 0)
        print("%s: %d bytes of its %d-byte slot (%.0f%%, %d left)" % (app, size, slot, 100.0 * size / slot, slot - size))
        if size > slot:  # not copied: prebuilt/ keeps the last image that fits
            sys.exit("%s.bin is %d bytes too big for its slot %s (%s bytes)." % (app, size - slot, APP_PARTITIONS[app], SLOTS[app]))
        shutil.copy(image, os.path.join(PREBUILT, "%s.bin" % app))
        if app == "tama":  # the bootloader and the partition table are the same for every app
            shutil.copy(os.path.join(out, "tama.ino.bootloader.bin"), os.path.join(PREBUILT, "bootloader.bin"))
            shutil.copy(os.path.join(out, "tama.ino.partitions.bin"), os.path.join(PREBUILT, "partitions.bin"))
    for name in ["bootloader.bin", "partitions.bin"] + ["%s.bin" % a for a in APPS]:
        path = os.path.join(PREBUILT, name)
        if os.path.exists(path):
            files[name] = {"bytes": os.path.getsize(path), "md5": md5(path)}
    version = open(os.path.join(FIRMWARE, "tama", "src", "app", "version.h")).read().split('"')[1]
    manifest = {"version": version, "built": time.strftime("%Y-%m-%d %H:%M"), "offsets": OFFSETS, "slots": SLOTS, "files": files}
    with open(manifest_path, "w") as f:
        json.dump(manifest, f, indent=2)
    print("prebuilt/ is up to date:", ", ".join(sorted(files)))
    if os.path.isdir(os.path.join(ROOT, "web")):  # the web manager's copy, where the project has the page
        publish_web(manifest)


if __name__ == "__main__":
    main()
