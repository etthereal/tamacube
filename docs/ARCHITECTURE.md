# Architecture

## Three apps on one chip

The 16 MB flash holds three programs (partition table in `firmware/*/partitions.csv`, identical for all three; `tools/build.py` refuses
to build if they differ, and takes each app's offset and slot size from it):

| Partition | Offset | Size | Holds |
|---|---|---|---|
| nvs | 0x9000 | 20 KB | settings (per game), touch calibration, last ROM |
| phy_init | 0xE000 | 4 KB | Wi-Fi calibration (used for the board link) |
| app0 | 0x10000 | 2 MB | **Tamagotchi app** (`firmware/tama`): every Epson-based handheld and the Meets |
| app2 | 0x210000 | 960 KB | **Tamagotchi Pix app** (`firmware/pix`): the Pix's ARM core and its board program; plays the Pix Party (`/pix_party.bin`) and the earlier Pix (`/pix_v3.bin`) |
| otadata | 0x300000 | 8 KB | which app boots next |
| app1 | 0x310000 | 1 MB | **Tamagotchi Smart app** (`firmware/smart`) |
| rom | 0x410000 | 4 MB | one ROM and its saves, for a board without a card (`install.py --flash-rom`) |
| smartrom | 0x810000 | 6 MB | the Smart's ROM compressed page by page, and its saves, for a board without a card (`install.py --flash-smart`). Once the Smart has run from the card's `/smart.bin` it is never used again: its older save would diverge (see `docs/HANDOVER-2026-11.md`) |
| state | 0xE00000 | 2 MB | snapshots of the running games |

Until 11 November 2026 app0 was 3 MB (0x2F0000) and there was no app2: app2 is app0's old last 960 KB. Everything from `otadata` on did
not move. The apps are found by subtype (ota_0, ota_1, ota_2), not by address.

Switching is `esp_ota_set_boot_partition()` + restart: the Tamagotchi app's game list has a "smart" row (when app1 holds an image) and a
"pix" row (when app2 holds one), and the Smart's and the Pix's menus have "Game selection", which restarts into that list (NVS `pickgame`,
with `fromsmart` / `frompix` saying which app is marked "playing" and where C goes back to). Every app saves before it switches. All share
the library `firmware/libraries/TamaBoard`. With `otadata` erased (the installer does that) the bootloader starts app0.

**ROMs are files on the microSD card** and the game's saves are written back into that file. The exception is the optional `rom` partition: its
one ROM is listed with the card's as "Built-in", and its saves are written back into the partition.

## The Tamagotchi app, module by module (`firmware/tama/src/app`)

| Module | Job |
|---|---|
| `tama.ino` | `setup()` starts things in order (display, board, snapshot partition, ROM, emulator, audio, touch); `loop()` runs one game's loop, the console and the power saver |
| `app` | the shared singletons: `E` (the emulated handheld), `prefs` (NVS), `emuT0Us` (the wall-clock time at emulated time 0), `fatalScreen` |
| `layout.h` | where the 128x128 picture sits on the 480x480 panel (3x scale, 48 px frame) |
| `display` | the panel: `renderLcd()` scales the handheld's picture 3x in 4-row bands (only bands that changed), overlays (petting hearts) and screenshots |
| `bezel` | the decoration in the 48 px frame: procedural themes, dark when the handheld's screen is off |
| `battery_meter` | the battery icon in the top-right frame, read from the power chip every 10 s |
| `buttons` | keys A/B/C (A and C swapped: the panel is rotated 180 degrees), serial-injected presses, the latch that makes short taps visible to the game |
| `romcard` | microSD: finds ROMs, recognises them by reset vector (`ROM_PROFILES`), loads one into PSRAM granules, writes changed pages back, receives uploaded files |
| `game` | the running game: its `GAME_CONFIGS` row (CPU timing model, native-renderer set, link tolerances), per-game settings, ROM patches |
| `snapshot` | the saved game: the whole `Emu` struct, zero-run compressed, 2 slots per ROM in the `state` partition, written one 4 KB flash operation at a time |
| `emulation` | the main loop for the Epson cores: pacing against wall time, running the CPU, peripherals, link window, saving, statistics |
| `spinwait` | fast-forwarding the firmware's busy-wait loops |
| `meets` | the Meets' own loop, picture copy and sound scheduling around `src/meets/` |
| `audio` | the piezo emulation: tone events -> 48 kHz stream -> piezo-like high-pass -> ES8311; also the app's jingles |
| `link` | the board-to-board link: IR records over ESP-NOW (or USB serial to a PC bridge) |
| `petting` | Plus Color touch petting: hearts, the "tap -> comes up to the glass" scene, strokes, win fanfare |
| `menus`, `ui`, `calibration` | the hold-C menu, its drawing toolkit and fonts, and the 4-point touch calibration |
| `lifecycle` | switching ROM / app, resuming after a menu, restarting, powering off — each saves first |
| `power` | CPU 240 -> 80 MHz when idle, light sleep on battery with the screen off |
| `console` | the single-letter serial commands (table in the file; `h` prints it) |
| `core_exports.h` | the functions and variables the C cores export that `emu.h` does not declare |

`src/core` (Epson S1C33, from tamaemu) and `src/meets` are C. `src/core/unity.c` compiles the hot core (memory, LCD, peripherals, CPU) as
a single translation unit at `-O3` so the compiler can inline the memory accessors into the CPU loop.

## The Pix app (`firmware/pix`)

The core lives in `tools/pix/pc_core` (checked there against the Python machine). `tools/build.py pix` copies it unchanged into
`firmware/pix/pc_core` and writes one wrapper per source into `src/core`, which is what Arduino compiles; never edit either copy.
`src/app/core_board.h` is everything the board sets around the core: `-O2`, and `PIX_STATE_PTR` (the machine's state, about 272 KB, in
memory the host gives: PSRAM). The toy's fast RAM gets internal-RAM pages where they fit (`ram_page_at`). `hot.ld` puts the ARM
interpreter and the page look-up into internal instruction RAM. Every 5 s the serial log says where the loop task's time goes (per-frame
microseconds for the frame, sound, picture, hand-over and write-back, the worst loop gap, pictures made and drawn a second).

