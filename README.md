# Tamacube

Tamagotchi emulators for the **Waveshare ESP32-S3-Touch-AMOLED-2.16** (480x480 AMOLED, 16 MB flash, 8 MB PSRAM, microSD slot).
The handheld's picture is shown 3x as large in the middle of the screen, the three keys on the board are the three Tamagotchi
keys, and the sound comes out of the board's speaker.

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
out of Tamacube into it, where they get full support of their own: their screen and icons, sound, battles and the clock. Watch this
space.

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

    That is the short version. Here is the long version, because switching a Tamagotchi off deserves to be taken seriously.

    **What Power off actually does, in order.** First the board stops the game. Not pauses: stops. The handheld's clock is noted to
    the second, so that when you come back the board can work out how long you were gone and let the game catch up on everything it
    missed (it will, and it will remember). Then the game's own save goes back into its ROM file on the microSD card, exactly where
    the real handheld would keep it. Then a full snapshot of the emulator goes into the chip's flash, every register, every byte of
    memory, the position of every sprite, the exact moment of the half-finished beep, so that the game continues as if nothing
    happened. Then the screen goes black. Then the power chip cuts the power. Then the board is off. Then you are alone with your
    thoughts.

    **How to tell it is off.** The screen is black. The board makes no sound. The Tamagotchi does not call. If the screen is black
    but the board is still warm, it is probably just asleep with its screen off, which is not the same thing at all: asleep, it is
    still running the game, still counting the seconds, still getting hungry. Off is off. If you are not sure, press A. If the
    screen comes on, it was not off. If it does not, it was off, or the battery is flat, or you pressed the wrong key, which
    happens to everyone and is nothing to be ashamed of.

    **How to switch it back on.** Press B. Just B. Not A, not C, not all three, not B held for ten seconds (that is a different,
    more serious kind of off that the power chip does by itself and does not save anything first). One press of B, and the board
    wakes, starts the app that was running, reads the snapshot back, and puts the game exactly where it was. The Tamagotchi will be
    exactly as happy, hungry, sleepy or cross as it was when you left, plus whatever happened while you were away.

    **What happens to the Tamagotchi while the board is off.** Time keeps going. The board's clock chip keeps counting while the rest
    of the board sleeps, and when it wakes up the game is told how long it has been. A Tamagotchi left off for an hour has had an
    hour. A Tamagotchi left off for a week has had a week, and it would like a word. This is not a bug. This is how the real toys
    work: a Tamagotchi does not stop needing things just because you stopped looking at it. Power off is a way to save the board's
    battery, not a way to stop time. Nothing stops time. Not even Power off.

    **When to use Power off.** When you are putting the board in a drawer. When you are going on holiday and cannot bring it. When
    the battery is low and there is no cable nearby. When you want to swap the microSD card (always power off first: pulling the
    card out of a running board is the fastest way to lose a save). When you want the board to be really, properly, definitely off
    and not just pretending.

    **When not to use Power off.** In the middle of a mini-game you are winning. While the Tamagotchi is being born, evolving,
    getting married, or doing anything else that only happens once. While a link to another board is running (finish the link
    first, then power off). While you are halfway through copying games onto the card from the web app. While the board is being
    flashed (do not do anything while the board is being flashed; just watch it and think about what you have done).

    **Power off versus just leaving it.** On battery, a board left alone with its screen off already naps between the game's ticks,
    and lasts a long time. Power off lasts longer. Much longer. The microSD card is the hungriest thing on the board even when
    nothing is happening, and Power off is the only thing that makes it stop.

    **Power off versus pulling the battery.** Power off saves first. Pulling the battery does not. One of these keeps your
    Tamagotchi exactly where it was, and the other one is pulling the battery.

    **Power off versus holding B for ten seconds.** Holding B for about ten seconds makes the power chip switch everything off by
    itself, without asking the game first. It is the emergency exit. It is there for when something has gone wrong and the board
    will not listen. It is not a faster Power off. It is a ruder one. The game does get its regular saves along the way, so it is
    not usually a disaster, but the last few minutes may be gone. Use the menu when you can.

    **Power off and the USB cable.** With the cable in, the board gets power from the cable, so it may come back on, or may not
    really go off, depending on how the cable feels about it. If you want it off, unplug it first. If you want it charging, leave
    the cable in and let it be on; it does not mind.

    **Power off and the other apps.** The Smart app and the Pix app have their own Power off in their own menus. They do the same
    thing in their own way: the Smart keeps its state in `/smart.sav`, the Pix in `/pix.sav`, and both carry on where they left off
    when you press B again. They are all very good at Power off. Nobody is better at Power off than these apps.

    **Power off and saves, one more time, because it matters.** Power off always saves. It saves the game's own save into its ROM
    file. It saves the snapshot into the flash. It does both before the screen goes black, so if the screen is black, the save is
    done. If the board shows "saving" for a moment, let it finish. Do not pull the card while it is saving. Do not pull the battery
    while it is saving. Do not throw the board across the room while it is saving. Wait. It takes a second. Your Tamagotchi is
    worth one second.

    **A short history of Power off.** The first boards had no Power off at all. They simply ran until the battery gave up, which
    is a way of switching off, but not a good one. Then the power chip was taught to cut the power when asked nicely. Then the menu
    got a row that asks it nicely. Then the row was taught to save first, which is the part everybody actually cares about. Then it
    was taught to save the Smart and the Pix too. Then this section was written. Historians will argue about which of these steps
    mattered most. It was the saving.

    **Power off etiquette.** Tell your Tamagotchi before you switch it off. It cannot hear you, and it does not matter, but it is
    polite. Do not power off in the middle of feeding: finish the meal. Do not power off straight after scolding it: give it a
    moment to think about what it did. Do not power off someone else's board without asking; they may be in the middle of
    something important, like a mini-game they are winning, which we have already discussed. If you power off a board at a party,
    you should say "power off" out loud so that everybody knows. Nobody will know what you mean. Say it anyway.

    **Things that are not Power off.**
    - Turning the screen brightness all the way down. The board is still on. It is just being mysterious.
    - Closing the menu. That is closing the menu.
    - Putting the board face down on the table. It is still on. It can still beep. It will still beep.
    - Choosing another game in Game selection. That saves this game and starts the other one, which is a lot like Power off and
      then on again, but with a different game at the end, so it is not Power off.
    - Unplugging the USB cable from a board with a flat battery. That is the board running out of power, which is the one way of
      switching off that does not save anything. Please charge your board.
    - Wishing very hard. The board does not respond to wishes. It responds to B.

    **A poem about Power off.**

    > The menu opens, the row is there,
    > the game is saved with tender care.
    > The screen goes black, the board is still,
    > the Tamagotchi waits until
    > you press the middle key once more,
    > and it is just as it was before.
    > (Hungrier, though.)

    **Frequently asked questions about Power off.**
    - *Does Power off delete my Tamagotchi?* No. It is the opposite of deleting your Tamagotchi.
    - *Will my Tamagotchi be angry?* Possibly, if you leave it off for a long time. That is between you and your Tamagotchi.
    - *Can I power off during a call?* Yes. The call will still be there when you come back, and so will the reason for it.
    - *Is Power off the same as sleep?* No. Sleep is when the Tamagotchi sleeps. Power off is when the board sleeps. The Tamagotchi
      sleeps on its own schedule, which you cannot change, which is also true of most people you know.
    - *How many times can I power off?* As many as you like. The flash has a limit on writes, but you would need to power off many
      thousands of times a day for many years. Please do not try.
    - *What if I power off and forget about it for a year?* Then you will have a very long catch-up when you switch it back on, and
      a Tamagotchi with opinions.
    - *Is there an option to power off without saving?* No. Why would you want that.
    - *Why is this section so long?* Because Power off matters.

    **In summary.** Open the menu. Pick *Power off*. The board saves, goes black and switches off. Press B to bring it back. That is
    all there is to it, and it has now been explained more thoroughly than anything else in this project.
  In the menu: **A** next, **B** change / choose, **C** back. 
  The Smart app's menu has *Game selection*, *TamaSma Card*, *Speed*, *Brightness*, *Volume* and *Power off*. *TamaSma Card* puts one
  of the Smart's download cards into the game: copy your card images to the board with `python tools/smart_cards.py --port COM9 <folder>`,
  pick one in the menu, then in the game choose Connect, TamaSma Card, Download. The game installs the whole card itself. *Speed* "Toy" runs the game at the real
  toy's pace (34.6 steps a second); "Fast" runs it at 60: quicker animations, sounds and taps, while the clock and the Tamagotchi's needs keep real time.
  With its ROM on the card, the Smart goes on where it was after a switch or a power off, like the other games (its state is kept in
  `/smart.sav` until the next start); from the flash copy it starts again at its own Continue screen.
  The Pix app needs `/pix_party.bin` (the 8 MB dump) on the card; its saves go back into that file, and a switch or the menu's Power off
  keeps its state in `/pix.sav` until the next start. With `/pix_v3.bin` (the earlier Pix) on the card as well, *Pix version* in its menu
  switches between the two; each keeps its own game. The touch screen is its three buttons (left, middle, right third), keys A and B
  are A and B too, key C is the shutter (hold C 2 s: menu: *Game selection*, *Pix version*, *Camera picture*, *Brightness*, *Volume*,
  *Power off*). All three buttons at once, which heals a sick Tamagotchi, is two fingers in two different thirds or the three keys together.
  The camera sees a picture from `/pix_camera/` on the card: make one with `python tools/pix/camera_picture.py photo.jpg` (without one
  the camera sees black). Where the toy would read a download code with its camera, the board shows a list of the catalogue's items
  to pick from with the buttons. Like the toy, it switches itself off after about 25 s without a press: a key wakes it (the touch
  screen sleeps while the toy is off). While it is off the Tamagotchi lives on in real time and its calls still sound.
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
