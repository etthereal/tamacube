# Tamacube

Tamagotchi emulators for the **Waveshare ESP32-S3-Touch-AMOLED-2.16** (480x480 AMOLED, 16 MB flash, 8 MB PSRAM, microSD slot).
The handheld's screen is shown 3x size in the middle of the display, the three keys on the board are the three Tamagotchi keys,
and the sound comes out of the board's speaker.

## Supported handhelds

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

No ROMs are included: you need dumps of handhelds you own.

## Coming soon: Digicube

**Digicube** is Tamacube's sister project for the **Digital Monster** (Ver. 1, 2 and 3), on the same board. The Digimon have moved
out of Tamacube into it, where they get full support of their own.

## Installing

The easiest way is the web app, in Chrome or Edge on a computer:

1. Plug the board in with a USB cable.
2. Open the web app and press **Install Tamacube**. Your saves and settings are kept.
3. Use **Add your games** to put your ROMs on the microSD card (FAT32).

To run the web app yourself: `python webapp/serve.py`, then open http://127.0.0.1:8210. More in [`webapp/README.md`](webapp/README.md).

Without the web app, install Python 3 and double-click **`INSTALL.bat`**. It asks which port the board is on, flashes it and copies
the ROMs from `roms/` to the card. Which file is which handheld: [`roms/README.md`](roms/README.md).

## Using it

The keys along the top are **A** (left), **B** (middle, also power) and **C** (right).

- **Hold C** in a game to open the menu. It has *Game selection*, *Settings* (screen, brightness, volume, border, menu colour,
  shake screenshot, screen direction) and *Power off*.
- In the menu, **A** goes down, **B** selects, **C** goes up and holding **C** goes back.
- **Power off** saves first. Press **B** to turn it back on and the game carries on where it was.
- **Shake the board twice** to take a screenshot. It is saved on the card as `/screenshots/<game>_0001.png`.
- Games are saved inside their ROM file on the card, the same as the real toy.

The Meets connects to the Mixing Meets app over Bluetooth, and two boards can link over Wi-Fi for games that have a link.

## Building from source

Needs [arduino-cli](https://arduino.github.io/arduino-cli/). The first build takes a while.

```
python tools/build.py --setup     install the ESP32 core and libraries, then build everything
python tools/build.py tama        only the Tamagotchi app (also: meets, pix, smart)
```

Builds go to `prebuilt/`. Build from a path without brackets in it, as the ESP32 build fails on Windows otherwise. Hardware and flash
layout: [`docs/HARDWARE.md`](docs/HARDWARE.md). Serial commands: [`docs/SERIAL.md`](docs/SERIAL.md).

## Troubleshooting

- **The board won't connect to the installer:** close any serial monitor, unplug it, hold **A** (BOOT) while plugging it back in, try again.
- **"No microSD card found":** use a FAT32 card, not exFAT, and push it in until it clicks.
- **The picture is upside down:** menu, *Screen direction*.

## Credits and licence

The emulator code is GPL-3.0 and contains tamaemu by maragotchi; see [`NOTICE.md`](NOTICE.md). The Smart app is built from code
generated from your own Smart dump, so it is not in `prebuilt/`.