| Module | Job |
|---|---|
| `pix.ino` | start-up and the memory budget (in its header comment), the frame pacing (one `pix_frame` per 1/75 s, the real toy's measured rate, while the CPU keeps up, else the toy's time slips and is paid back while the toy is off), the toy's clock across restarts (NVS `pxclk`, `pxrtcr`, `pxrtco`, `pxwall`), the stats line every 5 s, serial `S` / `W` / `C` / `h` |
| `pixflash` | the page cache for `/pix_party.bin`: a fixed block of 4 KB slots in PSRAM, the 256 main-code pages kept, eviction through `pix_flash_forget`, write-back of changed pages when the toy has been quiet 1.5 s or is off, unchanged pages skipped, one `r+` handle, card restart and retry, stop on failure, nothing written into a file that changed under the board |
| `toyram` | the toy's RAM pages from one PSRAM block; running out stops the toy with a message |
| `camera` | `/pix_camera/*.yuv` (320 x 240 Y Cb Y Cr, from `tools/pix/camera_picture.py`) for the toy's camera |
| `resume` | `/pix.sav`: the machine's state on a switch or power off, used once at the next start |
| `screen`, `input`, `sound`, `menu`, `ui` | as in the Smart app: the picture 3x with status strips, three touch zones and the keys, the codec with the Smart's time-stretching, the hold-C menu |

## Boot (`setup()`)

1. Serial, panel, board (I2C, power chip, keys), snapshot partition, NVS.
2. `E` (the emulator state, ~300 KB) is allocated in PSRAM first, then the display's DMA band (9 KB of internal RAM).
3. `loadRom()`: the last ROM played (`sdpath` in NVS), else Plus Color, else the first ROM on the card; a missing card or an empty card shows a
   message and keeps answering file uploads. The ROM is read as 64 KB granules into PSRAM; an erased granule (all 0xFF) points at one shared page.
