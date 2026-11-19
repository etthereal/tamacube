# ROMs

The emulator plays firmware dumps of real handhelds. The Tamagotchi app recognises a file by what is inside it (the reset vector at the
start of its vector table), not by its name, so any `.bin` in the top folder of the microSD card (or in `/roms`, or a folder of `/roms`) works. Folders in `/roms` are folders in
the game list (three deep); a game's picture for the list is kept beside it as `<name>.prv`. The Smart app and
the Pix app each look for their own file by name, in the card's top folder.

| File name | Handheld | Size | Played by | Notes |
|---|---|---|---|---|
| `plus_color.bin` | Tamagotchi **Plus Color**, firmware v040 (2008-11-14), English | 4 MB | Tamagotchi app | the one the touch petting, timing model and "Please Wait" fix were made for |
| `idl.bin` | Tamagotchi **iD L**, English | 8 MB | Tamagotchi app | the Japanese firmware (reset vector 0x024CA8FE) runs as well |
| `ps_en.bin` | Tamagotchi **P's**, English | 8 MB (minus 15 bytes) | Tamagotchi app | |
| `meets.bin` | Tamagotchi **Meets** (GeneralPlus GPEL3101A) | 8 MB | Tamagotchi app | |
| `smart.bin` | Tamagotchi **Smart**, English 1.4 | 16 MB | Smart app | the card must hold it as `/smart.bin`, or `install.py --flash-smart` packs it into the chip's flash |
| `pix_party.bin` | Tamagotchi **Pix Party** (Sonix SNC7320) | 8 MB | Pix app | the card must hold it as `/pix_party.bin`; the Pix app does not start without it |
| `pix_v3.bin` | Tamagotchi **Pix**, the earlier game on the same Sonix hardware (firmware of March 2022) | 8 MB | Pix app | optional, as `/pix_v3.bin`: *Pix version* in the Pix app's menu switches between the two. A Pix on its other, GeneralPlus chip is a different machine and does not run |

Also recognised by the Tamagotchi app if you have them: iD, iD Melody, iD L 15th Anniversary, Princess Spacey, 4U, 4U+, Hexagontchi (Plus
Color v042), the TamaTown Tama-Go (640 KB) and the Tamagotchi Friends (768 KB, European; both are 6502 games), and the first-generation
handhelds (P1, P2, Digimon and others: 12 or 16 KB dumps). The list of reset vectors is `ROM_PROFILES` in `firmware/tama/src/app/romcard.cpp`.

## Saved games live in the ROM file

The handhelds keep their saves in their own flash, and so does the emulator: the changed 4 KB pages are written back into the ROM file on
the card. That means:

* a ROM file that has been played contains a game; **do not copy a played ROM over a fresh one** (the installer refuses unless you pass
  `--overwrite-roms`, and the board's own copy command never writes over a file the card already has),
* to back a game up, copy the file from the card to the PC; to start over, put the file from this folder on the card again.

Put your own dumps in this folder. Nothing in it except this file is in the repository (`.gitignore` keeps the rest out).

## Getting ROMs onto the card

* `python install.py` copies the four files it knows by name (`plus_color.bin`, `idl.bin`, `ps_en.bin`, `meets.bin`), and `smart.bin`
  with `--smart`; it skips files already on the card;
* `python tools/sdput.py roms/pix_party.bin` copies any one file over USB, the Pix's dumps included (the board must be running one of
  the three apps; in the Pix app the toy must be switched off, its screen dark);
* or put the card in a PC and copy the files into its top folder.

The card must be formatted FAT32 (cards of 32 GB or less come that way).

## Moving to another card

The saves are inside the files on the card, so a new card needs the card's own files, not the ones in this folder. With a card reader,
copy everything across on a PC. Without one, `python tools/cardcopy.py --port COM9 move card_copy` does it through the board over USB
with the Pix app running: it copies every file to the PC, asks you to change the card, writes them onto the new one and checks each
against a checksum. `pull`, `push` and `check` do the steps one at a time.
