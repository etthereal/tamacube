# Tamacube

**Supported games** (you need your own ROM dumps; none are included):

- Tamagotchi P1, P2
- Tamagotchi Angel
- Morino (Mori de Hakken), Umino (Umi de Hakken)
- Genjintchi, Mothra
- Tamaotch
- Tama-Go
- Tamagotchi Friends
- Tamagotchi Plus Color, Hexagontchi
- Tamagotchi iD, iD Melody
- Tamagotchi iD L (Japanese and English), iD L Spacey, iD L 15th
- Tamagotchi 4U, 4U+
- Tamagotchi P's
- Tamagotchi Meets: Fairy, Magic, Pastel, Sanrio, Fantasy, Sweets
- Tamagotchi On: Fairy, Magic, Wonder Garden
- Tamagotchi Smart
- Tamagotchi Pix, Pix Party

**Not supported:** Digimon V1, V2, V3 (they will get their own project, Digicube) and Yasashii (it needs eight buttons; the board has three).

Tamagotchi emulators for the **Waveshare ESP32-S3-Touch-AMOLED-2.16** (480x480 AMOLED, 16 MB flash, 8 MB PSRAM, microSD slot).
The handheld's 128x128 picture is shown 3x as large in the middle of the panel; the three keys on the board are the three
Tamagotchi keys; the sound goes out of the board's speaker.

| Handheld | Status |
|---|---|
| Tamagotchi **Plus Color** (v040 English, Hexagontchi) | real-time, sound, board-to-board link (touch petting is switched off for now) |
| Tamagotchi **iD L** (Japanese and English), **iD**, **P's** | real-time, sound, board-to-board link |
| Tamagotchi **iD L 15th Anniversary**, **Princess Spacey**, **iD Melody** | real-time, sound; board-to-board link not tested |
| Tamagotchi **4U / 4U+** | real-time, sound; bingo and gashapon touches work but take about 20 s (the TOUCH screens run at about 15% speed); no board-to-board link |
| Tamagotchi **Meets** | real-time, sound (own ARM core) |
| Tamagotchi **Smart** | separate app on the same chip, about real-time, experimental |
| Tamagotchi **Pix Party** and **Pix** (the Sonix-chip dumps) | third app on the same chip (ARM core of its own): runs at the toy's pace on its everyday screens, with sound and saves; busy scenes run slower, and the toy's clock is made up afterwards. The camera sees a picture from the card, and download codes are picked from a list |

Saved games live where the real handheld keeps them: inside the ROM file on the microSD card. A full snapshot of the emulator is also
kept in the chip's flash, so the game continues exactly where you left it after a restart or a power-off.

## Quick start

