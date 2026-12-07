<p align="center"><img src="docs/logo.png" alt="Tamacube" width="600"></p>

<p align="center">Tamagotchi emulator for the Waveshare ESP32-S3-Touch-AMOLED-2.16.</p>

## Supported handhelds

- Tamagotchi Plus Color, Hexagontchi
- Tamagotchi iD, iD Melody
- Tamagotchi iD L (Japanese and English), iD L Spacey, iD L 15th
- Tamagotchi 4U, 4U+
- Tamagotchi P's
- Tamagotchi Meets: Fairy, Magic, Pastel, Sanrio, Fantasy, Sweets
- Tamagotchi On: Fairy, Magic, Wonder Garden
- Tamagotchi P1, P2
- Tamagotchi Angel
- Morino, Umino
- Genjintchi, Mothra
- Tamaotch
- Tama-Go
- Tamagotchi Friends

No ROMs are included.

## Installing

The easiest way is the web app, in Chrome or Edge on a computer:

1. Plug the device in with a USB-C cable.
2. Open the [web app](https://maragotchi.github.io/tamacube/) and press **Install Tamacube**.
3. Use **Add your games** to put your ROMs on the microSD card. We recommend an 8-16 GB microSD card, and it must be formatted in FAT32.

To run the web app yourself: `python webapp/serve.py`, then open http://127.0.0.1:8210. More in [`webapp/README.md`](webapp/README.md).

Without the web app, install Python 3 and double-click **`INSTALL.bat`**. It asks which port the device is on, flashes it and copies
the ROMs from `roms/` to the card. Which file is which handheld: [`roms/README.md`](roms/README.md).

## Using it

There are three buttons on the device, and they're coded to be as similar to the Tamagotchi as they can be.

**A** (left), **B** (middle, also power) and **C** (right).

- **Hold C** in a game to open the menu. It has *Game selection*, *Settings* (screen, brightness, volume, border, menu colour,
  shake screenshot, screen direction) and *Power off*.
- In the menu, **A** goes down, **B** selects, **C** goes up and holding **C** goes back.
- **Power off:** saves your game and turns off the device. Press **B** to turn it back on.
- **Shake the device twice** to take a screenshot. It is saved on the card as `/screenshots/<game>_0001.png`. You can remove these by utilizing "Load files via USB" in the menu.

<p align="center">
  <img src="docs/screenshots/menu.png" alt="A game's menu" width="200">
  <img src="docs/screenshots/settings.png" alt="Settings" width="200">
  <img src="docs/screenshots/border.png" alt="The border list" width="200">
  <img src="docs/screenshots/welcome.png" alt="The tutorial's first page" width="200">
</p>

## Additional features

- Meets / On can connect to Mixing Meets and MyMeets. Only the official applications for Mixing Meets have been tested. Marriage (up to 25 generations), item transfer and gotchi transfer have been tested.
- 4U/4U+ supports NFC touch spots by replacing the NFC requirement with a touch requirement instead. This can be turned on/off as needed in settings.
- The iD, iD L, P's, 4U and 4U+ can have their DLC added to the device (via the web app) and installed directly without any Wi-Fi or Bluetooth required. Meets / On are excluded from this to respect MyMeets + Mixing Meets development.
- Tama-Go figures can be added to the device and utilized in play.
- Saves from tamaemu (`.bin.sav` files) can be added like any ROM. They show in the game list with an *Emu* tag.
- Borders can be made from any picture in the web app (*Border manager*) and picked on the device under *Settings*, *Border*.
- The Tamagotchi Angel has a "speed up" (*Settings*, *Processor speed*) that just speeds up menuing. This is not implemented in all classic models, but this makes the Angel less of a pain in the ass to play.

## Troubleshooting

- **"No microSD card found":** use a FAT32 card, not exFAT, and push it in until it clicks. If this continues, ensure the microSD card isn't corrupted.
- **A card icon with a red exclamation mark next to the battery icon:** a save hasn't reached the microSD card. If the card has been removed, reinsert it to save the game.
- **"Can't save" when powering off or switching games:** the microSD card isn't answering. This happens when either the microSD card is removed OR something happened to corrupt the microSD card. If the microSD card has been removed, put the card back in. If the microSD card HASN'T been removed, try reseating it.
- **The picture is upside down:** menu, *Screen direction*.
- **USB removed before installation done:** Refresh your page and plug the device back in to start the installation process again.
- **The device won't connect to the installer:** close any serial monitor and unplug it. Turn it off (menu, *Power off*). Hold **A** and plug it back in, then try again.
- **The device isn't showing as an option to connect to the installer:** Ensure there are no other applications using the serial monitor. If you're unsure, restart your computer. If it still does not show, try another USB-C cable and ensure you're using Chrome or Edge. Firefox works, but requires the latest version.

## Building from source

Needs [arduino-cli](https://arduino.github.io/arduino-cli/). The first build takes a while.

```
python tools/build.py --setup     install the ESP32 core and libraries, then build everything
python tools/build.py tama        only the Tamagotchi app (also: meets)
```

Builds go to `prebuilt/`. Build from a path without brackets in it, as the ESP32 build fails on Windows otherwise. Hardware and flash
layout: [`docs/HARDWARE.md`](docs/HARDWARE.md). Serial commands: [`docs/SERIAL.md`](docs/SERIAL.md).

## Credits and licence

Tamacube is made by [maragotchi](https://github.com/maragotchi), [Cipt](https://github.com/Ciptdom) and Hamsteh. AI assistance was utilized.

The emulator code is GPL-3.0. It contains tamaemu by maragotchi and, for the first-generation games,
[TamaLIB](https://github.com/jcrona/tamalib) by Jean-Christophe Rona; see [`NOTICE.md`](NOTICE.md).

Logo designed by [Squalius-cephalus](https://github.com/Squalius-cephalus).

Included borders designed by [Kip](https://www.instagram.com/tamagotchi.ph/).

[Check out the 3D printed case for the Tamacube here!](https://www.printables.com/model/1945535-esp32-s3-216inch-virtual-pet-case/files)
