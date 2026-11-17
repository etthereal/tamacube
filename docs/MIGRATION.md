# What changed from the old working folder (`tama-esp32`)

This project is a restructuring of the code that grew in `tama-esp32/tama216` (one 2,100-line sketch plus headers). The emulator cores are
**byte-for-byte the same files** (one exception, 2026-10-25: the Meets core now checks the firmware build before it hooks into it, see below). The application around them was rewritten module by module with the same behaviour; this page lists
everything that is deliberately different. The old folder is untouched and still builds.

## Same behaviour (ported line by line, then checked)

Display and scaling, bezels (all 15 themes), battery meter, key mapping, snapshot format and slots, ROM loading and write-back, per-ROM settings
(the NVS keys are unchanged, so existing boards keep their settings, touch calibration and saved games), game configuration rows, polling-loop
skipping, link transport and the elastic-clock coupling, audio synthesis and piezo filter, power saving, power off, Meets loop, menus, the Plus Color
petting scene and its sounds, every serial command that had a use.

## Removed

* The **home-screen shell**: app grid, HuskyPup feed and notifier, Wi-Fi/BLE phone bridge, recorder, buy confirmation, and the launcher art
  (1.1 MB of embedded images). Both boards had been running the Tamagotchi-only build since 2026-10-21 (`-DTAMA_ONLY`), so this code was dead.
  The Wi-Fi radio is now used for the board link only. (If you ever want it back: it is all in `tama-esp32/tama216/{apps,net,ble,rec,buy,jpg}.h`.)
* The `TAMA_ONLY` switch, the flash-ROM game slots (`GAMES[]`, `rom` / `rom2` partitions — all ROMs have been on the card since 2026-10-22), the
  one-point touch calibration and the 8-way touch transform guess.
* Dead experiments: the Pounding Balloon redraw-cost hack (superseded by the timing model), the "quick B redraw" window, the 30 ms key-beep cap,
  the notification chime, the HuskyPup serial hooks (`!`, `~`), the unused SD probe, the unused ES7210 microphone driver.
* In the petting code: the walk-up animation, the zoom, the C-key retry hack, the star/sparkle particles and the unused tunes (all had been
  switched off or replaced during the day's iterations); the scene's dead stroke bookkeeping.
* The red-margin bezel test command `E`.
* Two unused font sizes from the menu atlas (S, B and H remain).

## New

* **Modules and constants.** `tama.ino` is 150 lines; every job has a module with a header (`docs/ARCHITECTURE.md`). The big loop is split into named
  steps; magic numbers are named constants with their reasons.
* **`tools/`**: `install.py` / `INSTALL.bat` (pick a COM port, flash, copy ROMs), `build.py`, `sdput.py`, `console.py` (terminal with `:shot`).
* **Serial:** `h` lists the commands, `v` prints the version, `K` prints the touch calibration, `J` also lists the other files on the card.
* **First-run setup**: a board without a touch calibration asks for the screen direction and then the four-cross calibration at its first boot
  (boards that already have a calibration skip it). The menu row *Screen & touch setup* repeats it. The settings menu has seven
  rows now (the rows are 34 px instead of 38 px high to fit).
* **ROM selection** on a board that has never played anything prefers Plus Color, then the first ROM on the card. A missing card or an empty card
  gives its own message, and the board keeps answering file uploads while it waits.
* The shared board code (pins, power chip, keys, touch, audio codec) is a library, `TamaBoard`, used by both apps.
* The Smart app is split the same way (`firmware/smart/src/app`: ROM page cache, input, sound, screen, menu, pacer, console, profiler).

## Not changed on purpose

The emulator cores (including the Plus Color native renderer and timing model), the translated Smart firmware, the link protocol, the
partition table (identical bytes, so a board flashed with this keeps its saves), the audio levels.

## Meets: nine firmware builds, unknown ones refused (2026-10-25)

The Meets core's hooks (native renderer entry points, idle gates, the companion-chip wait) and the RAM variables it reads sit at different addresses in each
firmware build. They used to be constants for `fw_tg18_en_v058` alone; a `v063` dump then ran the hooks on unrelated code and the native renderer "drew"
billions of pixels, so the emulator never answered. They now live in a per-build table (`firmware/tama/src/meets/meets_fw.c`, found by an FNV-1a hash of
the first megabyte of the flash image) covering English v057, v058, v063 and Japanese v030, v031, v047, v055, v056, v062. The newer builds (v063, v047, v055,
v062) keep the object table with every field 4 bytes lower and have a differently compiled compositor with no `0x4000` skip flag; `meets_hle.c` handles
both layouts. A build not in the table leaves `fw_supported` at 0 with the hooks, native renderer and idle gates off: the PC player refuses it and the
board shows "This Meets firmware version is not known to the emulator". A new build's row comes from `tools/findhooks.py` in the Meets emulator repo.
