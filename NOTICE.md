# Third-party code and legal notes

Tamacube as a whole is distributed under the **GNU General Public License v3** (`LICENSE`), because it contains tamaemu. It also
contains TamaLIB, which is licensed GPL-2.0-or-later and is used here under version 3.

| Part | Where | Origin / licence |
|---|---|---|
| Epson S1C33 emulator core, device profiles, IR link logic, NFC code | `firmware/tama/src/core/` | **tamaemu** by maragotchi, GPL-3.0 — adapted for the ESP32 (PSRAM ROM overlay, snapshot hooks, native renderers for the games' software sprite engines, timing model, board link over ESP-NOW) |
| Meets ARM7TDMI core | `firmware/tama/src/meets/` | written for this project |
| First-generation core (Epson E0C6S46: processor, timers, ports), for the P1, P2, Angel and the other first-generation games | `firmware/tama/src/e0c6/` (`cpu.c`, `cpu.h`, `hw.c`, `hw.h`, `hal.h`, `hal_types.h`) | **TamaLIB** by Jean-Christophe Rona, https://github.com/jcrona/tamalib, GPL-2.0-or-later (`firmware/tama/src/e0c6/LICENSE`; each file keeps its header) — adapted for the ESP32: prefixed names, a decode cache in place of the op-code search, saved states, the programmable timer's clock choice, the K10-K13 pads, the processor's speed apart from the timers. `e0c6_glue.c` and the files beside it are written for this project |
| u'nSP interpreter, PPU and sound for the Smart | `firmware/smart/src/core/` | semantics follow MAME's unSP core (GPL-2.0+) and the SPG2xx / GPL162xx video and audio code (BSD-3-Clause, Ryan Holtz / David Haywood); the translated firmware code (`smart_tr_*.c`, `smart_tr_gen.h`, `smart_tr_head.h`) is generated from the Smart's firmware by `tools/smart/tr_gen.py` |
| S1C33 instruction semantics | `firmware/tama/src/core/inc/cpu.h` | the interpreter was written with reference to GMMan's SLEIGH definition, https://github.com/GMMan/s1c33_sleigh (credited in the file, as in tamaemu) |
| Pix machine: ARMv7-M (Thumb-2) interpreter, the Sonix SNC7320's hardware (picture unit, sound, camera path, flash, clocks) and the native routines that stand in for routines of the firmware | `tools/pix/pc_core/`, copied unchanged into `firmware/pix/pc_core/` and `firmware/pix/src/core/` by `tools/build.py` | written for this project from the firmware dumps alone; the interpreter was checked against Unicorn (`tools/pix/difftest.py`; Unicorn is not included) |
| Pix board program | `firmware/pix/pix.ino`, `firmware/pix/src/app/` | written for this project |
| Pix download codes: the reader and encoder for the toy's QR codes | `firmware/pix/src/app/qrcode3.h`, `tools/pix/qr_catalog.py`, `tools/pix/qr_picture.py` | written for this project |
| Pix download catalogue: the 240 items' names, groups, numbers and code contents | `tools/pix/qr_catalog.csv`, `firmware/pix/src/app/download_items.h` (and so inside `prebuilt/pix.bin`) | read from the pictures of the Pix's own printed and online download catalogue, which is Bandai's |
| esptool-js 0.7.0 | `webapp/vendor/esptool-js.js` | Espressif, Apache-2.0 (`webapp/vendor/LICENSE-esptool-js.txt`): the web app installs the firmware with it |
| web-serial-polyfill 1.0.15 | `webapp/vendor/web-serial-polyfill.js` | Google, Apache-2.0 (`webapp/vendor/LICENSE-web-serial-polyfill.txt`): on Android the web app reaches the device through it (Web Serial over WebUSB); changed so that empty USB packets are skipped |
| ES8311 audio codec driver | `firmware/libraries/TamaBoard/src/es8311/` | Espressif, Apache-2.0 |
| SensorLib (CST9220 touch driver, trimmed copy) | `firmware/libraries/SensorLib/` | Lewis He, MIT |
| GFX Library for Arduino 1.6.6 | installed by `tools/build.py --setup` | Moon On Our Nation, BSD |
| Arduino-ESP32 core 3.3.12 | installed by `tools/build.py --setup` | Espressif, LGPL-2.1 |
| Segoe UI glyph atlases | `src/ui/ui_fonts.h` in `firmware/tama`, `firmware/smart` and `firmware/pix` | rendered from a system font (Segoe UI, Microsoft) for the menus |

## ROMs and what else is not here

Firmware dumps of Tamagotchi handhelds are copyrighted by Bandai and are not part of this repository. `.gitignore` keeps out:

* `roms/` (everything but its README) and any copy of a memory card (`card_copy/`): the dumps, and the games saved inside them;
* the files generated from the Smart's firmware (`smart_tr_*.c`, `smart_tr_gen.h`, `smart_tr_head.h`; `tools/smart/tr_gen.py` makes them from
  your own dump), the coverage file they are made with, and `prebuilt/smart.bin`, the Smart app built with them. So the Smart app can only be
  built by someone who has dumped their own Smart;
* the PC emulators' saved flash images (`tools/pix/pix_state/`) and the pictures the Pix's camera was tried with (`tools/pix/camera_pictures/`).

The Tamagotchi app (`prebuilt/tama.bin`) and the Pix app (`prebuilt/pix.bin`) are built without any dump: each plays one you put on the
microSD card yourself (`roms/README.md`). The Pix app's native routines are hand-written replacements for routines of the Pix's firmware, found
by their addresses in the dump.