4. The ROM's reset vector selects its `ROM_PROFILES` row, which selects the core's device profile and the `GAME_CONFIGS` row.
5. The emulator is started from its newest snapshot, or from reset. After a ROM switch the snapshot is restored and the reset button is pressed,
   so the firmware shows its own Load / Reset menu.
6. Audio, microphone ADC off, touch chip, petting; then `emulationBegin()` (link driver, IR byte ring, polling-loop detection, game configuration).

## The main loop (Epson cores)

`emulationLoop()` — once per pass:

1. **Pace.** Emulated time (`E->emu_secs`) is held to the wall clock (`emuT0Us`). When far behind, the lag is dropped instead of raced.
2. **Link window.** While a link session is active the two boards' emulated clocks are coupled (`link_should_wait`): the board that runs ahead waits.
   IR traffic switches the tick from 1024 to 256 cycles and enables the fast paths in `core/linkff.h`.
3. **Run the CPU** for at most 8 ms: `cpu_step()`, a peripheral tick every 1024 cycles (timers, RTC, keys), idle-loop detection and
   busy-wait skipping, so a halted or waiting game costs almost nothing.
4. **Input.** Every 12 ms the keys are read; hold C for 2 s opens the menu.
5. **Petting**, then **render** every 33 ms.
6. **Save.** Changed ROM pages go to the card after the game's flash writes have been quiet for 2 s; a snapshot every 5 minutes.
7. After the pass: serial commands, then the power saver (nap, 80 MHz, light sleep).

## Memory (what limits the design)

* Internal RAM is almost all used by the cores' hot data, FreeRTOS, USB and the Wi-Fi stack (needed only for the board link). Large buffers go to PSRAM.
* `E` is in PSRAM; the CPU state is touched constantly but the cores are written for that.
* The UI canvas (460 KB) and the panel cache are allocated only while a menu is open.
* An 8 MB iD L ROM uses most of the 8 MB PSRAM: the display's previous-frame copy is allocated after the ROM, and new buffers must be small.
* Code that must be fast and small is in internal instruction RAM; adding IRAM code takes RAM away from the Wi-Fi buffers (the link then fails with
  "Expected to init 4 rx buffer"). `cpu.h`'s timing accounting is deliberately `noinline` for this reason.

## Saves

* **ROM pages.** The cores model the handheld's NOR flash through an overlay on the ROM image: each write lands in a 64 KB granule and marks
  its 4 KB page dirty. `romPersistStep()` writes one dirty page back to the file on the card per call.
* **Snapshots.** `snapshotBegin/Step` serialise `Emu` into the `state` partition. Each ROM (by path hash) owns a place of two slots, or of one in the last four places; ten ROMs fit,
  an eleventh takes over the oldest registration. A slot is valid only when its header, written last, matches the CRC.

## Timing and the native renderers

The Epson games draw with a software sprite engine that the handheld copies to RAM; interpreting it is ~95% of the work. `core/inc/hle.h`
(iD L family) and `hle_pc.h` (Plus Color) replace those routines with native code that produces the same pixels and *charges the same CPU cycles*
(verified against the real code with host tests). Plus Color additionally uses a full instruction/memory timing model (`tm_set`, from Epson's C33 PE
manual and measured against a real unit); iD L runs one cycle per instruction. Both are selected by the game's `GAME_CONFIGS` row.
The measurements behind it are in the author's development notes, which are not part of the repository.

## Adding another handheld

1. Add its reset vector to `ROM_PROFILES` (`romcard.cpp`), pointing at an existing or new device profile in `core/device.c`.
2. Give it a `GAME_CONFIGS` row (`game.cpp`) — start from a copy of the closest one.
3. If it needs a native renderer or a busy-wait loop entry, add them in `core/inc` and `spinwait.cpp`. A renderer that is a variant of the iD L one only needs a row in `HLE_LAYOUTS` (`core/inc/hle.h`).
