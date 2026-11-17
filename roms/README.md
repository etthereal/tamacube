# ROMs

The emulator plays firmware dumps of real handhelds. The board recognises a file by what is inside it (the reset vector at the start of
its vector table), not by its name, so any `.bin` in the top folder of the microSD card (or in `/roms`) works.

| File name the installer looks for | Handheld | Size | Notes |
|---|---|---|---|
| `plus_color.bin` | Tamagotchi **Plus Color**, firmware v040 (2008-11-14), English | 4 MB | the one the touch petting, timing model and "Please Wait" fix were made for |
| `idl.bin` | Tamagotchi **iD L**, English | 8 MB | the Japanese firmware (reset vector 0x024CA8FE) runs as well |
| `ps_en.bin` | Tamagotchi **P's**, English | 8 MB (minus 15 bytes) | |
| `meets.bin` | Tamagotchi **Meets** (GeneralPlus GPEL3101A) | 8 MB | |
| `pix_party.bin` | Tamagotchi **Pix Party** (Sonix SNC7320) | 8 MB | not playable on the board yet: only the PC emulator in `tools/pix` runs it |
| `smart.bin` | Tamagotchi **Smart**, English 1.4 | 16 MB | only for the separate Smart app; the card must hold it as `/smart.bin`, or `install.py --flash-smart` packs it into the chip's flash |

Also recognised if you have them: iD, iD Melody, 4U, 4U+, Hexagontchi (Plus Color v042). The list of reset vectors is `ROM_PROFILES` in
`firmware/tama/src/app/romcard.cpp`.

## Saved games live in the ROM file

The handhelds keep their saves in their own flash, and so does the emulator: the changed 4 KB pages are written back into the ROM file on
the card. That means:

* a ROM file that has been played contains a game; **do not copy a played ROM over a fresh one** (the installer refuses unless you pass
  `--overwrite-roms`),
* to back a game up, copy the file from the card to the PC; to start over, put the file from this folder on the card again.

Put your own dumps in this folder (nothing in it except this file is committed to the repository); `install.py` copies them to the card.

## Getting ROMs onto the card

* `python install.py` copies everything in this folder (it skips files already on the card);
* `python tools/sdput.py roms/idl.bin` copies one file over USB (the board must be running the firmware);
* or put the card in a PC and copy the files into its top folder.

The card must be formatted FAT32.
