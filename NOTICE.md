# Third-party code and legal notes

Tama-emu32 as a whole is distributed under the **GNU General Public License v3** (`LICENSE`), because it contains tamaemu.

| Part | Where | Origin / licence |
|---|---|---|
| Epson S1C33 emulator core, device profiles, IR link logic, NFC code | `firmware/tama/src/core/` | **tamaemu** by maragotchi, GPL-3.0 — adapted for the ESP32 (PSRAM ROM overlay, snapshot hooks, native renderers for the games' software sprite engines, timing model, board link over ESP-NOW) |
| Meets ARM7TDMI core | `firmware/tama/src/meets/` | written for this project |
| u'nSP interpreter, PPU and sound for the Smart | `firmware/smart/src/core/` | semantics follow MAME's unSP core (GPL-2.0+) and the SPG2xx / GPL162xx video and audio code (BSD-3-Clause, Ryan Holtz / David Haywood); the translated firmware code (`smart_tr_*.c`, `smart_tr_gen.h`) is generated from the Smart's firmware by `tools/smart/tr_gen.py` |
| S1C33 instruction semantics | `firmware/tama/src/core/inc/cpu.h` | the interpreter was written with reference to GMMan's SLEIGH definition, https://github.com/GMMan/s1c33_sleigh (credited in the file, as in tamaemu) |
| ES8311 audio codec driver | `firmware/libraries/TamaBoard/src/es8311/` | Espressif, Apache-2.0 |
| SensorLib (CST9220 touch driver, trimmed copy) | `firmware/libraries/SensorLib/` | Lewis He, MIT |
| GFX Library for Arduino 1.6.6 | installed by `tools/build.py --setup` | Moon On Our Nation, BSD |
| Arduino-ESP32 core 3.3.12 | installed by `tools/build.py --setup` | Espressif, LGPL-2.1 |
| Segoe UI glyph atlases | `firmware/tama/src/ui/ui_fonts.h` | rendered from a system font for the menus |

## ROMs

Firmware dumps of Tamagotchi handhelds are copyrighted by Bandai and are not part of this repository (`roms/` is git-ignored). The Tamagotchi Smart app also
needs `smart_tr_*.c` / `smart_tr_gen.h`, which are generated from the Smart's firmware and are git-ignored for the same reason; `tools/smart/tr_gen.py`
generates them from your own dump.