1. Install **Python 3** (https://www.python.org/downloads/, tick "Add python.exe to PATH").
2. Plug the board into the PC with a USB cable.
3. Double-click **`INSTALL.bat`** (or run `python install.py`). It asks which serial port the board is on, puts the firmware on it, and
   copies the ROMs from the `roms/` folder to the microSD card (a FAT32 card must be in the board).

The first time the board starts it asks which way up the screen is (the arrow must point up; **B** turns the
picture around, **A** or **C** accepts). After that it starts the first ROM it finds on the card (Plus Color if it has it). *Menu -> Screen
direction* asks again whenever you want. The touch screen is switched off for now (`TOUCH_FEATURE` in `firmware/tama/src/app/app.h`).

That is all. The board starts the first ROM it finds on the card (Plus Color if it has it). Which file is which handheld, and how to
use your own dumps: [`roms/README.md`](roms/README.md).

```
python install.py --port COM6 --yes          no questions: firmware + ROMs on COM6
python install.py --smart                    also install the Tamagotchi Smart app (needs prebuilt/smart.bin, which you build yourself
                                             from your own Smart dump: see Legal below)
python install.py --pix                      also install the Tamagotchi Pix app (needs /pix_party.bin, your 8 MB dump, on the card:
                                             python tools/sdput.py roms/pix_party.bin; the installer does not copy it)
python install.py --no-firmware              only copy ROMs
python install.py --overwrite-roms           replace ROMs already on the card (their saved games are lost!)
```

Every ROM lives on the microSD card, the Smart's too (`/smart.bin`): since 21 November 2026 the chip's own flash holds no ROM, and a
board needs a card to play anything.

The installer keeps everything you have on the board: saved games, per-game settings and the touch calibration are not touched.

## Using it

The three keys along the top edge are **A** (left), **B** (middle, the power key), **C** (right).

* **Hold C for 2 seconds** in a game: the menu opens over the paused game.
  * *Game selection* – every ROM on the card (and the Smart and Pix apps if they are installed); picking one saves this game and starts the other.
  * *Screen* – "Timer": the handheld's own screen sleeps and wakes for attention calls; "Always on".
  * *Brightness*, *Bezel* (decoration in the 48 px frame round the picture: shells, hearts, eggs ...) and *Bezel brightness*.
  * *Screen direction* – the first-run question again: which way up the picture is.
  * *Power off* – saves and switches the board off (B wakes it again).
  In the menu: **A** next, **B** change / choose, **C** back. 
  The Smart app's menu has *Game selection*, *TamaSma Card*, *Speed*, *Brightness*, *Volume* and *Power off*. *TamaSma Card* puts one
  of the Smart's download cards into the game: copy your card images to the board with `python tools/smart_cards.py --port COM9 <folder>`,
  pick one in the menu, then in the game choose Connect, TamaSma Card, Download. The game installs the whole card itself. *Speed* "Toy" runs the game at the real
  toy's pace (34.6 steps a second); "Fast" runs it at 60: quicker animations, sounds and taps, while the clock and the pet's needs keep real time.
  With its ROM on the card, the Smart goes on where it was after a switch or a power off, like the other games (its state is kept in
  `/smart.sav` until the next start); from the flash copy it starts again at its own Continue screen.
  The Pix app needs `/pix_party.bin` (the 8 MB dump) on the card; its saves go back into that file, and a switch or the menu's Power off
  keeps its state in `/pix.sav` until the next start. With `/pix_v3.bin` (the earlier Pix) on the card as well, *Pix version* in its menu
  switches between the two; each keeps its own game. The touch screen is its three buttons (left, middle, right third), keys A and B
  are A and B too, key C is the shutter (hold C 2 s: menu: *Game selection*, *Pix version*, *Camera picture*, *Brightness*, *Volume*,
  *Power off*). All three buttons at once, which heals a sick pet, is two fingers in two different thirds or the three keys together.
  The camera sees a picture from `/pix_camera/` on the card: make one with `python tools/pix/camera_picture.py photo.jpg` (without one
  the camera sees black). Where the toy would read a download code with its camera, the board shows a list of the catalogue's items
  to pick from with the buttons. Like the toy, it switches itself off after about 25 s without a press: a key wakes it (the touch
  screen sleeps while the toy is off). While it is off the pet lives on in real time and its calls still sound.
* Battery level and charging state are shown in the top right while the handheld's screen is on.
* On battery the board light-sleeps while the handheld is idle with its screen off. How long the cell lasts then depends mostly on the
  microSD card, which is always powered: with a 128 GB card that drew over 20 mA at rest the whole board used about 3 % of the cell an
  hour asleep, and an 8 GB card measured at a fraction of that draw.
* On battery a lit screen dims after a minute without a key press (any key brings it back), and the battery level is logged every 10 minutes;
  serial `u` prints the log and the drain per hour.

### Plus Color: petting

Rub the Tamagotchi left and right in the room and hearts float up from your finger. **Tap or hold a finger on the room** and the
Tamagotchi snaps to the middle with the game's red "!", comes up to the glass and plays its animation. Then stroke it left and right:
the face changes, hearts follow your finger, and after twenty strokes the game's win fanfare plays and it goes back to the room.
It is all drawn by the game's own renderer from the game's own pictures. Details: [`docs/FEATURES.md`](docs/FEATURES.md).

### Linking two boards

Flash both boards, start the same kind of game on both, open the game's Link menu on both (for Plus Color: Link, Tamagotchi Color,
"Waiting...") and press B on one of them. The boards find each other over Wi-Fi (ESP-NOW) and carry the infrared pulses between them.

## Folder map

