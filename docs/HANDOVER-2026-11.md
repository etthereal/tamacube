# Handover: Smart app and save fixes, 3–4 November 2026

What changed in both apps over these two days, why, how far each change has been checked, and what is still open. Read this before picking up
the Smart app, the card handling or the iD L-family saves. Nothing in this folder is under version control yet; every change below is in the
working tree and flashed to the test board.

"Checked on the board" means built, flashed and confirmed by the owner on the device or over serial. "Checked on the PC" means the PC build of
the Smart core (see [Investigating Smart bugs](#investigating-smart-bugs-use-the-pc-build)).

## At a glance

| Area | Change | Files | Status |
|---|---|---|---|
| Tamagotchi app | Buying rooms and items no longer freezes the game or holds a chime (iD L family) | `firmware/tama/src/app/emulation.cpp` | Checked on the board: rooms on IDLE, 15th, Princess Spacey; items on IDLE, Princess Spacey. iD L (original) untested |
| Tamagotchi app | Game list: the Smart is called "smart" / "Smart", and is marked "playing" when the list was opened from it | `firmware/tama/src/app/menus.cpp`, `firmware/tama/tama.ino` | Checked on the board |
| Both apps | No speaker pop on start-up or switching | `firmware/libraries/TamaBoard/src/TamaBoard.*`, `firmware/tama/src/app/lifecycle.cpp`, `firmware/smart/src/app/menu.cpp` | Checked on the board |
| Smart app | ROM read from the card's `/smart.bin` (not the compressed copy in flash); the flash save carried over once | `firmware/smart/src/app/romcache.cpp` | Checked on the board |
| Smart app | Resumes exactly where it was after a switch or a power off, instead of a cold start | `firmware/smart/src/app/resume.*`, `src/core/smart_lib.h` | Checked on the board |
| Smart app | The date survives a full restart | `firmware/smart/smart.ino`, `src/core/smart_lib.h`, `src/core/smart_pc.h` | Checked on the board |
| Smart app | The clock ran twice as fast (fixed 9 November) | `src/core/smart_pc.h`, `smart.ino`, and `tools/smart/pc_core/smart_pc.c` | Checked on the PC (30 min in Toy and Fast) and on the board (3 min, and across a restart) |
| Smart app | Black lines on taps: the picture is now drawn from a copy taken at a frame interrupt (9 November; how to undo it: `docs/FRAME-SNAPSHOT-REVERT.md`) | `src/core/smart_ppu.h`, `smart_lib.h`, `smart_if.h`, `src/app/screen.cpp`, `console.cpp`, and the PC core | Checked on the PC (no black lines in 1,504 renders, where live drawing showed one); board: see that file |
| Smart app | C acts at once, as on the other devices; hold C alone 2 s for the menu; no "Saving..." text | `firmware/smart/src/app/input.cpp`, `smart.ino`, `src/app/menu.cpp` | Checked on the board |
| Smart app | Quick taps that showed the ripple but did nothing | `firmware/smart/src/app/input.cpp` | Checked over serial (input trace) |
| Smart app | Camera photos and the album (were black, then striped) | `src/core/smart_pc.h`, `smart_ppu.h`, `smart_lib.h`, `src/app/screen.cpp` | Checked on the board |
| Smart app | Card failures: no garbage run, no old pet overwriting the new one | `firmware/smart/src/app/romcache.cpp`, `smart.ino` | The guards are checked; the retry path is not (a frozen card cannot be made on purpose) |
| Smart app | Diagnostics over serial: `O` `G` `H` `N` `n` `Z` and start-up memory marks | `src/app/console.cpp`, `smart.ino`, `romcache.cpp` | In the build; they change nothing unless used |
| Smart app | TamaSma Cards (the Smart's download cards) install through the game's own Connect > TamaSma Card > Download (9 November) | `src/core/smart_pc.h`, `smart_lib.h`, `smart_if.h`, `src/app/cardslot.*`, `menu.cpp`, `console.cpp`, `romcache.cpp`, the PC core, `tools/smart_cards.py` | See [TamaSma Cards](#tamasma-cards) |
| PC tools | The PC build of the Smart core has the same fixes; `tools/sdget.py` fetches the owner's save | `tools/smart/pc_core`, `tools/sdget.py` | Checked on the PC |

## Tamagotchi app (app0)

### Buying in the iD L family: no freeze, no held note

The firmware writes its flash through routines it copies into RAM, one halfword per call, polling the chip for every word. A 64 KB rewrite
(buying a room or an item) took seconds of emulated time: the game froze and the sound held a note. `emulation.cpp` does these writes in
one step:

* **The halfword routine** (`FLASH_ONE_CODE`): found in RAM by its code; already there before.
* **The block routine** (`FLASH_BLOCK_CODE`, rooms): it used to be matched byte for byte and so was only found in the iD L 15th. Two
  words differ per game: the address of the routine's skipped-words counter (in DST RAM, `0x84xxx`) and the flash chip's base (`0x2000000`,
  or `0xC00000` on the iD and iD Melody). `blockCodeAt()` now masks both and reads them from the code. The log line
  `[emu] flash block routine at …, its counter at …` shows the match.
* **The IDLE's item save** does not use the block routine. It copies the 64 KB block out to a spare block one halfword at a time (loop
  A), copies it back skipping the changed range (loop B), then writes the new data (loop C), each a loop of the game's own calling the
  halfword routine 32 K times. The loop shortcut (`LoopShape`, `stepFlashLoop`) recognises these loops by shape at the return address of a
  halfword call, and runs all passes but the last at once; the real code does the last one, so every register ends as it would. Loop C
  exists in every family ROM; loops A and B were only found in the IDLE.
* **Modes:** serial `@` cycles native → verify → off for both the routines and the loops. In verify mode the real code runs and the
  result is compared with the prediction (the stats line prints `flash loops mode … ok … bad`). The IDLE's three loops were verified
  3 of 3 before the default was set to native (`loopMode = 1`).

Open: item purchases on the original iD L were not tried. If one chimes, the log names the routine or loop that was used.

### Game list from the Smart

The Smart app's *Game selection* restarts into the Tamagotchi app's list (NVS `pickgame`). It now also sets `fromsmart`, and the list then
marks the Smart row as "playing" and starts on it. The Smart row reads "smart" with the tag "Smart", like the ROM rows ("other app" is
gone). C on that list goes back to the Smart, which resumes (below).

### Speaker pop

`boardAudioBegin()` switched the speaker amplifier on before the codec was set up. It now starts the codec on silence, waits
`AMP_SETTLE_MS` (30 ms) and only then enables the amplifier. `boardAudioOff()` switches it off before every restart and power off, in both
apps.

## Smart app (app1)

### ROM on the card

The Smart's 16 MB ROM had been packed into the `smartrom` flash partition only because the board had no card at the time. The app already
preferred `/smart.bin` on the card; the card simply did not have it. The file was put on the card over USB (`tools/sdput.py`).

* **Carry-over:** on the first start with `/smart.bin`, `carryFlashSavesToCard()` copied the 10 pages the game had saved in flash into the
  card file. It runs once only: NVS `smcarry` present means done.
* **No fallback to the old pet:** once the game has run from the card (NVS `smoncard`, or `smcarry` present), a missing or unreadable card
  shows "No microSD card" instead of starting the copy in flash. That copy holds an older pet, and running it would have diverged the two
  saves.

### Resume after a switch or a power off

The Smart has no snapshot like the Epson games; every start was a cold boot of its firmware. Now *Game selection* and *Power off* save the
whole emulated machine (about 92 KB: RAM, chip registers, picture and sound chips, CPU, timers) to `/smart.sav`, and the next start loads
it once and deletes it (`src/app/resume.cpp`, `sm_state_save` / `sm_state_load` in `smart_lib.h`). A power cut without a switch still
cold-starts from the game's own saved pages, as before.

When the list of saved parts changes (`SM_STATE_PARTS` in `smart_lib.h`), bump `SM_STATE_MAGIC`: an old file is then ignored, not loaded
into the wrong places.

### The date

The game checks a marker in its clock chip at start-up: register `0x02` must read `0x5a`. Missing means the clock lost power, and the game
sets its default date. The emulator cleared all the clock chip's registers on every `sm_boot()`, including a full restart and the game's
own chip restarts, so the date reset on each of them. Now:

* `sm_boot()` keeps the clock chip's registers (a CPU reset does not clear them on the real toy);
* `clocksSave()` (every 30 s, on a switch and on power off) stores the chip's counter (`smclk`), its registers (`smchipr`), and the I2C
  real-time clock's counter and registers (`smrtc`, `smrtcr`); `clocksRestore()` puts them back at start-up;
* the I2C clock is set and read on the same time base (it was set from the wall clock and read from emulated cycles).

Time spent switched off or in the other app is still not counted, as before.

**The clock ran twice as fast (found and fixed on 9 November).** The owner set 7:30 and an hour later the Smart showed 9:30, in Fast and, as
it turned out, in Toy too. The clock chip counts a 32768 Hz crystal: its 48-bit counter (registers `0x10`–`0x15` to set, `0x30`–`0x35` to
read) is seconds × 32768. The emulator used seconds × 65536, so every real second was two on the game's clock. The proof is the game's own
default: it sets `0x0a087050` above a 16-bit fraction, which at 32768 a second is 2020-09-01 10:00 counted from 2010-01-01, exactly the
default date it shows; at 65536 it is a day in May 2015. Freezing each clock in turn on the PC showed the time shown comes from this counter
alone (the I2C clock plays no part). The core now keeps `chip_base` in seconds and converts at 32768 a second both ways (`smart_pc.h`, and
the same in `tools/smart/pc_core/smart_pc.c`).

Two consequences:

* The stored counter (`smclk`) was in the old units. On the first start with the fix, `smart.ino` doubles it once (NVS `smclk2` marks it
  done), so the clock reads the same as before and then runs at the right speed. A clock set while the bug was there has gained time and
  needs setting once.
* The pet's needs follow the same counter (see the note at `frame_hz` in `smart_lib.h`), so they too ran at double speed before; they now
  go at the real toy's pace.

After a cold start the game shows "CHECK IF TIME IS CORRECT!" once and carries on; the time is not reset.

Whenever the game restarts its own chip, the app prints `[smart] the game restarted its chip …` and keeps the last one in NVS (`smchip`);
`S` and the boot report show it ("last chip restart by the game"). None has been seen yet. The owner once saw the machine "turn off" while
setting the date; that may have been one of these, or the game going to sleep.

### C button and taps

* C reaches the game the moment it goes down and for as long as it is held, with a 150 ms minimum so a very quick tap is not missed; it
  used to be held back until release. Holding C *alone* for 2 s opens the menu, as in the Tamagotchi app (`input.cpp` `cDown`,
  `smart.ino` `checkMenuHold`).
* A quick tap is kept up for the game until it responds. On the poll where the finger lifted, the code returned the value read before the
  replay started (0), so the game could see the tap split in two; neither half was long enough to open anything (the touch ripple, then no
  action). It now returns the replay at once (`input.cpp`, `touchZones`).

### Camera and album

The photos were black, and once that was fixed, striped. Three causes:

1. **No LCD panel.** A photo is a copy of the LCD panel's own picture memory. The game talks to the panel through `0x705b` (the byte) and
   `0x7050` (`0x208d` / `0xa089` send it as a command, `0xa0a9` as data, `0x20b7` clocks one byte back into `0x705c`). After command `0x2e`
   (memory read) it reads a dummy byte and then red, green, blue (6 bits each, at the top) for each of the 128 × 128 pixels (code at
   `0x0922b3`, called from `0x084e60`), and saves them as RGB565, 0x800 words at a time through the flash write at `0x090680`, into the
   photo slot at word `0x32c000` (card file bytes `0x646000`–`0x64dfff`). The emulator had no panel, so every byte read as 0. `lcd_ctrl()`
   in `smart_pc.h` now answers command `0x2e` with the picture being shown.
2. **The album's picture mode.** The album shows a photo through page 1 in bitmap mode with 16-bit colour (`ctrl 0x028b`) and no line table
   (register `0x7014` = 0). The emulator followed MAME's line-map mode and read a table from RAM address 0, which drew one line all the way
   down. A 16-bit bitmap without a line table is now drawn as a plain 128 × 128 RGB565 picture at x = 96, the LCD's window
   (`smart_ppu.h`).
3. **Two renders at once.** The read-back renders the picture on the emulation's core while the display task renders on the other; both
   use the picture chip's shared line buffer (`ppu_linebuf`). Both now take a lock the host provides (`sm_set_render_lock`, a FreeRTOS
   mutex in `screen.cpp`). **Any new code that renders the picture must take it too.**

Photos taken before these fixes stay black or striped: the damage is in what was stored.

Also changed along the way: RAM `0x2800`–`0x6fff` is backed by real memory now (PSRAM; it was dropped as unused). It did not cause the
black album, but it is harmless and closer to the toy.

### TamaSma Cards

The Smart's download cards install a whole card at a time, through the game's own download: nothing is written into the game's
memory from outside. (Added 9 November 2026.)

**For the owner.** Copy the cards to the board once: `python tools/smart_cards.py --port COM9 "<folder of card .bin files or zips>"`
(the Smart app must be running; they go to `/dlc_smart` on the microSD card, about 10 s per MB). Then hold C for the menu, *TamaSma
Card*, pick a card (B), and in the game: the button for the menu, swipe to the second page, *Connect* (bottom right), *TamaSma Card*,
*Download*, *Yes*. The game shows "THIS CARD: MAX 3 USES", reads the card twice (about 15 s for 1 MB, 30 s for 2 MB at Toy speed), says
"DOWNLOAD COMPLETE" and plays the card's scene. *Current Card* in the same menu then shows the card, and erases it if asked. The game
keeps one card at a time; a new download replaces the old one. The 1996 VR Headset card is a different kind (an item, "DOWNLOAD
CARD?"); it does not show under *Current Card*.

**How the game reads a card** (worked out on the PC build):

* A card is an SPI NOR flash chip, 1 or 2 MB (the VR card 128 KB), on the chip's SPI port `0x7940`-`0x7945`: a byte written to `0x7942`
  is clocked out, the answer joins a receive queue of 8 read at `0x7944`, `0x7943` holds how many wait, `0x7945` bit 3 says 8 do. The
  chip select is port A bit 12 (`0x7871`), low = selected. Driver: `0x009db1`-`0x009ff7` (JEDEC id `0x9f`, status `0x05`, write enable
  `0x06`, read `0x03` / `0x13`, program `0x02` / `0x12`, erase `0x20` / `0x21` / `0xd8` / `0xdc` / `0x60`); byte routines `0x08f796`-`0x08f898`.
* There is no card-detect line. The game reads the header (`0x0708a9`) and looks for `BANDAINTPD_0_0_0TAMASUMA_TIM0000` at byte 0x10;
  an empty slot reads zeros: "CANNOT READ CARD". Header: its 4 KB sectors - 1 at byte 0, two bytes at 2 that differ per card (not worked out), the card number
  at 0x32, its date at 0x36, a 16-byte check value at 0x40.
* Port A bit 9 (`0x7870`) is **not** card detect. It must read high: low, the game refuses the download (`0x091481`), and a cold start
  waits for ever at `0x089f6e`.
* Before reading, the game wants the battery at 3.6 V or more (`0x00cef9`, the float at RAM `0x5ea`). The emulator's battery shortcut
  (`0x08b5af`) never filled that in, so *Download* said "CHARGE BATTERY". It now writes 5.25 V there every time, the value the
  game's own routine works out from the emulator's reading.
* The card's data goes to the game's flash from byte `0x32f000` (pages 815-1069 for 1 MB, to 1325 for 2 MB; the VR card to pages
  1327-1357), and the save pages 4092 / 4093 change.
* Afterwards the game erases the card's first 4 KB and writes the header back with this toy's id in bytes 4-7 and a new check value:
  the "MAX 3 USES" count is on the card.

**The emulator** (`SmCard` in `smart_pc.h`, `sm_card_insert` in `smart_lib.h`; the same in `tools/smart/pc_core`): the SPI port answers as
that flash chip while the card's chip select is low, and as before otherwise (other code uses the same port). The host hands the
card over 4 KB at a time through a callback. Nothing of it is in the saved state (`SM_STATE_MAGIC` is unchanged): after a restart, a
power off or a switch the slot is empty.

**The board** (`src/app/cardslot.cpp`): a card is read from its file as the game asks, through one 4 KB buffer (PSRAM); the file stays
open while the card is in, and is closed before a microSD restart (`cardSlotCardRestarting()` in `romcache.cpp`). The header page is
kept in memory, and the game's write to the card changes only that: **the file is never written, so a card never runs out of uses.**
The menu row *TamaSma Card* lists `/dlc_smart`. Serial: `V` shows the slot and the folder, `V/name` puts a card in, `V-` takes it out.
`F` now creates the folders of the path it is given.

**Speed and the black screens.** The first board build downloaded at 3 to 10 % of real time: the game runs about 100 million
instructions for a 1 MB card, none of them translated code. The picture was black for 17 s while the game read the card the first
time (it blanks its picture for that, then asks "MAX 3 USES"), and during "LOADING" (50 s) it flashed black, because the frame copy
(`makePicture()` in `screen.cpp`) gave up after 40 ms and drew the game's half-updated live picture. Three changes, the same day:

* `card_hle()` in `smart_lib.h` (and the PC copy) does the download's four hot loops natively, all but each loop's last pass: the card's
  bulk read (`0x08f849`), the two checksum loops (`0x070b96`, `0x070d43`) and the page-program loop of the routine the game runs from
  RAM (`0x0001ef`, checked by its code; every flash write of the game goes through it, saves included). `NOHLE=512` switches them off on
  the PC. With and without them the PC gives the same flash image and the same card, byte for byte, for a 1 MB and a 2 MB card.
* `makePicture()` keeps waiting for the frame copy while the game's clock still moves (up to 1 s), so a slow stretch shows whole
  pictures less often instead of broken ones. With the game stopped it falls back to the live picture after 40 ms as before.
* While the picture is black and the game has read from the card in the last 0.7 s, the board draws "Reading the card..." over it
  (`cardReadGoingOn()` in `screen.cpp`).

On the board afterwards: the first read of a 2 MB card took about 5 s (it would have been about 34), and the owner's own download of a
2 MB card ran at 0.36-0.49x real time, about 35 s from *Download* to the end, 484 pages saved, no failure.

A download changes 255 to 511 pages of the game's flash; they are saved to `/smart.bin` 40 at a time once the game has been quiet for
3 s, as any save.

**Checked.** On the PC build (the owner's save of 9 November 12:43, a copy): all 18 English cards reach "DOWNLOAD COMPLETE" through the
game's own menus, the 17 Friends / Change cards then show under *Current Card* (looked at for Rainbow Friends: its name, its
character, its visit scene), and a fixed tour (cold start to home, the menus, the card menu without a card, sleep) gives the same pictures
as before the change except *Download* without a card, which now says "CANNOT READ CARD" instead of "CHARGE BATTERY".
On the board (9 November, 16:00-16:07, over serial): the 18 cards copied with `tools/smart_cards.py` (checksums match); the menu row
and the list work (canvas dumps); Rainbow Friends went in from the list and with `V/Rainbow Friends`; the game's *Download* showed
"THIS CARD: MAX 3 USES", read 2,089,040 bytes of the card (510 pages from the file, none failed), made its 81 writes and showed
"DOWNLOAD COMPLETE", the same figures as on the PC; pages 815-1069, 4092 and 4093 were saved to `/smart.bin` with no failed save and
no card restart; the game went on at 1.00x. Internal RAM while running: 3.7-3.8 KB free, as before. **Rainbow Friends is now the
owner's current card**; *Current Card* erases it.

The first board build said "CHARGE BATTERY" although the PC did not: after the game wakes from sleep its set-up routine (`0x08b72a`)
leaves 3.33 V at `0x5ea` from its first reading, and the shortcut then only filled the value in when it was 0. It writes it every time now.

**Not checked:** how "Reading the card..." and "LOADING" look on the panel now (the owner ran a download with this build and said it
works; no picture of the panel was taken); *Current Card* on the board (it was looked at on the PC only); a 2 MB card or the VR Headset card on the board (PC
only); a card read failing or the microSD card restarting during a download; taking the board through *Game selection* or *Power off*
with a card in (the slot is then empty by design); the Japanese originals in "Tamagotchi Smart backups".

### Card failures

During a photo save the card once stopped answering until it was re-seated (a restart is not enough). Page reads then came back as `0xff`
filler, and the game ran it as code. After the restart without the card, the app fell back to the old pet in flash, and the carry-over
would have copied that over the newer save when the card came back. Now:

* **One file handle.** `/smart.bin` is opened once with `"r+"`, and saves go through that handle. Every save used to open a second
  handle, which needs up to about 4 KB of internal RAM, while the largest free internal block is about 3 KB. That is the likely cause of the
  failures, though not proven.
* **Retry, then stop.** A failed read or save restarts the card (`cardRemount()`) and tries again; if the card still does not answer, the
  game stops with "SD card error: restart" and nothing more is saved (`romCacheFailed()`).
* **The guards above** (carry-over once, no flash fallback).

A photo save after the change went through cleanly, and a stress test of 291 saves and 300 reads passed. The retry path itself has not run
for real.

## Internal RAM in the Smart app

Measured on 4 November 2026 (start-up marks and `H`). The chip has 512 KB of internal RAM shared by code and data; while the game runs about
4.5 KB is free, the largest block about 3 KB. **Nothing has been freed yet; the owner wants to decide first.**

Fixed at build time, about 357 KB:

| What | Size |
|---|---|
| Translated game code, `.iram_hot` (103 functions) | 166 KB |
| Code that must run from RAM, `.iram0.text` (fast interpreter 26 KB, `sm_run`, `wr`, `io_read`, system code) | 112 KB |
| Variables (`ram_lo` 20 KB, `io` 8 KB, interrupt stack 4 KB, sprites / sound / palette 9 KB, …) | 69 KB |

Taken at start-up (heap of 122 KB):

| Step | Size | Notes |
|---|---|---|
| before `setup()` | ~40 KB | system tasks, the 8 KB loop stack (2.5 KB used), USB |
| serial | 4.9 KB | 4 KB receive buffer, needed by `F` uploads |
| screen | 15.7 KB | 9 KB band buffer (12 lines), 4 KB graphics-library buffers |
| card + page cache | 23.0 KB | 16 KB page table (`fl_tbl`, a pointer per 4 KB page), the file system |
| sound | 19.2 KB | the I2S driver also opens an input channel nothing uses (~5.8 KB), output buffers 5.8 KB, 4 KB task stack |
| screen task | 6.8 KB | 6 KB stack, ~2 KB used |
| save task | 7.0 KB | 6 KB stack |

Options when the owner says so: drop the I2S input channel (~5.8 KB) and trim the task stacks to what they use (6–9 KB), at no cost;
smaller screen bands (a few KB, slower drawing); the page table in PSRAM (16 KB, every ROM read goes through it); less translated code
(slower game). The build is right at its limit: adding even 56 bytes of internal data broke the link while these notes were written, so new
code that touches hot paths should be `noinline` and kept out of internal RAM.

## Serial commands added to the Smart app

See also `docs/SERIAL.md`.

| Command | What it does |
|---|---|
| `O/path` | sends a card file to the PC with flow control and a CRC (`tools/sdget.py`); saves changed pages first |
| `G<addr>,<words>` | memory as the picture chip and DMA see it (RAM, then the flash image from `0x9000`), 8 words a line, hex |
| `H` | internal heap total / free / largest block, DMA and PSRAM free |
| `N` / `n` | start a log of flash-chip commands (not status reads) and DMA into registers or above `0x9000`, with the save's source pointer `[0477]`; print it |
| `Z<rounds>,<pages>` | card stress test: re-saves cached pages unchanged and reads uncached ones, timed |
| `S` | now also shows the last chip restart by the game |
| `V` | the TamaSma Card slot and the cards in `/dlc_smart`; `V/name` puts a card in, `V-` takes it out |

The start-up report prints `[mem] <step> took …` for each step, and the stats every 5 s include `internal free …, largest block …`.

## Investigating Smart bugs: use the PC build

Most of the camera investigation was done blind over serial on the board, a round of flashing and asking the owner per question. The PC
build of the same core answered it in minutes. Start there.

* **Build:** the core in `tools/smart/pc_core` builds as a library with Zig:
  `python -m ziglang cc -O2 -shared -target x86_64-windows-gnu -o smart_win.dll smart_lib.c unsp_core.c` (no translated code: the plain
  interpreter, fast enough on a PC). It has the same core fixes as the board (ported on 9 November and checked there: a photo is stored
  and shown in the album, a saved state loads back to the same picture, the clock chip's marker survives `sm_boot`), and the same exports
  (`sm_state_*`, `sm_chip_regs`, `sm_rtc_*`, `sm_chip_restarts`, `sm_mem`, `sm_set_render_lock`, and `sm_set_frame_hz` for Toy (34.6, the
  default now, as on the board) and Fast (60)). The two copies are kept by hand: a fix to
  `firmware/smart/src/core` belongs in `tools/smart/pc_core` too. On the PC the chip clock follows emulated time and `play_smart.py` keeps
  only the flash image, so its date resets on every start.
* **The owner's save:** `python tools/sdget.py /smart.bin smart_live.bin` fetches the card file from the board (about 75 s). Load it as the
  ROM: the save is inside.
* **Driving it:** call `sm_init`, then `sm_input(mask)` and `sm_run(cycles)` a frame at a time (touch zones 1 bottom-right, 2 top-right,
  4 top-left, 8 bottom-left, 16 the button), screenshots from `sm_picture`, RAM from `sm_peek`, the flash image from `sm_save`.
  Menus close on their own after a few seconds of no input, and screens animate; wait for the picture to stand still rather than fixed
  times.
* **A TamaSma Card:** `sm_card_insert(page, bytes)` with a callback returning the card's n-th 4 KB (from ctypes:
  `CFUNCTYPE(c_void_p, c_uint32)`, returning the address inside a buffer that holds the image); `sm_card_stats` counts the game's reads and writes.
* **Traps:** add a hook address to the `hooked[]` list in `sm_boot` and catch it in `idle_hook` to log a function's arguments from the
  stack (`[sp+3]` onwards on entry); `wwatch_lo` / `wwatch_hi` log writes to an address range.
* **Reading the ROM:** `tools/smart/unsp_dis.py` disassembles; CPU word address `a` ≥ `0x9000` is ROM word `a - 0x9000`.

## Gotchas

* **Git Bash rewrites `/smart.bin`** in command arguments into a Windows path; run `tools/sdput.py` / `tools/sdget.py` from PowerShell, or
  set `MSYS_NO_PATHCONV=1`.
* **The owner plays during tests.** Never restore an old save or send random input without asking; a flash restarts the Smart (it comes back
  where it was, with the date kept).
* **Flashing app0 while the Tamagotchi app runs** loses up to 5 minutes of the running game unless `S` saves a snapshot first.
* **The Smart's internal RAM is full** (see above).

## Still open

* **The SD card stops answering, and memory is not the cause** (9 November 2026). At 14:26:37 a save failed as the game woke, and
  every save and card restart after it failed too. Even with 4.3 KB in one block free, the restarts still failed. After the app1 flash
  (a chip restart), the boot itself said "no SD card" with 43 KB of internal RAM free. So the card itself hangs, and only cutting its power
  (or re-seating it) brings it back; a chip restart does not. This morning's "SD card error: restart" was very likely the same.
  Each card restart now prints a `[card]` line: the free memory, which step failed, failed allocations, and the card's answer to a raw
  go-idle (0x01: it is there, 0xff: nothing). The serial command `C` forces one while the game runs. Both are in
  `firmware/smart/src/app/romcache.cpp` and `console.cpp`. Not known yet: what hangs the card (it has always been during a save), and
  whether the power chip can switch the card's supply.
  After the owner re-seated the card and power-cycled the board (14:34), `C` during play restarted the card fine in 103 ms with the
  largest free block at 3.2 KB and no failed allocation: a restart needs no large internal block. It even left 4.3 KB more internal RAM
  free (the new mount's buffers went to PSRAM).
* **Unchanged pages are no longer written** (9 November 2026, `firmware/smart/src/app/romcache.cpp`). Every hang came during a save, and
  most saves were for nothing: on waking, at CONTINUE and after play, the game erases its save pages 4092/4093 and programs the same bytes
  back (counted on the PC core: about 2,600 words a page, the pages identical afterwards). The board marks a page changed on any write,
  so it wrote both pages to the card every 4-7 s while awake (88 of 96 page writes on 9 November). Now each page's checksum of what is
  stored (read from the card, or last saved) is kept in PSRAM (20 KB), and a save whose page still matches is skipped:
  `[smart] page N unchanged: not written`. The page is copied before the checksum, so the checksum is of exactly what was written. The
  stress test `Z` still writes unchanged pages. To undo, copy `backups/before_skip_unchanged_2026-11-09/romcache.cpp`
  (with the `[card]` diagnostics already in) back to `firmware/smart/src/app/`.
* Item purchases on the original iD L.
* The Smart app's internal RAM headroom (options above, waiting on the owner).
* A watchdog restart seen once before these fixes ("restarted itself after 925 s", during a photo save); the stuck addresses are in the
  hang record (`S`). Probably the same card failure.
* Thin dark lines on the Smart's picture while it is touched: unrelated, not fixed (an earlier investigation ruled out the picture itself).