```
INSTALL.bat, install.py     the installer (asks for the COM port, flashes, copies ROMs)
roms/                       the ROM dumps (+ README: which file is what)
prebuilt/                   ready-made firmware images the installer flashes
firmware/tama/              the Tamagotchi app (Arduino sketch)
    tama.ino                setup() and loop(): starts things in order
    src/app/                the application, one module per job (see docs/ARCHITECTURE.md)
    src/core/               the Epson S1C33 emulator core (tamaemu by maragotchi, GPL-3.0, adapted)
    src/meets/              the Meets (ARM) core
    src/ui/                 menu font atlases
firmware/smart/             the Tamagotchi Smart app (Arduino sketch, u'nSP emulator in src/core)
firmware/pix/               the Tamagotchi Pix app (its core is copied in from tools/pix/pc_core by build.py: never edit pc_core/ or src/core/ there)
firmware/libraries/         TamaBoard (pins, power chip, keys, touch, audio codec) and a trimmed SensorLib
tools/                      build.py, console.py, sdput.py / sdget.py / cardcopy.py (files to and from the card) and developer tools
    tools/pix/              the Pix's PC emulator, its core (pc_core/) and the notes of its development
    tools/smart/            the Smart's PC emulator and the translator for its firmware
docs/                       architecture, hardware, features, serial commands, notes from the development
```

## Building from source

Needs [arduino-cli](https://arduino.github.io/arduino-cli/). The first build takes several minutes.

```
python tools/build.py --setup        installs the ESP32 core 3.3.12 and the GFX library 1.6.6, then builds every app
python tools/build.py tama           only the Tamagotchi app
python tools/build.py smart          only the Smart app
python tools/build.py pix            only the Pix app (copies its core from tools/pix/pc_core first)
```

Build from a folder whose path has no parentheses: the ESP32 core's build step on Windows fails on a path like `slop-esp32(1)` ("...
was unexpected at this time"). A directory junction to the project (`mklink /J C:\tama <project>`) is enough.

The results are copied to `prebuilt/` (with a `manifest.json`), which is what `install.py` flashes. Flash layout and partitions:
[`docs/HARDWARE.md`](docs/HARDWARE.md).

## Serial tools

USB serial at 115200 baud. `python tools/console.py` is a terminal that also saves screenshots (`:shot`). `python tools/sdput.py`
copies a file to the card; `python tools/sdget.py` fetches one from it (Smart app); `python tools/cardcopy.py` copies the whole card
to the PC and onto another card through the Pix app, for moving to a new card without a card reader. Every command is listed by
typing `h` (see also [`docs/SERIAL.md`](docs/SERIAL.md)). The three apps do not use the same letters: check which app is running
before you type one.

Picking up work on the Smart app, the card handling or the iD L-family saves? Start with [`docs/HANDOVER-2026-11.md`](docs/HANDOVER-2026-11.md): what changed in November 2026, how far each change is checked, and what is open. For the Pix: [`tools/pix/README.md`](tools/pix/README.md), the notes of its whole development in order.

## Troubleshooting

* *The installer cannot talk to the chip*: unplug the cable, hold the **BOOT** button (key A) while plugging it in, run the installer
  again. Close any serial monitor first.
* *"Put Tamagotchi ROMs on the SD card"*: the card has no recognised ROM yet. Run the installer's ROM step, or copy the `.bin` files to the
  card with a PC (top folder, `/roms`, or any folder in `/roms`: the board makes one per family on a new card, and each folder
  is a folder in the game list).
* *"No microSD card found"*: use a FAT32 card (not exFAT) and push it in until it clicks.
* *The picture is upside down*: menu, *Screen direction*.
* *The board was left running a game that misbehaves after switching ROMs*: send `W!` over the serial console to wipe the saved
  snapshot of the running game (the save inside the ROM file is kept).

## Legal

The emulator code is GPL-3.0 (it contains tamaemu, see [`NOTICE.md`](NOTICE.md)). **No ROMs are included**: you need dumps of handhelds you own
(`roms/README.md` says which file is which handheld and how they are recognised). The Tamagotchi Smart app depends on code generated from
the Smart's firmware, which is not distributed either, so it can only be built by someone who dumps their own Smart and runs `tools/smart`;
`prebuilt/` therefore has the Tamagotchi and the Pix app but no Smart app.
