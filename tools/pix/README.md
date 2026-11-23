# Tamagotchi Pix: PC emulator and development notes

The Pix (and Pix Party) runs on a **Sonix SNC7320**: an ARM Cortex-M3 class CPU (Thumb-2) with a picture unit, 256 KB of fast RAM, 8 MB of
RAM and an 8 MB SPI flash. This folder holds an emulator of it for the PC, written from the firmware dump alone, and the notes of its
whole development in the order things were found.

**Where it stands (17 November 2026).** The machine in C (`pc_core/`) is the core of the board's Pix app: `python tools/build.py pix`
copies it unchanged into `firmware/pix`, and `firmware/pix/src/app` is the board's side (card, screen, touch, sound, menu, power).
On the board it plays the Pix Party (`/pix_party.bin`) and the earlier Pix (`/pix_v3.bin`) at the toy's pace on its everyday screens,
saves into the dump on the card, shows the camera a picture from the card and answers the toy's download-code reader from a list.
A fix to the machine belongs here in `pc_core/`, never in the copies under `firmware/pix`. The top of this file describes the first
days; later sections ("The C machine", the native routines, the second ROM, the download codes, the board's power) carry on from there.

State on 11 November 2026, when this file was started: the firmware boots, shows its logo, and runs its whole first-time set-up (language, clock, nickname, birthday,
a photo through the modelled camera, favourites), saves to flash, and starts the game: the egg is delivered to the living room, the toy
switches itself off and on again as the real one does, the egg hatches and the baby calls for attention. Nothing has been played beyond
that point. Its sound (a square-wave beeper) is modelled and plays in `play_pix.py` when the `sounddevice` package is installed.
Since 12 November the shutter takes photos (JPEG encoder, "Taking a photo"); not done: the album (the JPEG decoder), the infrared
link, where the pet is saved, and parts of the picture unit. The whole machine also exists in C
for the ESP32 board, checked against the Python one ("The C machine" below).

## Use

Put your dump in `roms/pix_party.bin` (8 MB), then in `pc_core/`:

    python -m ziglang cc -O2 -shared -target x86_64-windows-gnu -o pix_win.dll arm_core.c

| Script | What it does |
|---|---|
| `play_pix.py [rom] [picture]` | the Pix in a window; keys A, S, D are the three buttons, Space the shutter. The camera sees `picture` (a test pattern without one). The flash is kept in `pix_state/pix_live.bin` |
| `tocam.py` | `tocam.go()` runs a fresh toy through set-up to the camera, for scripts |
| `walk.py out.png step ...` | runs it through scripted button presses (`a`, `b:90`, `s` for the shutter, `120`) and saves one sheet of pictures, one per step |
| `shots.py out_folder frames [every]` | runs it and saves a picture every `every` frames; prints where the firmware is and which hardware registers it touched that have no model |
| `explore.py [million instructions]` | runs without the frame interrupt and reports where it stops: for the first steps of bringing up new hardware |
| `difftest.py [instructions]` | checks the ARM core against Unicorn, instruction by instruction, on the firmware's own code (needs `pip install unicorn capstone`) |
| `disasm.py out_folder` | linear disassembly of both code blocks, with literal values and strings |

| File | Holds |
|---|---|
| `pc_core/arm_core.c`, `.h` | the ARM core: Thumb-2 interpreter, exceptions with priorities, SysTick, NVIC, bit-band, idle skipping. One instruction = one cycle |
| `pixpc.py` | loads the dump, maps the memory, routes hardware registers to models |
| `pixhw.py` | the hardware models, in Python while they are being worked out |
| `ppu.py` | draws the picture from the picture unit's registers and memory |

The ARM core was compared with Unicorn over the first 1.5 million instructions of the firmware (`difftest.py`): no differences.

## The flash image

| File offset | Address when running | What |
|---|---|---|
| 0x000 | | header: `SNC7320A`, then at 0x10 the address (0x60001000) and size (0x10000) of the code the chip's boot ROM loads; `5A5A` version word at 0x1FA |
| 0x1000..0xDA74 | 0x00000000 | 51 KB loaded into program RAM: vector table, FreeRTOS, the main loop and the hot code |
| 0x11000..0x95774 | 0x10000000 | 542 KB run in place through the flash cache: everything else. The first block calls it through small jump stubs |
| 0x200000..0x490000 | 0x60200000 | pictures, LZ4 frames behind a table that starts with `224` (no sound data: melodies are note tables in the code) |
| 0x7FC000, 0x7FE000 | 0x607FC000 | settings, two copies of 0x2000 bytes each (a 0x1010-byte block kept at 0x30001468 while running). In this dump both start `48 00 00 00` and are otherwise 0 |
| rest | | 0x00 or 0xFF in this dump, apart from a few bytes at 0x693000; where the pet itself is saved is not identified yet |

## Memory map

| Address | Size | What |
|---|---|---|
| 0x00000000 | 256 KB | program RAM: the first code block in its first 64 KB, the rest zeros. The size is a guess (the successor chip has 256 KB there); the firmware reads past 64 KB when it opens the Fridge (see "The C machine") |
| 0x08000000 | 64 KB | the chip's mask ROM. **Not in the dump.** `pixpc.mask_rom()` stands in for the three things the firmware uses: the word at 0xFFF8 (0x99D648D9, tells chip variants apart), a flash set-up routine at 0x603C that returns the flash ID, a routine at 0x1490 used when a fatal error is recorded |
| 0x10000000 | 1 MB | cached window onto the flash, starting at flash offset 0x11000 |
| 0x18000000 | 256 KB | fast RAM: stacks, sprite pixel data (0x18018000) |
| 0x20000000 | 4 KB | small RAM the start-up code clears |
| 0x30000000 | 8 MB | RAM. The firmware clears 7 MB of it at start; the top 1 MB (0x30700000) is given to the flash cache. After set-up about 1 MB had been written to |
| 0x40000000 | | hardware registers, with the Cortex-M bit-band alias at 0x42000000 |
| 0x60000000 | 8 MB | the flash, uncached |

The firmware has two start-up paths. If system control registers 0x45000000 and 0x4500000C both read 0 it takes a short path that skips
clock and RAM set-up (probably for a development board); on the real chip they are not 0 and it sets up the PLL, the RAM controller and
the flash cache. The models here follow the real path.

`0x45F6` is the firmware's fatal error routine: it ends in one of several endless loops at 0x4614..0x4620, one per error code (5 = RAM
set-up failed, 6 = flash ID not accepted). If the emulator sits there, a hardware answer is wrong.

## Hardware registers worked out so far

| Block | Address | Interrupt | Notes |
|---|---|---|---|
| Timers 0..7 | 0x40000000 + 0x1000 n | 38 + n | +0 bit 0 run, bit 1 reset; +4 count; +8 prescale; +0x14 match control; +0x18.. match registers. The match registers take values wider than 16 bits (0x23880 was seen), so the counters are wider than `pixhw.Timer` reads back. Timer 6 is the speaker (see "Sound"); timer 3 is a fixed 1 kHz PWM with 7 duty levels from the settings, probably the backlight |
| Watchdogs | 0x40008000, 0x40009000 | | written with a 0x5AFA key; not modelled, nothing waits for them |
| I2C 0..2 | 0x40010000 + 0x1000 n | | see `pixhw.I2CBus`. Bus 1 has a clock chip at address 0x51 that behaves like a PCF8563. Bus 0 has the camera chip at 0x21: a GalaxyCore GC0308 (register 0 must read 0x9B; the firmware resets it with 0xFE = 0x80 and then writes 282 register values, 5 ms apart) |
| Shared DMA | per block, e.g. 0x40025110 | | each block that moves data has four registers: +0 and +0xC addresses, +4 length, +8 control (bit 0 start, reads 1 while busy; bits 24:16 a count). The driver is at 0x1006DBCE..0x1006DD48 |
| GPIO ports 0..4 | 0x40018000 + 0x1000 n | | +0 data. A pin number in the firmware is port * 16 + bit. **Buttons: port 2 bits 0, 1, 2 (A, B, C), high while touched.** The shutter button is not here: see system control. **Port 4 bit 10 is the power switch**: see "Power" below |
| Flash controller | 0x40022000 | | see `pixhw.FlashCtl`. Reads and page programs go straight through the 0x60000000 window (the core lets a write there only clear bits); the block erases 4 KB sectors and reads the flash's status |
| Flash cache | 0x4002F000 | | +4 = where its 1 MB of RAM is |
| Analogue converter | 0x4003A000 | 9 | see `pixhw.Adc`. Channel 0 is the battery: below 2.0 V (after filtering) the game shows LOW BATTERY. The reading only arrives if interrupt 9 is delivered as a level |
| RAM controller | 0x40040000 | | only the status bits its set-up waits for (`pixhw.DRAM_READY`) |
| Picture unit | 0x40050000 | 4 (end of frame) | below |
| JPEG encoder | 0x40027000 | 55 (input taken), 56 (output buffer full) | channels 8 (in) and 9 (out); see "Taking a photo" |
| JPEG decoder | 0x40028000 | 13, 14 | channels 10 (in) and 11 (out); not modelled, see "Taking a photo" (the album) |
| System control | 0x45000000 | | +4 PLL, +0xC clock source, +0x10 divider; **+0x300 bit 15 = the shutter button, low while pressed** (three low readings in a row count as a press) |

Interrupt handlers also exist for interrupts 3, 10 to 14, 50, 51, 55, 56 and 63: 10, 11 the camera, 50, 51 the scaler, 55, 56 the
JPEG encoder, 13, 14 the JPEG decoder (from their drivers); what raises 3 and 63 is not known.

### The picture unit

It is a relative of the GeneralPlus unit in the Tamagotchi Smart (`tools/smart/pc_core/smart_ppu.h`): the sprite words, the palette format
and the line-table bitmap mode are the same ideas with a different register layout. The panel is an ST7735-type LCD with a 129 x 128
window (2..130, 1..128); 128 x 128 pixels are drawn here.

| Register | Meaning |
|---|---|
| +0x00 | control: bit 0 = bitmap layer shown (set for the logo, clear afterwards) |
| +0x10 | layer 1 control: bit 3 on, bit 0 bitmap through a line table. +0x14, +0x18: where its two tables are, as word indexes into the unit's memory |
| +0x4C | address of the sprites' pixel data (+0x50 = its high half) |
| +0x54 | bit 15 starts a copy into the unit's memory (source +0x58, destination +0x60 / +0x64, length +0x68) and reads 1 until done. Modelled as done at once without copying: the firmware has only been seen to clear with it |
| +0x6C | blend level of sprites with attribute bit 14, 0..16 (16 = sprite fully over what is below). The firmware gives it its object alpha (0..63) / 4 |
| +0x70 | background colour, RGB565 |
| +0x74 | fade of the whole picture: bit 7 on, bits 4:0 level 0..16 (16 = all fade colour), bit 5 set = towards black, clear = towards white. Bit 6: always written 0, meaning unknown. Set by 0x1006FD18 (on, level, bit 6, bit 5) |
| +0x78..+0x84 | a window (0, 0x80, 0, 0x80). Not drawn |
| +0xB0 / +0xB4 | interrupt enable / flags (write 1 to clear). Bit 1 = end of frame. With the interrupt off the firmware polls the flag |
| +0xC0, +0xC8 | the port to the LCD: see `pixhw.Display`. Used for the panel's set-up commands only; pixels go out by themselves |
| +0xE8, +0xEC | picture width and height (0x81, 0x80) |

The unit's own memory (0x40051000..0x40057FFF, 16-bit words):

| Address | Holds |
|---|---|
| 0x40051000 | bitmap layer: high byte of each line's address, two lines per word |
| 0x40051800 | bitmap layer: low word of each line's address. A line is 128 RGB565 pixels at 0x30000000 + that address |
| 0x40054800 | palettes: 4096 colours (0x2000 bytes, copied each frame from a copy at 0x18010C2C), RGB555, bit 15 = transparent, 16 colours each for the sprites seen so far |
| 0x40056600 | the last 256 colours of the palette memory (colour 0xF00 on, "palette 15" of 256): set-up leaves a 3-3-2 colour table there; the firmware gives bank 15 to images of colour mode 4 (16 bits a pixel) and writes each such picture's own 256 colours there when it turns it into 8 bits (the photos in COOK; see "Cooking") |
| 0x40056800 | 256 sprites, 4 words each: tile, x, y, attributes |
| 0x40057000 | 64 rotate / zoom matrices, 8 words each: a, b, c, d (8.8 fixed point, signed) and two 32-bit offsets. Sprites and matrices are copied together each frame (0xC00 bytes from 0x1801002C); 0x1004EF00 fills a matrix |

A sprite: x and y are measured from the centre of the screen with y up, to the centre of the sprite. Bits 15:13 of the y word give the
height and bits 12:10 the width, as 8 << n; y is 10-bit signed. x is bits 9:0 of word 1 with attribute bit 6 as its sign (the firmware
sets bit 6 exactly when x is negative). The tile's pixels are at `sprite data address + tile * (width * height * depth / 8)`, packed
from the low bits of each byte. Tile 0 is an ordinary tile: the firmware's allocator hands it out like any other (the "H" of the
keyboard and the hand cursor of REALLY SURE? are tile 0).

| Attribute bits | Meaning (set by the firmware's sprite writer at 0x1004EE22) |
|---|---|
| 1:0 | colour depth: 2, 4, 6, 8 bits per pixel |
| 2, 3 | flip x, flip y |
| 5:4 | box of a rotated / zoomed sprite: the sprite's size << (0, 1, 3, 2)[n] (the firmware picks it from how much the matrix enlarges) |
| 6 | sign of x |
| 7 | rotate / zoom: bits 15:10 of the x word choose the matrix. A pixel (X, Y) of the box shows the sprite's pixel ((a X + b Y + offset 1) >> 8, (c X + d Y + offset 2) >> 8); outside the sprite it is transparent. Seen: the language menu's arrow (a 90 degree turn, it points down) and the firmware's own fade overlay (a 16 x 16 sprite zoomed to 128 x 128) |
| 11:8 | palette bank: colours bank x 16 + pixel for 2 and 4 bits (6 assumed the same, never used), **bank x 256 + pixel for 8 bits** ("Cooking") |
| 13:12 | depth 0..3: the object's layer plus a base layer of its list, capped at 3. Every reachable screen gives all its sprites one value (0, or 1 on the screens after the birthday is entered), so which way it orders is not known; sprites are drawn in table order |
| 14 | blend with what is below, at level +0x6C. The firmware sets it when an object's alpha is below 64 |
| 15 | sprite on: the firmware's template always sets it, and the table is cleared to all zeros. Taken as "on" (not proven on the chip) |

Flips on a rotated sprite are applied to the sprite's pixel after the matrix: a guess, no rotated sprite seen is flipped.

The firmware has two fades. The hardware one (+0x74) is driven by a state word at 0x300054F0: mode 1 writes bit 5 set, mode 2 bit 5
clear. A sibling fade channel at 0x300054F8 does the same in software, with a full-screen blended sprite whose colour is 0x0000 in
mode 1 and 0x7FFF in mode 2 (checked by forcing it in a throw-away run); that is where "bit 5 = towards black" comes from. The boot
logo and the screen changes after it use mode 1 (0xB0 -> 0xA0 fade in, then back to 0xB0). Values like 0x24 and 0x30 have bit 7 clear:
the fade is off and the level bits are left over.

## Power: the toy switches itself off

About 25 s after the last button press the firmware saves its state to flash, programs the clock chip to wake it, and cuts its own power
(routine 0x10044A24: it waits for the shutter to be released, raises port 4 bit 10 and keeps toggling it until the power is gone). The
picture is then off. This is normal operation, not an error: an emulator without it just shows the last picture for ever. Power comes
back, and the chip starts from reset with empty RAM, when a button or the shutter is pressed or the clock chip pulls its interrupt pin.
`pixhw.Power`, `pixhw.power_on` and `Pix.power_cycle` model this.

* **Clock chip (PCF8563 behaviour, `pixhw.RtcPCF8563`).** Before the first power-down the firmware set the countdown timer (register 0x0E
  = 0x82, 0x0F = 0x36: 54 s; register 1 = 0x01); later ones used the alarm (registers 9 and 0xA = minute and hour, register 1 = 0x02),
  about 9 minutes ahead in the one run that was watched. The egg hatches after the first wake-up.
* **Clean or not.** Bit 6 of the state word at 0x30001468 (saved with the settings) is set while the toy runs and cleared before a
  power-down. A start that finds it set (the power was lost: batteries out) shows CONTINUE / RESET ALL; a start that finds it clear
  goes back into the game.
* **The toy's own time.** The firmware writes the time the owner sets into the clock chip; the model keeps it as an offset to the
  emulator's clock (`ToyClock`), which `pixhw.frame` advances by one frame per call, also while the toy is off.

## Timing and load

The firmware programs SysTick for 1 ms at 96 MHz, so one emulated instruction counts as one 96 MHz cycle (162 MHz while a
code-reading screen is up, SysTick reprogrammed for 1 ms at it: "The clock switch and the timers' clock", under "Download codes"). The frame rate is 75 Hz
(`FPS` in `pixhw.py` and `pc_core/pix_internal.h`, `PIX_FRAME_TICKS`, the board's `PIX_FRAME_HZ`): measured on 12 November 2026
against the owner's real toy, see "The frame rate" below. Until then it was taken as 60 Hz, a guess, and every frame number, "frames
a second" and per-phase time in this file from before that date was measured at 60 (1.6 million cycles a frame instead of 1.28).
FreeRTOS's idle task spins at 0x6258; the core skips from there to the next tick
(`arm_idle_at`), which is where almost all the time goes (since 13 November not while deleted tasks wait to be freed:
"Download codes", "The heap"):

| Scene (measured 11 November 2026) | CPU busy | Instructions per second of toy time |
|---|---|---|
| start-up and logo, first 4 s | 76% | 73 million |
| "PLEASE WAIT", language menu, clock screen | 8% | 8 million |

This is the number that decides whether the ESP32 can keep up: an interpreter there manages roughly 10 million ARM instructions a second
(an estimate from the other cores, not measured for this one), so the menus are within reach and the loading phases are not without
native replacements for the routines they spend their time in (not profiled yet).

## The camera

The camera is faked from the sensor's side: `pixhw.Capture` sends a picture of our choosing line by line, as the GC0308
would, and the firmware's own drivers do the rest. `hw['capture'].set_picture(img)` takes a PIL image or a picture file of
any size (stretched to 320 x 240); without one it shows `pixhw.test_picture()`, a colour gradient with a white circle and an
arrow. With it the toy leaves "PLEASE WAIT" after set-up and shows the picture with a dashed head-and-shoulders outline over it
(checked 11 November 2026: 30 camera frames a second reach the screen, the right way round, not mirrored).

How a frame travels (from the drivers, checked by running unless marked):

| Step | Where | What |
|---|---|---|
| sensor | I2C 0, 0x21 | set to a 640 x 480 window halved to 320 x 240 (page 1 0x53 = 0x80, 0x54 = 0x22), output Y Cb Y Cr (0x24 = 0xA2) |
| capture | 0x40025000, interrupts 11 and 10 | each line (640 bytes) is stored from +4 on, as rows of JPEG blocks since 13 November ("Download codes"), and raises interrupt 11. Every 8 lines the firmware hands the strip on and points +4 at the other half of a 2 x 0x1400-byte buffer at 0x18000080. The DMA (channel 5, +0x110) counts the frame's 0x25800 bytes; at the end bit 0 of +0x118 drops and interrupt 10 says the frame is done, and the firmware starts it again at once |
| scaler | 0x40026000, interrupts 50 and 51 | started per frame (+0 bit 15). Each 8-line strip is fed in through DMA channel 6 (+0x100; source address in +0x18 / +0x1C) and interrupt 50 says it was taken; the output comes out through channel 7 (+0x110) in 0xC00-byte pieces, 8 lines of 192 x 144, and interrupt 51 says one is there. The firmware drives it from inside the capture interrupt (0x10072E00), with flags at 0x30001364 that interrupts 50 and 51 clear |
| firmware | 0x1004605E | copies the middle 128 x 128 of each piece into one of three RGB565 frames (0x3012FD00, 0x30137D40, 0x3013FD80, 0x8040 bytes apart) that the picture unit's bitmap layer shows |

Interrupts 50 and 51 are shared with the blocks at 0x40027000 and 0x40028000 (their handlers clear flags of all three).
DMA channel addresses (table at 0x1007175C): 0 0x40020000, 1 0x40020010, 2 0x40022100, 3 0x40023110, 4 0x40024100,
5 0x40025110, 6 0x40026100, 7 0x40026110, 8 0x40027100, 9 0x40027110, 10 0x40028100, 11 0x40028110, 12 0x4002B100,
13 0x4002C100.

Guesses in the models:
- that interrupt 11 comes once per line (the driver counts 8 of them per 0x1400-byte strip, which fits 8 lines of 640 bytes);
- the scaler's pixels: nearest-neighbour scaling and BT.601 colour conversion to little-endian RGB565. That the output is
  RGB565 follows from the firmware copying it unchanged into the frames the screen shows; how the real block filters is not known;
- the byte order Y Cb Y Cr: the GC0308 setting says so, but the capture block might reorder (+0 bits 1:0 = 2, not understood);
- the sensor's timing, `CAM_FPS` = 30 and `CAM_LINES` = 250. While the camera runs, `frame()` lets `Capture.run` split the
  CPU time so lines arrive on time; the 60 Hz frame of the picture unit is unchanged.

Taking a photo with the shutter: see the next section.

## Taking a photo

The shutter in the game's camera view (CAMERA > TAKE PHOTO > OUTSIDE or INSIDE), and on screens that show a small camera
icon (the egg alone on the dark screen before hatching is one), takes a picture, JPEG-encodes it and saves it to flash.
Worked out on 12 November 2026 from the drivers and by running them (logs of every access to 0x40026000, 0x40027000 and
0x40028000 around the shutter); modelled in `pixhw.py` (`Panel.read`, `Scaler._mode3`, `JpegEncoder`) and in the C machine
(`pix_hw.c`), the same bit for bit.

What the firmware does after the shutter (camera view; 0x1003BDFA, case 0):
1. The camera picture freezes, a shutter animation plays, the camera is stopped (0x1006C158: with the models this waits its
   3 s, as on leaving the camera view, see "The C machine").
2. **Screenshot** (0x10047B8C): the picture is read back from the LCD panel, not taken from the camera: window columns 2..0x81,
   rows 1..0x80 (0x1004F832), colour mode 0x3A = 0x66 (18-bit), 0x2E (memory read), one dummy read, then 3 reads a pixel
   (R, G, B: 6 bits in bits 7:2) through the display port (0x1006F54C, one byte a transfer: +0xC0 = 3, the byte in +0xC8),
   turned into RGB565 at the buffer the word at 0x18000000 points to (allocated by 0x10047B60). Then 0x3A = 0x05 and the
   window back to 2..0x82. The same routine is called from ten places (other screens' "take a picture of the pet").
3. **Encode with a size limit** (0x10047422, called with the screenshot, 128 x 128 and at most 0x3000 bytes): copies the
   picture, then encodes it at quality 80 (index 5 of the table 10, 20, 30, 50, 70, 80, 90, 95 at 0x1007AD40) and goes up while the
   result fits (90, 95) or down while it does not; the last that fits is kept. None fitting is a fatal error (0x1004479C,
   then an endless loop). Seen: three encodes, 80, 90 and 95, for both pictures on the paths.
4. **Save** (0x10045608): the whole JPEG file (FF D8 .. FF D9, header included) goes to flash slot n at
   **0x6D0000 + 0x3000 n** (seen: the first photo at 0x6D0000, the second at 0x6D3000; the sectors are erased first and the
   rest of a slot is 0), and the settings copies at 0x7FC000 / 0x7FE000 are rewritten. The album shows "025~001": 25 slots
   (0x6D0000..0x724FFF), by the look of it.
5. SAVED!, then PLEASE WAIT while the camera starts again, then the camera view. On the egg screen: SAVED!, back to the egg,
   which hatches as before.

**One encode** (0x1004719A; its state block at 0x30002FC4):

| Step | Where | What |
|---|---|---|
| header | 0x1006F158 | 0x270 bytes at the start of a buffer of w x h x 2 + 0x270: SOI, COM "GPEncoder", DQT 0 and 1 (the quality's tables, zigzag order), SOF0 128 x 128, 3 components, Y 2 x 1 (table 0), Cb and Cr 1 x 1 (table 1), the four standard Huffman tables (T.81 Annex K.3), DRI with interval 0 (no restart markers), SOS (Ss 0, Se 0x3F). The length is kept at 0x30001384 |
| tables | 0x10071560 | +0 bit 11 on, the 128 bytes of the two quantization tables written to +0x10 one by one (the same bytes as the DQTs: Y then chroma, zigzag order), bit 11 off, bit 8 on |
| start | 0x1006E844, 0x1006E548 | input strips: w x 16 bytes each (4:2:2: 8 lines x w x 2), w x h x 2 / (w x 16) = 16 of them (0x300013A8). +0 bits 7:0 = 0x20, +0x18 = 0x3F (more than 0x3F is refused), bit 10 off, bit 13 = 1, bit 12 = 1 (4:2:2; 0 would be 4:2:0 with 16-line strips of w x 24 bytes), bit 15 on, which must read back 1. Interrupts 55, 56 (and 12, whose handler does nothing) cleared and enabled |
| output | 0x1006E66C | channel 9 (+0x110): +0 = 0x306490F0 (just after the header), +4 = 0x8000, +8 = 3. When it is full, interrupt 56; the firmware then gives the next buffer (the callback 0x10047162: address += length) and adds the channel's +4 to the size |
| input | scaler mode 3, then channel 8 (+0x100) | per strip: the callback 0x10047178 copies 0x800 bytes of RGB565 (source + index x 0x800) to 0x18005100 and sets the scaler's busy byte (0x30001364); the scaler's mode 3 feed (0x100723DC) starts channel 6 with it and its output (+0x20 / +0x24 = 0x18005940, channel 7 length 0x800, address 0, control 9); interrupt 51 (the scaler's output done) clears the "wait for the scaler" flag 0x300013A4; the encoder's pump then starts channel 8 at 0x18005940, 0x800 bytes, +8 = 3, and after the 16th sets +0 bit 10 ("last input"). Interrupt 55 says the input is taken: it clears the pump's flag 0x300013B4 and the scaler's busy byte |
| pump | 0x1006E66C, called from the loop 0x100473B4 | not a busy wait: each call gives output or input where the flags 0x300013B5 / 0x300013B4 allow, returns 3 while waiting for the scaler; the loop runs the scaler feed (0x1004FC04) and sleeps a tick (0x1006B472(1)) between calls. It ends when **+4 bit 15** (done) is set: then it adds channel 9's +4 to the output address, searches backwards from there for FF D9 and takes the size from it, plus the header's length. A size of 0 makes the routine encode again |
| stop | 0x1006E448 | needs channel 9 stopped (+8 bit 0 clear), else it returns at once; disables 55, 56, 12, stops channels 8 and 9, clears +0 bit 15 |

The encoder's registers (0x40027000), as the model takes them:

| Register | Meaning |
|---|---|
| +0 | bit 15 on (a rising edge starts a picture: DC predictions, bit buffer and status cleared), bit 12 sampling (1 = 4:2:2; 0 = 4:2:0 is not modelled), bit 11 quantization table port open, bit 10 last input given, bit 8 set after the tables (not looked at), bit 13 and bits 7:0 (= 0x20) not known |
| +4 | bit 15 done (cleared at the start) |
| +0x10 | quantization table port: 128 bytes, Y then Cb / Cr, zigzag order, while +0 bit 11 is set |
| +0x18 | 0x3F, not known (perhaps the spectral end, as in the SOS) |
| +0x100.. | channel 8, input: +0 address, +4 length, +8 bit 0 runs (cleared when all of it is encoded, then interrupt 55) |
| +0x110.. | channel 9, output: +0 address, +4 length, +8 bit 0 runs (cleared when the buffer is full, then interrupt 56; or at the end). **+0x114 reads the bytes written** once the transfer stopped: the firmware needs that for the last, partly filled buffer; how the real block reports it is not known |

What the model computes (pixhw.py, the C machine the same bit for bit; nothing of it is visible to the firmware except the
JPEG data, so any correct baseline coder fits):
- **Scaler mode 3** (+0 bits 13:12 = 3): channel 6's transfer is taken at once (interrupt 50) and read when the output is
  made; channel 7's transfer (the output goes to +0x20 / +0x24, its own +0x110 is 0) is made once there is input: lines of
  +0x28 (128) pixels of RGB565 become Y Cb Cr 4:2:2 in the encoder's MCU order: per 8-line band and per 16 x 8 piece, 64 Y
  (left 8 x 8), 64 Y (right), 64 Cb, 64 Cr, then channel 7 stops and interrupt 51. RGB565 widens to 8 bits by repeating the
  top bits; Y = (77 R + 150 G + 29 B + 128) >> 8; Cb and Cr from the sum of two neighbouring pixels: (-43 R - 85 G + 128 B
  + 256) >> 9 and (128 R - 107 G - 21 B + 256) >> 9, plus 128, at most 255. The layout between the two blocks is the
  model's choice: the firmware never reads it.
- **Encoder**: an MCU (256 bytes) at a time, as long as channel 9 has room: samples less 128, the IJG "islow" integer DCT
  (jfdctint.c), quantization as IJG does it (x / (8 q), rounded half away from 0; the C machine divides through
  reciprocals, checked equal for every value and divisor), DC difference and the AC zero runs coded with the standard
  tables, a 0 after every FF byte. Coefficients are clamped to +-1023 (AC) and DC differences to +-2047 so a bad table cannot
  make a code the tables lack. When the last input is encoded: the bits padded with 1s, FF D9, done.
- **Timing**: all of it happens in the register write that makes it possible (channel 8 or 9 start, bit 10), as the
  capture and scaler models do; one strip a tick follows from the firmware's own pacing, so a picture takes about 16 ticks
  per encode, three encodes per photo.
- **The panel read back** (`Panel.read`): after 0x2E the first byte is a dummy, then R G B per pixel through the window;
  pixel (x, y) of the picture unit's picture is at column 2 + x, row 1 + y; a row is the picture as it is when the read
  reaches it (`ppu.render` / `ppu_row565`), its RGB565 widened to 6 bits by repeating the top bit of red and blue. The
  panel's own memory is not kept (on the real panel it holds the last frame the picture unit sent). The colour mode is not
  looked at: the firmware reads only in 18-bit mode.

Checked: the firmware's saved files decode with PIL to the picture the camera showed (the test picture, 7637 bytes at
quality 95; the egg screen, 1989 bytes); `ccheck.py --path photo` (both photos, with saves and loads during the screenshot
and between encodes) the same in both machines; a direct test of scaler mode 3 and the encoder, C against Python, on 77
pictures, tables and output buffer sizes (black, white, noise, a checkerboard, the test picture; quantizers of 1 and 255;
output buffers of 37 bytes, so interrupt 56 comes hundreds of times): every byte, interrupt and register the same.
Cost in the C machine (RV32IM, -O2, counted in Unicorn): the test picture at quality 95 1.82 million instructions an
encode (3550 an 8 x 8 block: about 1640 the DCT, the rest quantization and Huffman coding), scaler mode 3 0.75 million
(46 a pixel); 1/16 of that in each tick. Not measured on the board.

### The album: the JPEG decoder (13 November)

CAMERA > ALBUM and PHONE > SOCIAL show the saved photos through the JPEG **decoder at 0x40028000** and the scaler in
mode 2. Before 13 November nothing modelled the decoder, and the toy waited for it for ever on the page with the "025~001"
badge (no button worked). Now both machines model it (`pixhw.JpegDecoder`, `Scaler._plain`; `jd_*` and `sc_plain` in
`pix_hw.c`), the same bit for bit. Worked out from the driver (0x1006DC88..0x1006E440) and by running it.

How the firmware decodes a photo (0x10047648; its state block at 0x30002FC4):
- It parses the file's header itself (0x1006E914: width +0x14, height +0x18, sampling +0x25, the tables at +0x1C) and
  gives the decoder only the quantization tables and the entropy-coded data. **It never tells the decoder the picture's
  size**: it counts strips itself (0x30001394 = height / 8 for 4:2:2) through the scaler's interrupt 51.
- Tables (0x10071530): +0 bit 11 on, 128 bytes to +0x10 (Y then chroma, zigzag order, as in the DQTs), bit 11 off.
- Start (0x1006DE98): +0 bit 10 off, bit 12 = sampling (1 = 4:2:2), bits 7:0 = 0x20, +0x14 bits 5:4 from the state
  block, bit 15 on; channel 10's +8 bits 24:16 = 1; interrupts 13, 14, 50, 51 enabled.
- Input, channel 10 (+0x100 address, +0x104 0x400, +0x108 = 0x10003): the callback 0x100475A4 sets 0x30001389 and copies
  the next 0x400 bytes of the scan (from the SOS on) to the buffer at 0x30138100 (seen); it goes on past FF D9 into
  whatever follows in flash, until the decoder says done. Interrupt 13 clears 0x30001389 and 0x300013A0; the pump
  (0x1006DFEC) then gives the next piece at once, in the same call.
- Output, channel 11 (+0x110, +0x114 = width x 16, +0x118 = 3): one strip, 8 lines of Y Cb Cr 4:2:2 (in MCU order since 13 November, "Download codes"). Interrupt 14 (with the
  decoder linked to the scaler, 0x30002FC4 + 0x146 bit 0) starts the scaler's input from the strip (0x1006C734 ->
  0x1006C2A8: source in +0x18 / +0x1C, channel 6); the scaler's interrupt 50 then starts channel 11 again (0x1006E420)
  **unless +4 bit 15 (done) is set**. The pump starts the scaler's output (channel 7, 0x800 bytes to 0x18000080 and on)
  after each interrupt 51 and counts the strips; when the count reaches the header's, it stops the decoder (0x1006DD4C:
  channels 10 and 11 off, +0 bit 15 off, then waits up to 2^24 polls for bit 15 to read 0) and the scaler, and copies
  the picture. +4 bit 0 (error) makes the pump return -1.
- So the decoder must find the end itself, produce exactly one strip per MCU row, and have "done" set when it signals the
  last strip, or interrupt 50 starts channel 11 once more.

The model (`pixhw.JpegDecoder`):

| Register | Meaning |
|---|---|
| +0 | bit 15 on (a rising edge starts a picture: predictions, input buffer, +4 cleared), bit 12 sampling (1 = 4:2:2; 0 = 4:2:0 is not modelled and sets +4 bit 0), bit 11 table port open, bits 7:0, bit 10 not looked at |
| +4 | bit 15 done, bit 0 error |
| +0x10 | quantization table port: 128 bytes while +0 bit 11 is set |
| +0x14 | bits 5:4 written by the start routine; not looked at |
| +0x100.. | channel 10, input: taken (bit 0 cleared, interrupt 13) as soon as the decoder's 4 KB input buffer has room for it; the bit position and unread bytes carry over from one piece to the next |
| +0x110.. | channel 11, output: one MCU row of 16 x 8 MCUs; the width is +0x114 / 16. Written when the input holds the whole row and shows what follows it; then bit 0 cleared, interrupt 14 |

- Decoding: baseline Huffman with the standard tables (T.81 Annex K.3, the encoder's; the firmware gives the block no
  Huffman tables), bit by bit (T.81 F.2.2.3); FF 00 is FF; the DC prediction is kept within -32768..32767; an invalid code
  (16 bits matching nothing) is symbol 0; RSTn between MCUs resets the predictions. A row followed by a marker other than
  RSTn (normally FF D9, after the padding bits) is the last: +4 bit 15 is set before its interrupt 14. Data that runs
  into a marker inside an MCU: that MCU and the rest of the row are grey (128) and the row is the last.
- Dequantization: coefficient times the table entry (zigzag), no clamp. Inverse DCT: the IJG "islow" integer IDCT
  (jidctint.c, 13-bit constants): columns first, each output (x + 2^10) >> 11 (2 extra bits kept), then rows, (x + 2^17)
  >> 18, plus 128, clamped to 0..255. Shifts round down (arithmetic). Python computes with its integers, the C machine in
  64 bits (inputs are at most 32767 x 255, so nothing overflows); `idct_islow` / `idct_1d` are written once each, the same
  steps in the same order.
- Output: per 16 x 8 MCU its four blocks (Y left, Y right, Cb, Cr, 64 bytes each) at strip + 256 x MCU, the order the
  scaler reads (until 13 November: 8 lines of 8 pixel pairs Y0 Cb Y1 Cr; "Download codes"); chroma is not interpolated
  (4:2:2 has one Cb and one Cr per pair).
- Timing: all of it happens in the register write that makes it possible (start, a channel start), as with the encoder;
  a picture is decoded within a tick or two, the firmware shows it strip by strip as the scaler's output comes.

**Scaler mode 2 without scaling** (`Scaler._plain`): the driver's set-up (0x1006C370) clears +0 bit 6 and sets bits 6, 5
and 4 only when it scales (+0x18 of its request, the camera's 320 x 240 -> 192 x 144); it never clears bits 7, 5, 4.
So the album runs with +0 = 0xE100 after a power-up but 0xE1B0 after the camera (stale bits and stale +0x2C..+0x5C):
**bit 6 is the scale switch**. With bit 6 clear (mode 2): channel 6's transfer is copied in at once and taken (interrupt
50; the decoder writes its next strip into the same buffer right after), channel 7's transfer takes as many input bytes
as it writes, oldest first, once they are there: Y Cb Y Cr to RGB565 pixel for pixel with the camera's colour
conversion (float32 in numpy, the integer emulation in C), then stops and raises interrupt 51. At most 153600 bytes of
input wait. With bit 6 set (the camera) nothing changed; mode 3 neither.

**What the album and SOCIAL do now** (checked on the C machine from a grown pet with three photos, and on ccheck's
photo path in both machines):
- CAMERA > ALBUM: the badge page ("025~001", the 25 slots), B: the newest photo full screen with "3/ 3" and arrows;
  A goes to the older ones (each is decoded when shown); B on a photo: EDIT / UPLOAD / DELETE (UPLOAD greyed for the
  egg-screen picture and for every photo while the pet is a baby). EDIT > FILTERS changes the picture (a grey filter
  seen), DONE asks KEEP EDITING?. C goes back: photo, badge page, CAMERA's list, the menu, the room.
- PHONE > SOCIAL (not offered to a baby: B does nothing on PHONE): the pet on its phone, the badge page, B: the newest
  photo, B: the photo darkened in a frame, B: the frame on white, then **CAPTION THIS!** with 8 green cells: B opens a
  row of letters (A scrolls it, B picks one, C closes the row; C on the cells goes back to the framed photo and the
  album). How a caption is confirmed was not found: left a few seconds the screen goes back to the room by itself
  (with a write of the settings at flash 0x7FF000), as it does after letters were picked. Nothing unmodelled is touched
  on the way (the hardware log shows only the clock chip, the flash controller, the buttons, the watchdog and the display).
  UPLOAD in the album's menu leads to the same framed photo and CAPTION THIS!.
- Not looked at: DELETE, EDIT > STICKERS, EDIT > DONE's saving (it may encode again), the E-SHOP and FOOD entries of
  PHONE.

**State.** The decoder's state is in `PixState` (`JpegDec jdec`: the tables, the 4 KB input buffer, the bit position,
the predictions, the channels; 4304 bytes on the PC) and the scaler's waiting input in its existing buffer; the layout
number is now 4 (`pix_state.c`), so a state saved by an earlier build is refused (`pix_state_load` -3) instead of misread.
`pix_stat(PIX_STAT_DECODES)` and `PIX_STAT_DECODE_STRIPS` (22, 23) count pictures and strips since power-up;
`ccheck.py` compares them with the reference's at every checkpoint.

**Checked** (13 November): see "The comparison" for ccheck's photo path, which now goes on through the album and SOCIAL.
`agent_jpeg/t_dec.py` (scratch): pictures encoded by the encoder model (the test card, noise, black, white, red, grey, a
checkerboard, a gradient, 64 x 32, 256 x 48, 16 x 8) at qualities 80, 90, 95 and with tables of all 1 and all 255,
decoded by both decoders driven as the firmware drives them (0x400-byte pieces and 37-byte pieces, random bytes, zeros
or FF after the data): 311 cases (165 whole pictures, 146 with damaged data: cut short, bytes
changed, random bytes, RSTn inserted), C and Python the same in every strip byte, interrupt count and register; the luma
of all 55 pictures decoded from 0x400-byte pieces equal to PIL's (libjpeg, islow) decode of the same file with the
firmware's header. Largest difference from the original picture (8-bit RGB after RGB565): flat colours 0 (8 with the
all-255 table), the gradient 8, the test card 40 at quality 80 and 90, 32 at 95; noise up to 216, which is 4:2:2's
halved chroma (the encoder's loss, the same in any decoder).

## Sound

The Pix has no sampled sound. It plays melodies of square-wave notes, one note at a time, on **PWM channel 1 of timer 6**
(0x40006000), which drives the speaker. There is no sound DMA, no sound interrupt and no I2S block in use; the flash data at
0x200000 plays no part. Checked by running unless marked.

| Part | Where | What |
|---|---|---|
| melody table | 0x1007CBD8 | 58 pointers to melodies (numbers 0..57, the ones the TEST SOUND screen counts with "MDY %03d"). A melody is a list of 3 halfwords per note: length in ticks, period in µs (0 = rest), duty in % (always 10); length 0 ends it |
| start | 0x10047E18 (r0 = number) | sets the player's pointer (0x3000310C), note index (+4) and tick count (+6); sets channel 1 of timer 6 to PWM if bit 0 of the halfword at 0x30003114 is set, to off (mode 4) if not |
| note player | 0x10047DBA | called every 9 ms by a FreeRTOS software timer (created at 0xC00 with period 9, callback 0xBC2). Counts the tick count down; at 0 it starts the next note and loads the tick count with its length, so a note lasts (length + 1) x 9 ms. A rest switches the channel off (0x10070734). At the end of the list it stops (0x10047D9E). Does nothing until the halfword at 0x30001248 is 1 |
| timer driver | 0x1004FB5C -> 0x1007065C, start 0x100712B0, channel off 0x10070734 | settings per timer in 32-byte blocks at 0x3000E838 + 32 n: +0 the timer's clock in Hz (from 0x1006B4E0: the CPU clock), +4 period in µs, then per channel (+0xC, +0x12, +0x18) a halfword "interrupt on match", the duty, a mode byte (4 = off). Read from code |
| busy | 0x10047E42 | returns 1 when no melody plays. The clock switch (0x10047CF8; 96 <-> 162 MHz, a request for 48 is raised to 96: "The clock switch and the timers' clock") waits for this, stops the player, reprograms timer 3, and only then sets 0x30001248 = 1 (0x10047D8C), so sound works only from the first clock switch on (read from code; the start-up melody begins 0.73 s after reset) |
| sound on / off | settings word 0x30001468 bit 1 (0 = on) | 0x10000A10 (read from code) copies it, inverted, into bit 0 of 0x30003114 (0x10047E52). Clearing that bit in a run made the button beeps silent while the player still stepped through them |

How a note is put on the timer (writes seen while running, 96 MHz): +0 = 0, match registers cleared, +0 = 2 (reset), +8 = 0
(prescale), +0x14 = 0x600 (match 3: interrupt and reset the count), +0x24 = clock in MHz x period in µs (match 3: the period, e.g.
0x23880 for 1516 µs), +0x1C = period x (100 - duty) / 100 (match 1: where channel 1 switches), +0x34 = 0x200002 (channel 1 on,
bits 1 and 21), +0x3C = 0x1F (probably clears the timer's flags), +0 = 1 (run). A rest or the end writes +0x34 = 0. Timer 6's
interrupt (44) is not enabled and its vector is the default endless loop, so the match-3 interrupt flag is never serviced. The
pin is taken to be high from match 1 to the period's end, the part the firmware calls the duty: **a guess**; the other polarity
gives the same sound. The timer counts at the CPU clock with prescale 0, so pitches are exact: 955 µs = 1047.1 Hz (C6), 2272 µs =
440.1 Hz (A4). Notes in the table span 284 to 7644 µs (3.5 kHz to 131 Hz).

The interrupts whose source was not known are not sound either (read from code): 12, 13, 14, 55 and 56 only clear flags that the
drivers of the blocks at 0x40027000 / 0x40028000 wait on (0x30001389, 0x300013A0/A1, 0x300013B4/B5; 55 also the scaler's
0x30001364), interrupt 3 sets bits 7:6 of 0x45000300, and 63 (0x432A) applies a change of the clock setting at 0x18000014. The
timers' interrupts (38..45) all go to the default endless loop at 0x71CA.

Timer 3 is not sound: it runs a 1 kHz PWM on its channel 1 whose duty comes from a 7-entry table at 0x1007A6A0 (15, 30, 45, 55,
65, 80, 95 %) indexed by settings bits 4:2 (0x10043FFC). Probably the backlight (**a guess**).

`pixhw.Speaker` (`hw['audio']`) sits in front of timer 6's page and passes every access on to the `Timer`, so the rest of the
machine runs exactly as before (checked: RAM after a scripted run is identical with and without it, with the clock held still).
It notes when the period, match 1, the run bit or the channel's enable change, with the CPU cycle. `hw['audio'].take()` returns
the samples since the last call, signed 16-bit mono at 48 kHz: each is the pin's average level over the sample (worked out
exactly from the period, not by sampling the pin, so high notes do not alias badly), minus the note's mean level (a speaker
passes no DC), times 16000; 0 while the channel is off. With nothing playing it only fills zeros. For C: per sample, the time
the pin was high in [t, t + 2000 cycles) is a difference of n x (period - match) + max(0, r - match), n and r being the
quotient and remainder of the time since the note's start by the period.

`sound_test.py out.wav [steps]` runs a fresh toy through `walk.py`-style steps and writes what it played (frames while switched
off count as silence), the seconds of sound, and the frame and number of each melody started.

What plays where (fresh toy, the steps of `tocam.py`, the photo, the eggs, two power cycles; frame numbers from the start):

| Melody | Length | Heard |
|---|---|---|
| 47 | 2.97 s, 12 notes | the logo at start-up (frame 44). Not after a wake-up |
| 0 | 54 ms: one 36 ms beep, 660 Hz | moving a cursor (button A): language, letters, YES / NO |
| 1 | 216 ms, four rising notes | choosing (button B) |
| 54 | 189 ms | the camera's shutter |
| 16, 35, 38, 28 | 0.38, 1.26, 1.54, 0.35 s | choosing an egg: eggs circling, the rainbow cloud, the egg chosen |
| 8, 15, 27 | 0.2, 0.43, 0.58 s | the egg's trip: the UFO, its beam, the planet |
| 46, 8, 4, 13 | 0.68, 0.2, 1.63, 1.0 s | hatching after the first wake-up: the egg alone on a dark screen, the egg in the room, the flash, the baby appears |
| 3 | 1.39 s | the baby calls for attention |

Melodies 49..53 are songs of 7 to 11 s (probably the dance / DJ games); 57 is a single 440 Hz note of 1.1 s. Each melody was
also played through the firmware's own player by setting its pointer: every one took (sum of lengths + number of notes) x 9 ms.
A recorded note of 1047 Hz has the harmonics of a 10% square wave (2nd 0.95, 5th 0.63, 10th near 0, as expected).

Not known: the speaker's circuit (piezo or a small speaker, any filtering or amplifier enable pin), how loud the real toy is,
and what PWM pins 20 + n in +0x34 mean beyond being set with the channel. Nobody has listened to the real toy next to this.

## The C machine

`pc_core/` also holds the whole Pix in C, for the ESP32 board: the ARM core, every model of `pixhw.py` and the renderer of `ppu.py`,
with the same behaviour, and the sound of `pixhw.Speaker`. Plain C99, no OS calls, no floating point, no allocation: memory comes
from the host.

    python -m ziglang cc -O2 -shared -target x86_64-windows-gnu -o pixc_win.dll pix_cpu.c pix_machine.c pix_hw.c pix_ppu.c pix_audio.c pix_state.c pix_pchost.c

The measuring build replaces `pix_cpu.c` with `pix_cpu_prof.c` (`ARM_PROFILE`: counts every instruction by address and every data
access by area; `arm_prof()`); it is never part of `pixc_win.dll` or the board.

| File | Holds |
|---|---|
| `pix_machine.h` | the host interface |
| `pix_machine.c` | memory map, power-up, the frame (`pixhw.frame`), the interface |
| `pix_hw.c` | the hardware blocks and the clock and camera chips (`pixhw.py`, and the register routing of `pixpc.py`) |
| `pix_ppu.c` | the picture (`ppu.py`), a line at a time |
| `pix_audio.c` | the sound (`pixhw.Speaker`) |
| `pix_state.c` | saving and loading the machine's state |
| `pix_cpu.c`, `arm_mem.h` | `arm_core.c` built with `ARM_PAGED_MEM`: its memory in 4 KB pages that the machine hands out. Without that define `arm_core.c` is what `pix_win.dll` is built from, unchanged in behaviour |
| `pix_pchost.c` | a host for the PC (not part of the core): the flash is an 8 MB buffer, RAM pages come from `malloc` |
| `../pixc.py`, `../ccheck.py` | the C machine from Python; the comparison with the Python machine |

The host (`PixHost`) gives the flash a 4 KB page at a time (`flash_page(n)`: a writable pointer that stays good until the host
calls `pix_flash_forget(n)`), RAM pages filled with zeros, the sample rate it wants (`audio_rate`, 48000 when 0) and a 64 KB buffer
for the program RAM (the machine fills it from flash 0x1000 at every power-up). Then: `pix_frame()` 60 times a second;
`pix_buttons()` (A, B, C, shutter); `pix_picture565()` or `pix_picture888()`; `pix_audio(out, max)` (the samples up to now);
`pix_power()` (0 while the toy has switched itself off; it wakes by itself on a button or the clock chip); `pix_set_camera()`
(320 x 240 Y Cb Y Cr, the bytes the sensor sends); `pix_flash_dirty()` / `pix_flash_clean()` for the pages the toy erased or wrote;
`pix_rtc_get()` / `pix_rtc_set()` to keep the clock chip across runs; `pix_stat()` for counts; `pix_wake_frames()` (while it is
off: the frames until the clock chip switches it on, or -1); `pix_state_size()`, `pix_state_save()`, `pix_state_load()`.

* **State save and load.** Between two frames the whole machine goes out as a stream through the host's `write(ctx, data, n)`:
  a header (magic `PXS1`, a layout number made from the struct sizes, the ROM's CRC-32 over flash 0x1000..0x20FFF, the sample rate,
  the number of RAM pages), the ARM core's state, `PixState` (every hardware block, the sound queue, the camera, the clock chip,
  the power state, the clock), the 64 KB program RAM buffer, then address and contents of every RAM page that is not all zeros
  (program RAM above 64 KB included), and a
  CRC-32 of the lot. 1.5 MB just after start-up, 2.3 to 2.6 MB later. The flash is not in it, nor which flash pages are dirty:
  the host writes those back first; the core does not need that, but the state is only right with the flash as it was saved.
  `pix_state_load()` after `pix_init()` refuses another layout, ROM or a non-state with nothing changed (negative results); a stream
  that breaks after that (cut short, a changed byte: the CRC) leaves a machine to throw away (positive results). Pointers in
  `PixState` (host pages, the program RAM buffer, the camera picture) and the host's settings are never taken from the stream. The
  host's sample rate may differ from the saved one.
  `ccheck.py --reload 100,1000,2400,12150,30000` saves the C machine at those frames (during the start-up melody, in set-up, in the
  camera view with frames coming in, in a hatching melody, switched off waiting for the alarm), throws it away, starts a fresh copy
  of the DLL and loads it: everything still matches the uninterrupted Python machine (1879 of 1879 pictures, 0 of 44160274 samples
  differ). Across two processes (save in one, load in a new one at 2400 and 12150): the next 3000 frames' pictures and sound the same.
* **Building it for the board.** Compile `pix_cpu.c pix_machine.c pix_hw.c pix_ppu.c pix_audio.c pix_state.c` (not
  `pix_pchost.c`, not `arm_core.c` on its own: `pix_cpu.c` includes it with `ARM_PAGED_MEM` and `ARM_NO_DEBUG`) with
  `-DPIX_STATE_PTR`, and give `PixHost.state` `pix_state_bytes()` bytes (309552 on a 32-bit target, 326392 on the PC, since the
  photo models on 12 November: the encoder's state is 2256 bytes of it, mostly a 2 KB output queue; the JPEG decoder
added 4304 on 13 November, its 4 KB input buffer most of it, and the state layout number went from 3 to 4) aligned to 8,
  in PSRAM. What stays global: the ARM core's `cpu` (784 bytes with the idle counters), its page cache (256 entries of 12 bytes on
  a 32-bit target, 3 KB) and a few words; the page of zeros and the page of BKPT it reads through are constants (flash). `ARM_NO_DEBUG`
  drops the instruction trace (16 KB, a store per instruction) and the breakpoint check; `-DPIX_ARM_DEBUG` keeps them in a machine
  build, and the plain `arm_core.c` build (`pix_win.dll`) always has them. On the PC the difference does not show (start-up 154
  and 167, menus 1042 and 1077 frames a second without and with, within the PC's own variation); on the board it saves the 16 KB.
  The write watch costs nothing when unused (it only decides which pages the cache lets be written directly). `PixHost.ram_page_at(ctx, addr)` tells the host which
  address a RAM page is for (fast RAM at 0x18000000: 23 to 35 pages in all play seen, 8 to 24% of data accesses; the 8 MB RAM:
  53 to 80%), so it can put the fast RAM in internal RAM; the 8 MB RAM's pages carry most accesses but are too many for it.
* **Wake-up.** `pix_wake_frames()` follows the clock chip's countdown and alarm as `pix_frame()` checks them (the countdown when its
  time is reached, the alarm at the first frame of a matching minute, searching 32 days ahead). On the path's three power-offs
  (frames 8670, 14273, 49608) it said 1741, 33430 and 30495 frames, and the toy came on at 10411, 47703 and 80103, as said; asked
  again at every frame while off (65663 times) it always pointed at the same frame.
* **The renderer (11 November).** `pix_ppu.c` makes the picture a line at a time straight into RGB565 when nothing blends and
  there is no fade (the palette turned into RGB565 once a picture, rows of 2, 4 and 8 bits a pixel read through one pointer per
  sprite row); otherwise in 8-bit RGB as `ppu.py` and cut to RGB565 at the end. `ccheck.py` now also compares `pix_picture565()`
  with the reference's picture cut to RGB565 at every checkpoint: 0 differ on the full path (1879), the care path (744) and both
  blind plays' presses (13046 and 13962 checkpoints over 1.24 and 1.30 million frames). RISC-V (RV32IM, -O2) instructions for one
  RGB565 picture, counted in Unicorn from snapshots of the C machine: room with the pet 552000 (the line-at-a-time renderer before
  it: 3136000), camera view 520000 (2666000), clock screen 743000 (4125000). Where it goes: `ppu_picture` 95% (the line loops,
  `pixel`, `u16at` and the palette are inlined into it), `armmem_lookup` 2%, `pic_note` 1.6%, then `span`, `row_ptr`, `decode`,
  `mem_mapped` under 1% each: those are the functions for IRAM. Static data: the RGB565 palette (2 KB), the copy of the picture
  unit's memory for the skip test (28 KB), the page notes (276 bytes).
* **Blends and fades the fast way (12 November).** Every picture now takes the row loops. Lines no blending sprite covers are
  made in RGB565, also under a fade (palette, background and bitmap go through tables of the faded, widened value cut to 5 / 6
  bits); only the lines a blending sprite covers (and every line of `pix_picture888()`) are made in 8-bit RGB, one 0x00RRGGBB
  word a pixel, with the palette widened once a picture (`pal888`, 2 KB, beside `pal565`). The blend `(t * l + o * (16 - l)) // 16`
  and the fade are done on two channels at once (red and blue in one word, green in another: no sum passes 12 bits) and were
  checked exhaustively against the per-channel formula (all levels, all value pairs, every channel). Exact shortcuts: a blending
  sprite at level 0 is left out, at level 16 it is a plain sprite; a complete fade (level 16) is the fade colour; a sprite that
  covers a line's whole width and whose palette bank has no clear colour hides the background, the bitmap and the sprites before
  it on that line; a bitmap line hides the background. Rows of 2 and 4 bits a pixel are read a byte at a time (a zero byte is
  skipped when colour 0 is clear); rotated / zoomed sprites step the matrix across the row in 32 bits (int64 per pixel only when
  a row's ends do not fit). On the paths, frames with a visible blending sprite: full 3549 of 14436 frames on (egg choice 1017
  frames, the room after the alarm 1862, transitions), care 1758 of 20538, photo 1764 of 18630; fades 90, 144 and 76. A direct
  test ran the C machine over the three paths and compared the new renderer's 565 and 888 pictures (and every `ppu_row565` row
  for one frame in eight) with the old one's from the same state at every 6th frame and every blend or fade frame: 15059 frames,
  0 pixels differ; `ccheck.py` full, care and photo paths with their reloads: everything the same. RV32 instructions for one
  RGB565 picture, before / after: room 557000 / 375000, room with two blending 128 x 64 sprites (frame 48000) 5738000 / 896000,
  egg choice (full-screen blend, frame 4000) 7587000 / 919000, the same with eight zoomed eggs (4583) 14270000 / 810000, PLEASE
  WAIT over the bitmap with 12 blending sprites (2283) 5333000 / 989000, logo fading in (35) 1762000 / 522000, a fade over the
  menu (6315) 4792000 / 451000, blend and fade together (6330) 5110000 / 889000, a complete fade 4792000 / 50000, clock screen
  748000 / 519000, camera view 524000 / 335000. Full-screen blends stay near 0.9 to 1 million: every pixel needs its blend
  (about 20 instructions; neighbouring identical pairs are reused) and the cut to RGB565. For IRAM besides the functions above:
  `row565`, `row888`, `rowmix`, `aff565`, `aff888`, `affmix`, `aff_row565`, `aff_row888`, `aff_fast`, `row_generic`, `setup`,
  `make_pal888`; on the stack `ppu_picture` needs about 1.3 KB (the 512-byte line, the 440-byte set-up, a 256-byte index row; counted
  from the source, not measured).
* **Skipping pictures, exactly.** `pix_picture_same()` says whether the picture now is exactly the one last made, so the host can
  keep it. Making a picture notes the RAM pages it reads (`ARMMEM_RAM_NOTE` in `arm_mem.h`: the core sends the first write into
  such a page the slow way and tells the machine, `armmem_noted`); a write into one of them, a new page among them, any flash
  write, a power change, a state load or a change of the six display registers the picture uses makes it stale. The picture
  unit's own memory is rewritten by the firmware every frame, mostly unchanged, so a write there only means "compare": a copy
  taken with the picture is compared (28 KB) when `pix_picture_same()` is asked. Checked two ways: `ccheck.py` keeps the picture
  a host would hold (a new one only when it says 0) and compares it with the reference at every checkpoint (0 wrong on the full
  and care paths); and over both blind plays' presses a new picture was made every frame and compared with the one before
  whenever it said 1: 0 wrong in 2.5 million frames. It said 1 for 94% of the frames the toy was on (a new picture 12294 and
  13269 times in 207677 and 238674 frames on; 4743 and 4453 of those new ones were in fact the same). On the full path a host
  makes 3715 pictures in 55202 frames instead of one a frame.
* **Leaving and re-entering the camera view (11 November).** Leaving it (C) calls the scaler's stop routine (0x1006C158), which
  waits up to 2^24 polls for the scaler's output channel (+0x118 bit 0). The camera stops mid-frame, so the model's last output
  transfer waits for input that never comes: the stop gives up after about 3 s of toy time without stopping the scaler, and the
  next entry waited for ever at 0x1006DCB8 for that channel. Now dropping bit 6 of the scaler's +0 (the driver's set-up does it
  just before that wait) ends a waiting output transfer, in `pixhw.Scaler` and in the C machine. Whether the real block does the
  same, or finishes the transfer at the stop so the 3 s wait does not happen, is not known. The 3 s wait costs 268 million
  instructions; a native (0x1006C16E, below) does its rounds at once. `ccheck.py --path care` now ends with CAMERA > TAKE PHOTO >
  OUTSIDE, out with C, in again, back to the room: the same in both machines. The shutter in the camera view and on the dark
  egg screen start the JPEG encoder (0x40027000) with the scaler in mode 3 and wait for its "done" with no way to give up;
  modelled since 12 November ("Taking a photo"). The shutter also stops the camera, so the 3 s wait comes there too.
* **Statics outside `PixState`** (an RV32 build, `-DPIX_STATE_PTR`, -O2): writable 9.7 KB: the page cache `tlb` 3072, `pal565`
  2048 (16384 since 13 November, and `pal888` the same: "Cooking"), `cpu` 1072 (registers, idle snapshots), the core's merged globals 1416, `icache` 512, the machine's globals 348,
  `note_bits` 276, `natives` 256, `counts` 176, the native counts 3 x 128, `nat_log` 16 entries (192), and words; read-only 12.6
  KB: `zeros`, `zero_page`, `bkpt_page` (4096 each) and small tables. The skip test's 28 KB copy is in `PixState` (`pic_ppu`;
  it goes out with a state save, unused on load). The natives' write log holds only single words now (at most 8 a call): a copy
  native records source, destination and count, and its stores read the source as they are applied.

* **The Fridge (11 November).** FEED > FRIDGE stopped both machines with an access to 0x00026706 (pc 0x2B30). The Fridge's
  list (made by 0x1000BBA0 from UI layout records, read by 0x10044AFE) draws layout element 0x48 of layout bank 0, whose image is
  0x7000: image bank 7, picture 0. Image banks are registered by 0x24B4 when a resource is loaded into the slot of the same number
  (0x1000ADFC); slot 7 (resource 0x13) is loaded only by the DOWNLOAD, GIFT and SHOP scenes (PSID_ 0x2806, 0x2804, 0x2503), so on a
  toy that has not been there bank 7 is empty, and the image lookup (0x24EA, 0x257C) reads its "entry" from address 0 and then a
  frame from 0x26700. That is the firmware's own doing, not a model's: the 0xFF / 0x00 state of the dump's empty flash makes no
  difference, and nothing else reads or writes 0x10000..0x3FFFF on any path checked. The real toy survives it, so its program RAM
  must reach that far; it is now 256 KB in both machines (`pixpc.py` maps 0x40000 at 0, the C machine keeps 0x10000..0x3FFFF as
  sparse pages that read 0). With zeros there the stray element draws nothing and the Fridge shows MILK; what the chip really has
  there is not known, so on the real toy that element could show something. `ccheck.py --path care` (FEED > FRIDGE > milk, STATUS,
  PARTY, BATHROOM > TOILET, after the full path's set-up and hatching) compares both machines over it: 744 of 744 pictures, sound,
  state and flash the same, with a save and load in the middle.
* **The code at 0x10000000** is read from flash pages 0x11..0x110 as it runs, read only (a host that drops flash pages should keep
  those). The firmware's set-up points the flash cache at 0x30700000 (0x4002F004) and copies flash 0x11000..0x110FFF there, so on
  the chip the window shows the whole megabyte of flash; `pixpc.py` maps only 0x11000..0xBFFFF, writable, with zeros after it. Nothing
  tells them apart on the checked path: no literal or branch in the code points past the code's end (0x10084774; the five values
  above it in the disassembly are data decoded as instructions), and with every window page from 0x10085000 on made not memory,
  and the window read only, the whole path runs without a stop (so nothing reads, runs or writes there). For the Python machine to
  match in every case, `Pix.power_cycle` would map `self.rom[MAIN_OFF:MAIN_OFF + 0x100000]` at `MAIN_ADDR` with `writable=0`
  (the C machine reads the flash as it is, the Python copy is taken at power-up; the same unless the toy writes flash 0x11000..0x110FFF,
  which it does not).
* **RAM is sparse.** A page of the fast RAM, the small RAM or the 8 MB RAM exists only once the program writes something other than
  0 into it; until then it reads 0. On the path below at most 566 pages (2.2 MB) existed: 29 of fast RAM, 281 of the low 7 MB of RAM
  and 256 at 0x30700000, the flash cache's copy described above (byte for byte the flash; this machine does not run from it).
  `pix_drop_cache_ram(1)` does not keep it (at most 310 pages, 1.2 MB, on the same path); `ccheck.py --drop-cache-ram` gives the
  same result with it, so nothing on that path reads it back, but that is not proof that nothing ever does.
* **Hardware accesses of any size.** An access gets exactly the bytes it covers, also across two words: a byte read at 0x45000301
  sees the shutter as bit 7, a byte write that sets bit 10 of port 4 switches the power off. (`pixpc.py` reads a word and shifts
  it: its buttons and shutter gave narrow reads the whole word, only a write to exactly 0x4001C000 reached the power switch, and an
  access across two words lost its upper part.) The firmware on the checked path reads the buttons as words (14178 times), the
  shutter as halfwords at 0x45000300 (23936; the upper half of that word is 0, so both give the same) and 3 times as a word, and
  reads and writes port 4 as words (39 each); no hardware access at all was unaligned. `pix_access_counts()` counts them.
* **Sound.** The firmware plays a note by programming timer 6; PWM channel 1 makes a square wave. Writes to timer 6 that change the
  wave are noted (time, period, switch point, where the count was 0: nothing per instruction, 264 notes on the path), and
  `pix_audio()` turns them into samples: the pin's mean level over each sample less the note's mean, times 16000, as
  `Speaker.take()`. Sample boundaries fall on whole cycles when the rate divides the CPU clock (48000 at 96 or 162 MHz); for other
  rates they are rounded down to a cycle. A sample one note covers is an exact fraction, rounded half to even like numpy; one in
  which the note changes (117 on the path) adds its parts with 32 fraction bits, so it could differ by 1 from the reference only if
  its exact value lay within 2^-31 of a half. A frame the toy stays switched off gives rate / 60 samples of silence, as
  `sound_test.py` records it; at a power-up the samples not taken before the switch-off are gone, as with the reference's new
  Speaker. Samples not taken are kept for about a second (then the oldest are dropped, `PIX_STAT_AUDIO_DROPPED`), and at most 512
  changes wait at once, so a host that stops taking them costs no memory.
* **The memory layer.** `arm_core.c` with `ARM_PAGED_MEM` looks pages up through a 256-entry direct-mapped cache, with the page of
  the last instruction fetch kept apart. On two small loops it runs as fast as the region version (170 to 185 million instructions
  a second on the PC, both).
* **The clock** counts in 2^-22 s: one frame is 69905 of them. That is exactly what `pixhw.frame`'s `t += 1/60` does in double
  precision for times between 2004 and 2038 (an addition there rounds to 2^-22 s), so the countdown and the alarm fall on the same
  frame in both. The clock chip shows the clock as it is (no time zone); the Python model uses the PC's time zone and daylight
  saving through `time.localtime` / `mktime`, so the comparison gives it UTC.
* **Colours from the camera** are computed with integers that round as the scaler model's numpy float32 does: checked equal for all
  16.7 million Y Cb Cr values. `pix_camera_from_rgb565()` (picture to Y Cb Y Cr for a host) is close to `pixhw.yuyv`, not the same.
* **Left out on purpose.** The panel's own picture memory (nothing shows it: the picture comes from the picture unit); the scaler
  keeps the first 153600 bytes of a frame's input (a 320 x 240 frame; the Python model keeps all of it). The analogue converter's
  readings (`pix_set_adc`) are kept across a power-up; the Python model resets them to 0x3FF.

### The comparison

`python ccheck.py` runs both machines side by side with the same clock start (1794000000) and camera picture
(`pixhw.test_picture()`) through set-up, the camera, the photo, favourites, the egg, the first power-off (frame 8670), the clock
chip's wake-up after 29 s (10411), hatching, the second power-off (14273), the alarm's wake-up (47703) and the third power-off (49608):
55202 frames. Every 30 frames and after every step it compares the picture pixel for pixel, and the CPU's registers, its cycle count,
the power state, the clock and the clock chip; at the end it compares the flash. Every frame it compares the sound: the
reference's `hw['audio'].take()` (zeros for a frame the toy stayed off, as `sound_test.py`) against `pix_audio()`, sample for
sample. The path has the start-up melody, the button beeps of set-up, the shutter, the egg's melodies and hatching.

Result on 11 November 2026: 1879 checkpoints, 1879 identical pictures, the machine state the same at every one, the flash the same
(60 sector erases); 44160274 samples (920 s, 724548 of them not 0) all the same, and the same number of samples in every frame.
It takes about 100 s (the Python machine's time).

`--path photo` (12 November): the full path's set-up and egg, the shutter on the dark egg screen (frame 11002: a picture of the
screen, encoded three times, saved), hatching, CAMERA > TAKE PHOTO > OUTSIDE, the shutter (a photo of the test picture, saved),
out, TAKE PHOTO again, a second photo, out to the room: 20371 frames, 9 JPEG encodes in each machine. With `--reload
11014,11143,15192` (during the panel read-back of the first picture, between two of its encodes, between two encodes of the
first camera photo): 740 of 740 pictures, state, sound (16296610 samples) and flash (77 erases) the same. Since 13 November the photo path goes on through the album and PHONE > SOCIAL ("The album: the JPEG
decoder", and ccheck.py's comment): 44644 frames, with `--reload 12110,12267,15578,23439,42052` (the last two in the
album with 7 of 16 strips shown, and in SOCIAL with the decoder in mid-picture): 1616 of 1616 pictures (the decoded
photos among them), state, the decoders' counts, sound (28571483 samples) and flash (161 erases) the same. A path step
`T<seconds>` moves both machines' clocks on while the toy is off. The full path with
`--reload 2400,12150` and the care path with `--reload 13400,22000` stay the same as before (1879 and 886 checkpoints).

### Speed on the PC

| Scene | Frames a second (60 = real time) | Instructions per second of toy time |
|---|---|---|
| start-up and logo, first 4 s | 160 | 73 million |
| "PLEASE WAIT", menus, set-up | 1000 to 1100 | 8 million |
| camera view | 630 | 9 million |
| the whole path above (55202 frames, the toy switched off for 40800 of them) | 4000 | |

Measured before the sound was added; taking the sound every frame made no difference that showed through the PC's own variation
(the same runs later, with the PC busier, were 20 to 30% slower with and without it, and so was the old core on the same loops).

### Waiting loops

Besides the FreeRTOS idle loop (0x6258) the firmware has two loops that only wait. The ARM core skips them to the next
SysTick as "guarded idle points" (`arm_idle_add`; `pix_idle_skips(1)`, the default, for this ROM only: the machine knows it by
`rom_id` 0x58DBBBD0 and sets none for another):

* **0xC92..0xC98, start-up: wait for the logo melody.** `bl 0x963C` (a stub: `movw/movt ip; bx ip`) to 0x10047E42, which loads
  the note player's melody pointer (0x3000310C) and returns 1 when it is 0; `cmp r0, #0; beq 0xC92`. It stores nothing; it
  writes r0, ip, lr and the flags, the same values every time round. The pointer is cleared by the note player, which runs from
  a 9 ms FreeRTOS software timer, so only after a tick.
* **0x9BA..0xA42, the main loop's wait for the next game step.** Each round reads the tick count (0x62E4: the word at
  0x300012F0), turns it into time (`ticks * r7 / sb`, 64-bit, 0x729E) and compares it with the step's start (`[r4+0x54]`) plus
  the step length (`10000.0 / ([r4+0x18] + 1)` in double precision: 0xA924, 0xA514, 0xA89C). It leaves when the time has come
  (or the count has gone backwards). When 3 or more units remain it calls 0x5E48 with 1, which waits a tick in FreeRTOS (the task
  sleeps, the idle task runs); in its last units it goes round busily. The only stores are the runtime helpers' pushes below the
  stack pointer, the same values every time round. The tick count changes only in the SysTick interrupt; `[r4+0x18]` and
  `[r4+0x54]` are written by the game step itself.

A guarded point is skipped only when the CPU comes back to it with exactly the same registers (r0..r14, flags, IT state,
masks, both stack pointers) and nothing has happened since its last visit: no new run, exception, tick, or access outside
memory (hardware, system registers). Then the round it just made would only repeat itself until the next tick, so the core
moves its clock to the tick at once. A round that calls 0x5E48 enters an exception (the task switch), so it is never skipped.
What differs from going round for real: the cycles in between are not executed, the tick interrupt lands at the loop head
instead of somewhere in a round, and the stale stack words below the stack pointer are those of the last round. Compared
over ccheck's whole path, C with the skips against C without (`t_skipcmp.py` in the scratch folder): every frame's picture the
same (55202 of 55202), every sound sample the same (44160274), the same 265 note starts, 16 erase steps and 6 power changes on
the same frames, the same flash at the end; 30.5% of the instructions. The exit moves by less than one round (a few hundred
cycles, a few microseconds), which never crossed a frame boundary on the path.

`pixpc.py` can set the same points (`pixpc.IDLE_EXTRA`, with an `arm_core.c` DLL that has `arm_idle_add`: `$PIX_DLL`, or
`pc_core/pix_ref_win.dll` which `ccheck.py` uses when the C machine reports points). `pix_win.dll` and `play_pix.py` are as
before. `ccheck.py` takes the points from the C machine, so it compares like with like; `--no-idle-skips` turns them off in
both.

| Scene | Instructions per second of toy time, without | with the waiting loops skipped |
|---|---|---|
| start-up and logo | 73 million | 2.1 million |
| set-up menus | 8 million | 2.3 million |
| camera view | 9.1 million | 3.6 million |

### The run loop on a 32-bit host

The run loop counts down to its next event (the run's end or the next SysTick) in a 32-bit local instead of comparing 64-bit
counts every instruction; an `attn` flag (set where the old loop's per-instruction checks could change: an interrupt to look at,
a stop, sleep, a SysTick or other system-register write, a hardware access, a moved instruction page) sends it to the slow path,
which does exactly what the old loop did before each instruction. The fetch page, the countdown and the idle-point filter live in
locals; an aligned load or store is one host access (the old one went through `memcpy`, byte by byte on a host without unaligned
access); the instruction is read as one or two halfwords; the instruction trace and breakpoints are left out (`ARM_NO_DEBUG`).
`arm_cycles()` stays exact during a run (it is `ev_at - left`), and `cpu.cycles` is brought up to date at every access outside
memory. Checked: `difftest.py` 0 differences; C (new loop, no skips) against the old `pix_win.dll` over ccheck's path with saves
and loads: every picture, register, cycle count and sound sample the same.

Measured by building the core for RV32IM (`-target riscv32-freestanding-none -mcpu=generic_rv32+m`) and running it in Unicorn,
counting RISC-V instructions and memory accesses (`rv_count.py` in the scratch folder), per ARM instruction:

| Loop | before: RISC-V instructions | core memory accesses | toy memory | after: RISC-V instructions | core memory accesses | toy memory |
|---|---|---|---|---|---|---|
| 7 x `adds` + `b` | 106 | 28.6 | 4.0 | 61 | 12.7 (+3.0 stack) | 1.0 |
| loads, stores, push / pop | 164 | 28.4 (+5.5 stack) | 6.0 | 100 | 12.4 (+3.8 stack) | 1.5 |

**Ways out of the fast path** are counted (`pix_count()`: `ARM_COUNT_*` in `arm_core.h`, `PIX_COUNT_*`), increments in slow
paths only. In the room with the pet (frames 13000..14000 of ccheck's path; 40748 instructions a frame), per frame:

| | before (12 November, first set) | now |
|---|---|---|
| slow-path entries | 2281 (1924 after a hardware write, 376 for an interrupt check, 19 at the countdown) | 406 (48, 376, 19) |
| hardware writes / reads | 1924 / 73 | 48 / 73 |
| page lookups (`page_of`, `armmem_lookup`) | 2396 | 522 |
| instruction-page changes | 1852 (the page cache, nearly all hits) | 1852 (1842 hits in the instruction-page cache) |
| exceptions in / out, SysTick | 53 / 53, 16.7 | the same |
| idle skips; guarded-point visits (skipped, rejected) | 18; 13.7 (1.3, 12.4) | the same |

The 1924 hardware writes a frame were the firmware copying its palette (0x2000 bytes) and sprite table (0xC00 bytes) into the
picture unit's memory: each one went the slow way (a page lookup that finds nothing, the hardware routing, the register
table) and then sent the loop to its slow path. The unit's memory (0x40051000..0x40057FFF) is now plain memory pages of the
machine (as `pixhw.Ram` behaves; the only difference would be an unaligned access, and none happens). The interrupt check
scans its tables four entries at a time. Code and data pages do not push each other out much: without the instruction-page
cache the same frame had 9 more page lookups and 67 instead of 58 evictions, so page changes were not the cost. A guarded
point's visit costs about 115 RV32 instructions when it is rejected (copying the registers), fewer when it is skipped; 14
visits a frame.

Nothing on the per-instruction or per-access path reads `PixState`: the hot data is the core's `cpu` struct, its page cache
and a few statics (all in internal RAM on the board). A page-cache hit is a subtraction, a compare and the access, the same
for RAM, the flash window and the flash; byte and halfword accesses take the same path; only a miss calls out.

### Long blind play

Three runs of 6 hours of toy time (1296000 frames, 5 to 6 minutes each on the PC) after ccheck's set-up: sessions of 10 to 80
random presses of A, B and C (waits of 15 to 300 frames), then left alone until the toy switches itself off, then woken with B
after up to 20 minutes or by its clock chip. 1364 and 1680 presses, 31 and 34 power-offs, 972 and 1136 flash sector erases,
about 340 different screens: every menu of the main screen (status, feed, party, item box, go out, bathroom, camera, phone), the
greeting editor, the pet evolving to a child, night and "WAIT UNTIL YOUR TAMAGOTCHI WAKES UP!", the camera view. No stop, no
endless busy CPU, no fatal error loop.

Two more (11 November, program RAM to 0x3FFFF, B as often as A): 1378 and 1581 presses, 273 and 396 screens. One run (seed
21) stops for good in the camera: TAKE PHOTO > OUTSIDE, A in the camera view shows PLEASE WAIT and comes back to the camera
view; a second A (frame 1244525) leaves a garbled screen and the CPU busy for ever at 0x1006DCB8, a routine that waits for the
scaler's output channel (0x40026118 bit 0) to finish before setting it up again. The model never finishes a transfer that has
no camera input behind it, so this is the photo the camera section lists as not done, reached with A instead of the shutter.
`ccheck.py` over those 1244700 frames of presses: every picture, the sound, state and flash the same in both machines.

* RAM pages: at most 566 and 567 at any time (310 with `pix_drop_cache_ram`), 520 to 530 at the end of each hour: the same as on
  the short path, it does not grow with play (RAM starts empty at every power-up). By area at the end: fast RAM 33 to 35, RAM
  0x30000000 15 to 18, 0x30100000 54, 0x30600000 165 to 167, 0x30700000 256. 7 to 10 pages that exist are all zeros again at a
  time (a host could take them back; the state save already leaves them out).
* Found this way: **the shutter outside the camera view** (an earlier run pressed it at random). Pressed while the egg sits
  alone on the dark screen before hatching, the toy waited for ever for the JPEG encoder (scaler in mode 3, +0 = 0xF100, an
  output transfer waiting). Modelled since 12 November ("Taking a photo"): it saves a picture of the screen and the egg hatches
  afterwards (`ccheck.py --path photo`). The blind runs above leave the shutter out; with photos saved, B on a photo in the
  album now waits for ever for the JPEG decoder, which is not modelled.

### Where the CPU time goes

Measured with the measuring build (`pix_cpu_prof.c`) on ccheck's path; a routine is counted from its entry (a BL target or
an interrupt vector) to the next one.

| | start-up and logo (frames 1..240) | set-up menus (501..1886) | camera view (2281..2480) |
|---|---|---|---|
| instructions a frame | 1223000 | 136000 | 189000 |
| fetched from program RAM at 0 / the window at 0x10000000 | 50% / 50% | 87% / 13% | 60% / 40% |
| data accesses a instruction | 0.18 | 0.26 | 0.36 |
| of them: 8 MB RAM / fast RAM / hardware / program RAM / window | 53 / 0.4 / 0.0 / 0.1 / 45% | 80 / 8 / 5.5 / 6 / 0.7% | 68 / 24 / 3.7 / 2.8 / 2.2% |

What takes the time:

* **Start-up: 97% is one polling loop.** At 0xC92 the start-up code plays melody 47 (the logo's) and then calls, through the stub
  at 0x963C, 0x10047E42 ("is the melody player idle?": the player's pointer at 0x3000310C is 0) until it says yes, for the melody's
  3 s. Treating 0xC92..0xC98 like the FreeRTOS idle loop (skip to the next tick) would take start-up from 73 to about 2 million
  instructions per second of toy time.
* **Menus and camera: the main loop's frame pacing.** The loop at 0x9BA..0xA42 (inside the routine at 0x8DE, the main loop) waits
  for the next game step: it reads the tick count (0x62E4), turns it into time with a 64-bit multiply and divide (0x729E, the
  compiler's unsigned 64-bit division) and a step length computed in double precision (0xA514 double division, 0xA89C double to
  integer, 0xA924 integer to double), and goes round until the time has come. In the menus that is 0x729E 38.7%, 0xA514 22.5%,
  0xA89C 3.1%, 0xA924 2.5%, 0x62E4 1.3% and the loop itself (part of 0x8DE's 6.8%): about 72% of all instructions; in the camera
  view about 52%. It only reads the tick count, which changes on the SysTick, so it is a second idle loop: skipping from it to the
  next tick would remove nearly all of that. Native versions of the four runtime helpers (pure functions of their registers) would
  do less but keep every cycle as it is.
* **The rest**, each a few percent: 0x1004ED06 (sets up a picture object's fields), 0x1004E84A (writes an object's sprites, camera
  view 10%), 0x10045F98 (a word-by-word copy: the camera picture into the frames the screen shows, camera view 11%, about 21000
  instructions a frame; a native copy would remove it), 0x7A2C (memcpy, 1 to 2%), 0x26A2 (an object update), 0x1006BCF0 and
  0x10072B40 (the camera interface's interrupt work), 0x5FDA and 0x5BA2 (FreeRTOS). LZ4 unpacking was not among the 20 in these
  scenes.

**Native routines (11 November).** With the idle points in place, four routines of the firmware are done in C at their entry
(`arm_core.c`, "native routines"; `pix_natives(0)` turns them off): the halfword copy loops at 0x1004ED6A (the sprite table into
the picture unit) and 0x1004ED88 (the palette), the word copy 0x10045F98 (the camera picture into the screen's frames) and
0x729E (`__aeabi_uldivmod`), and since the camera fix the scaler stop's wait at 0x1006C16E (its rounds only read a register
nothing can change until the next event; the hardware reads are counted as the code would make them). Each is a transcription of the firmware's own code that leaves the same registers, flags, memory
(stack words included) and cycle count. The cycle rule: one cycle per instruction the code would have executed (IT-skipped ones
included), charged at once, and the native runs only when all of it fits before the next event (end of the run slice, a tick)
and nothing waits for attention; otherwise, or for anything unusual (a hardware or watched address, overlapping copies, an IT
block, a return address the code could not return to, division by zero), the firmware's own code runs. A copy loop that does not
fit does as many whole rounds as fit and stops at its head. Stores go through the interpreter's own store path, so page
creation, flash, watch and picture-skip notes behave the same. `-DARM_NATIVE_VERIFY` builds run the firmware's code instead and
compare it, call by call, with what the native would have left: over the full path, the care path and both 6-hour blind plays
(21.4 million calls compared, 21.1 million of them 0x729E) 0 mismatches; calls an interrupt cut into (so they could not be compared)
are counted apart. `ccheck.py` with natives on: everything the same as without (full path with reloads, care path, the seed-21
blind play's presses).

Instructions the interpreter runs per frame with idle points and natives (natives off in brackets), measured with
`pix_cpu_prof.c`: room with the pet 27000 (40700), set-up menus 27600, camera view 63900. Per second of toy time: 1.62, 1.66 and
3.83 million. What is left in the room is flat: 0xA514 (double division) 7.4%, 0x5FDA and 0x5BA2 (FreeRTOS) 7.1% and 4.3%,
0x1004D616 5.9%, 0x26A2 (an object update) 3.7%, then nothing over 3%. 0xA89C and 0xA924 are not in the top 25 there any more, nor
is a memcpy. A native 0xA514 would save at most 2000 instructions a frame (7%); the camera view's largest part is 0x1004E84A
(19000 a frame, 30%: writes an object's sprites), the next candidate if the camera has to keep time.

**The run loop's fast path (11 November).** In the machine's own build (paged memory, no trace or breakpoints, not the
measuring or native-checking builds; `-DARM_NO_FAST` turns it off) `arm_run` hands the instructions to `fast_run`, a function
of its own so that its values stay in registers: pc, the countdown, the fetch page and the idle filter. The commonest 16-bit
forms and BL are done there while their memory is in the page cache: shifts and adds by an immediate, MOVS / CMP / ADDS / SUBS
imm8, the register ALU ops but shifts, MOV / ADD / CMP of high registers, BX / BLX, LDR literal, LDR / STR / LDRB / STRB / LDRH /
STRH with an immediate offset and SP-relative, ADR, ADD SP, CBZ / CBNZ, the extends, PUSH / POP within one page, conditional
and plain branches. Everything else, and anything unusual (an IT block, a miss in the page cache, an unaligned access, a branch
to an exception return or to ARM state), goes the general way (`exec16` / `exec32`, now never inlined) from the same loop. Per
instruction the loop tests the countdown and the idle filter; attention is tested only after a general instruction, the only
kind that can raise it. `cur` and `left` are written only before the general way. Cycles are charged as before (one per
instruction), and idle points and natives are looked at, at the same instructions, so the machine is the same cycle for cycle:
`ccheck.py` full path and care path with reloads, and the seed-21 blind play's presses. With the board's compiler
(xtensa-esp32s3-elf, -O2 as the board builds the core) the fast loop has no spills; per instruction about 17 Xtensa instructions
from the fetch to the dispatch and 4 after the instruction, against about 55 in the loop and call before (attention, idle
filter, `cur`, `left`, the IT state and pc kept in memory, three loop values spilled to the stack, and the call into `exec16`).
On the chip this gave 10% (23.1 to 21.6 ms a frame in the room), because the idle filter was a 32-bit mask by (pc >> 1) & 31:
with the idle points and five natives 7 of its bits were set, and 20.8% of the room's instructions hit it, nearly all by
chance, each leaving the fast loop for linear searches. It is now a 1024-bit filter by (pc >> 1) & 1023 (0.4% of instructions
hit it there) with a 64-entry table that says, at once, which idle point or native a pc is; the fast loop also moves to another
instruction page through the instruction-page cache instead of leaving. Per frame in the room (frames 13000..14000): 17700
instructions on the fast path, 9300 the general way from inside it, 169 filter hits of which 93 by chance (`arm_count` /
`pix_count`: `ARM_COUNT_FAST`, `ARM_COUNT_GENERAL`, `ARM_COUNT_FILTER_HIT`, `ARM_COUNT_FILTER_FALSE`); camera view (2300..2480):
41700, 18700, 537 and 262. Then (set A) the commonest 32-bit forms joined the fast path (data processing with a modified or
plain immediate or a shifted register, LDR / STR.W of one register in all offset forms, PUSH.W / POP.W, B.W, Bcc.W, BL, the
extends, MUL / MLA / MLS): room 24000 fast and 3000 general a frame, camera view 58200 and 5600. Writes of BASEPRI / PRIMASK and
CPS ask for an interrupt check only when something is pending or a level line is up (a check then would find nothing): the
room's attention stops went from 389 to 190 a frame. The picture-skip test compares and copies only the picture unit's pages
written since (4 KB each) instead of all 28 KB. Set B: two more natives, the camera view's masked word copy in 0x1004E84A
(0x1004E9DC: 2733 rounds of 7 instructions a frame; the camera view went from 63900 to 44700 interpreted instructions a frame)
and the start-up fill of the C library's scatter-load (0x1B8); and a store of 0 into a page that does not exist, after one
already went to that page, no longer looks the page up (the start-up clears RAM a byte at a time: page lookups in the first
frames went from 316000 to 600 a frame). Set C: the fast loop is threaded (each 16-bit form ends in the dispatch of the
next; GCC still merges most of those into one shared tail), the 32-bit forms are a function of their own (`fast32`), pc is
kept as the instruction's host address plus one delta, IT blocks are finished the general way, and the filter of special pcs
is asked only where control arrives otherwise than in order (a taken branch, call, return, exception, or the first
instruction of a run). That last one is a change of the machine's rule, not only of its speed; the reference build
(`arm_core.c` alone) follows the same rule, all the special pcs are loop heads or routine entries reached by a branch, and a
native or idle skip that fires a round later is still the same machine (ccheck: the same instruction counts and pictures as
before). Xtensa, going on in order: 12 instructions from the end of one form to the jump into the next (count, page end with
one reload from the stack, fetch, table, jump), against about 24 before. Then N and Z became two result words (N the sign
of one, Z the other being 0; a flag-setting form stores its result twice and computes nothing; states saved before are
refused, layout 2), the sound's two 64-bit divides a sample went (one a call; a silent run with nothing queued is zeros at
once), and set D added FreeRTOS's vTaskSwitchContext (0x5FDA) and xTaskIncrementTick (0x5BA2) as natives for their common
ways (scheduler running, no stack overflow, no task due), with direct tests on synthetic kernels (ready lists of 0 to 3 tasks
at 8 priorities, index anywhere, suspended, overflowing, budgets cut short: 1500 cases each, 0 differ) besides the verify
build: the room's interpreted instructions went from 27000 to 25000 a frame.

**The camera's line interrupt as a native (11 November).** Interrupt 11 comes 120 times a camera frame; its handler
(vector 0x100469EF, body 0x100469EE) is now done natively up to its last instruction, `pop {r4, pc}` at 0x10046A10, which the
core runs, so the exception return is the core's own. Covered: the 7 lines of each 8 on which the capture driver
(0x1006BCF0, variables at 0x30001350) only counts the line (its capture bit, 0x40025000 bit 5, 6 or 7 for buffer index 0..2,
clear; configuration +0x34 set and +0x35 = 1), and then, when the byte at 0x30000720 is set, 0x100469DE through 0x1004FC04
and 0x1006C5BC (scaler mode 2) to 0x10072E00, which finds the scaler busy (flag byte 0x30001364 set) and returns 3; also the
two shorter ways (0x30000720 clear; the scaler object's +0xC bit 0 clear). 52, 68, 110 or 112 instructions (2 more per buffer
index), every stack word the code leaves (19 below sp), the three stores (0x300013A4, the driver's busy byte and line count),
registers and flags as at 0x10046A10. Its one hardware access, the read of 0x40025000, goes the core's way (`slow_read`, with
the cycle count where the code makes it and its epoch step); a decline after the read (the bit set) takes both back, which is
exact because the capture block's registers read as stored. Declines: every 8th line (the strip handed on: callback,
0x40025004 write, the scaler fed), the line on which the scaler output is started (0x10072E00's +8 set and byte +2 clear),
any other mode or way, the stack (76 bytes) or the page at 0x30001000 not plain RAM in the page cache, a pointer (driver
configuration, scaler object) that reaches the stack or what the handler writes, an IT block, too small a budget. Written
lean: each guest structure checked once through the page cache, host pointers kept, only what changes stored; the verify
build runs the same code with the stores and registers noted instead (its write log is 32 entries there, 16 otherwise).
Checked: the verify build over the full path (20908 calls compared), the care path (83154) and the care path with 4000 more
frames in the camera view (670621, 3459 camera frames): 0 mismatches, none cut into by an interrupt; a direct test
(`t_natdirect_cam.py` in the scratch folder: 3000 synthetic states from a camera-view machine, natives on and off, buffer
index 0..3, line counts at every place in the strip, the flag bytes, the capture bits, the scaler's variables, budgets
around each path's length, stacks across a page, unaligned, on a page that does not exist or on the driver's page,
pointers that clash; registers, flags, cycles and the whole machine state saved compared: 0 differ, 1304 ran); `ccheck.py`
full path and care path with reloads: everything the same. On ccheck's path in the camera view (frames 2300..2480) 96.5 of
the 120 calls a frame run natively (15 are 8th lines, 8.5 start the output); interpreted instructions a frame went from 40000
to 29200. One call costs about 820 RV32 instructions end to end (Unicorn, from a camera-view snapshot), against about 8700
for the interpreted handler.

**The two kernel natives, lean (11 November).** vTaskSwitchContext (0x5FDA) and xTaskIncrementTick (0x5BA2) now work as the
camera line does: host pointers into the variables' page, the ready lists' page and the stack, each structure checked once,
stores and registers made in place (no NatOut, no write log, no copy of all 16 registers), N and Z left as the interpreter
keeps them (the result word twice; the old NatOut way left other raw words with the same flags). They take the same ways
as before and decline besides on: stack words unaligned, across a page or on the variables' (or for the switch the ready
lists') page, a top priority above 80 (its list past the lists' page), a TCB, list item or ready list that reaches what the
code writes before it reads it. The machine's build calls these three natives straight from `native_run`, the others go
through `native_run_logged`. Checked: the verify build over the full and care paths (0x5FDA 498917 and 701859 calls compared,
0x5BA2 15016 and 24795, 0 mismatches; 54 and 286 switch calls cut into by an interrupt), `t_natdirect_rtos.py` (1500 cases each,
0 differ, also with the whole machine state compared), `ccheck.py` full and care paths with reloads: everything the same.
RV32 instructions for one call end to end (the room's snapshot, warm, less the empty call): xTaskIncrementTick 829 -> 299,
vTaskSwitchContext 1082 -> 369.

### The heavy phases (12 November)

Interpreted instructions (natives and idle skips not counted) frame by frame over ccheck's three paths, with the measuring
build (`m_frames.py`, `m_heavy.py`, `m_runs.py`, `m_phase.py` in the scratch folder `agent_load`). Frames the toy is on,
before the set below:

| instructions in a frame | full path: frames | share of its instructions | care path: frames | share | photo path: frames | share |
|---|---|---|---|---|---|---|
| under 20000 | 8602 | 25.0% | 10988 | 9.9% | 9675 | 9.2% |
| 20000..40000 | 4236 | 37.5% | 7290 | 19.9% | 6955 | 19.2% |
| 40000..60000 | 1328 | 18.3% | 1258 | 5.0% | 1272 | 5.1% |
| 60000..400000 | 234 | 4.9% | 511 | 3.2% | 233 | 1.5% |
| over 400000 | 39 | 14.2% | 493 | 62.1% | 496 | 64.9% |
| all | 14439 | 366.6 million | 20540 | 1191 million | 18631 | 1147 million |

Instructions inside IT blocks: 2.6%, 1.1% and 1.0% of all (20.9% in the first two frames after a power-up, the C library's
start-up), so finishing IT blocks on the fast path would gain little; it is not done. The heavy phases (frames over 60000
joined into runs), before and after the sets L1 and L2 below; board time at 481 ns an interpreted instruction and 5 us a native call:

| phase (path, frames) | instructions before | board | after set L1 | board | after set L2 (and L3) | board | after set L4 | board | after set L5 | board | after set L6 | board | after set L7 | board | after set L8 | board | after set L9 | board | after set L10 | board | after set L11 | board | after set L12 | board | what they were |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| power-up of a new toy to the language menu (0..248) | 8.66 million | 4.2 s | 7.56 million | 3.7 s | 5.17 million | 2.5 s | 1.84 million | 0.9 s | 1.62 million | 0.8 s | 1.50 million | 0.8 s | the same | | the same | | the same | | the same | | the same | | the same | | the C library's scatter-load: its zero fill (0x1FC: `subs; it hs; stmhs r1!, {r3-r6}; bhi`, 818000 rounds, 3.3 million) and LZ unpacking (0x17C); then 0x1005E706 (LZ4 unpacking of the loaded files), 0x7916 / 0x7A2C (memcpy), 0x10045B08 (CRC-16) |
| wake-up to the room (10410..10448) | 12.0 million | 5.8 s | 6.24 million | 3.0 s | 3.83 million | 1.9 s | 0.78 million | 0.4 s | 0.60 million | 0.3 s | the same | | the same | | the same | | the same | | the same | | the same | | the same | | the same start-up (2.3 million), then loading: CRC-16 46%, 0x1005E706 23%, memcpy 13% |
| wake-up by the alarm (47702..47739) | 10.3 million | 5.0 s | 7.27 million | 3.5 s | 4.88 million | 2.4 s | 1.71 million | 0.8 s | 1.52 million | 0.7 s | the same | | the same | | the same | | 1.32 million | 0.7 s | 1.18 million | 0.6 s | 1.09 million | 0.6 s | 1.03 million | 0.5 s | the same; after L5 1.0 million of it is frames 47728..47730 (see set L5) |
| power-off with the save (14270..14272, 49604..49607) | 3.2 to 3.3 million | 1.5 s | 0.45 to 0.52 million | 0.2 s | 0.44 to 0.50 million | 0.2 s | the same | | the same | | the same | | the same | | the same | | 0.31 to 0.33 million | 0.2 s | 0.26 to 0.27 million | 0.1 s | 0.22 to 0.24 million | 0.1 s | 0.20 to 0.21 million | 0.1 s | CRC-16 73 to 95% |
| a screen change that saves (b:60 at 1844, care's menus: 1.5 to 1.8 million each, about 10 on the care path) | 1.6 million | 0.8 s | 0.11 to 0.42 million | 0.1 to 0.2 s | about the same | | the same | | the same | | the same | | the same | | the same | | not measured | | not measured | | not measured | | not measured | | CRC-16 76 to 86% |
| camera exit with C (care 20785..21012, twice) and the shutter in the camera view (photo, twice) | 337 to 340 million | 162 s | 2.3 to 2.6 million | 1.2 s | the same | | the same | | the same | | the same | | the same | | the same | | not measured | | not measured | | not measured | | not measured | | the scaler stop's wait (0x1006C158: 2^24 rounds of 21 instructions), see below |
| the shutter's photo (photo 2492..2629 and each shutter: 3 runs) | 9.5 million | 4.6 s | the same | | the same | | the same | | the same | | the same | | the same | | the same | | not measured | | not measured | | not measured | | not measured | | 0x10046372 waiting for the byte at 0x30000720 (set by the camera's line interrupt: 2.9 million), the JPEG driver (0x1006F54C, 0x1007270C, 0x1007267C: 3.2 million), the object updates 0x26A2 / 0x10047A5E (3.4 million) |
| the egg / album screens (b:240 at 3060..3310, b:480 at 4476..4649) | 10.0 and 5.3 million over 250 and 173 frames | 4.9 and 2.6 s | the same | | 9.87 and 5.18 million | 4.9 and 2.6 s | 9.76 and 5.01 million | 4.8 and 2.5 s | the same | | 9.47 and 4.90 million | 4.7 and 2.5 s | 9.43 and 4.82 million | 4.7 and 2.4 s | 6.90 and 4.69 million | 3.5 and 2.4 s | the same | | the same | | the same | | the same | | flat: memcmp 0x7838 20%, 0x26A2 10%, the rest under 6% each |
| whole path: full / care / photo | 367 / 1191 / 1147 million | 184 / 584 / 563 s | 344 / 488 / 446 million | 173 / 246 / 226 s | 328 / 466 / 426 million | 165 / 236 / 216 s | 317 / 452 / 417 million | 160 / 229 / 212 s | 316 / 451 / 417 million | 160 / 229 / 212 s | 293 / 419 / 387 million | 150 / 215 / 199 s | 287 / 411 / 383 million | 147 / 211 / 197 s | 276 / 393 / 370 million | 142 / 203 / 191 s | 275 million (full; care and photo not measured) | 142 s | 275 million (full) | 142 s | 274 million (full) | 141 s | 274 million (full) | 141 s | |

The room (30000 to 40000 a frame) is the floor of every path; what the paths spend there is the rest of the totals.

**Set L1 (12 November): the scaler wait again, and the CRC-16.** The scaler stop's wait native at 0x1006C16E had stopped
running when the filter of special pcs came to be asked only where control arrives otherwise than in order (set C):
0x1006C16E is reached in order from the bhs at 0x1006C16C, so it was asked only at the start of a run slice, and each camera
exit or shutter in the camera view ran 15.9 million rounds the slow way (verify and ccheck could not see it: the machine was
the same, only slow). The same rounds are now also done from 0x1006C168, where the round's bne arrives (the native ends there,
with the flags of `cmp r0, #0` and the push of the incremented count). The CRC-16 at 0x10045B08 (reflected, polynomial
0xA001, from 0, a bit at a time: 63 instructions a byte and one for each 1 shifted out) is done natively from its entry
(the push and the 8 instructions to the first test) and from its byte loop's head 0x10045B16 (reached by the blt): the
whole bytes that fit, stopping at the head or at the pop, every register and flag as the code leaves them; lean (the
stack page and each source page once through the page cache); a byte on a page that is not plain memory, or among the
words the entry pushed, stops it before that byte. Checked: the verify build over the full, care and photo paths: 0
mismatches (0x10045B08 81 / 131 / 95 calls compared, 0x10045B16 166249 / 268869 / 194987, 125 / 205 / 143 cut into by an
interrupt; 0x1006C168 0 / 16773480 / 16773487, 3614 / 3645 cut into; every other native 0 as before); direct tests from
synthetic states (`t_direct_crc.py`: 1500 cases, entry and head, lengths 0, 1, odd, 4097, 0x7FFF, 0x8000 and above (the
loop that never ends), negative, sources on missing pages, across pages, in the flash window, on hardware, over the pushed
words, stacks across a page and unaligned, budgets from 1 to 3 million: 0 differ, registers, flags, cycles, memory and the
machine state compared; `t_direct_scw.py`: 600 cases from a state inside the real wait, counts at and near the limit, budgets
around a round, both entries: 0 differ); `ccheck.py` full with `--reload 2400,12150` (1879 checkpoints), care with
`--reload 13400,22000` (886), photo with `--reload 11014,11143,15192` (740): pictures, state, sound and flash the same. On the
full path the CRC-16 runs 81 + 255 times natively (22.3 million instructions), so the native calls hardly change in number.

**Set L2 (12 November): the C library's block loops.** Four loop heads of the library's fills and copies, as many whole
rounds as fit and go round again (`nat_block`): the scatter-load's zero fill 0x1FC (`subs r2, #16; it hs; stmhs r1!,
{r3-r6}; bhi`: 7.6 MB of zeros at every power-up, 1.9 million instructions), memset's body 0x7AF2 (`ittt hs; stmhs.w` twice;
`subshs.w; bhs.w`, entered with C set), memcpy's aligned loop 0x7A34 (`ldm.w / stm.w` twice a round, 32 bytes: the
power-up's copy of 1 MB of flash to 0x30700000 among others) and its loop for a source not aligned 0x7958 (`ldr; ldr;
stm.w`, 8 bytes). A store goes as the interpreter's would: plain RAM directly, a 0 into a page that does not exist nowhere
(it stays zeros: a whole page of such rounds is passed at once), anything else into such a page, or into a page the machine
wants to hear of, through `wr32` (which makes or notes the page). A round that would reach flash, hardware, read-only memory
or the write watch, a source that is not memory, an unaligned destination (or source for 0x7A34), copies whose ranges meet,
and calls with less than 40 instructions' worth of rounds (memcpy's small copies: the code is as quick as a call) are the
code's own; the round that leaves a loop is the code's own too. Registers and flags as at the head: the last subs's flags,
the last words loaded. `NAT_MAX` is now 24 (18 used; a slot is the 16-byte entry and three 8-byte counts, 40 bytes: 320 bytes
more than with 16). Checked: the verify build over the full, care and photo paths, 0 mismatches (0x1FC 712191 / 712191 /
474794 rounds compared, 0x7AF2 848026 / 1198529 / 1080669, 0x7A34 110717 / 232981 / 373520, 0x7958 42945 / 49004 / 29996;
at most 116 cut into by an interrupt; every other native 0 as before); `t_direct_blk.py` (2000 synthetic cases: counts 0 to
0xFFFFFFF0, destinations in plain RAM, at page ends, on pages that do not exist, in the picture unit's memory, in flash, in
fast RAM, unaligned; sources in RAM, the flash window, on a missing page, on hardware, overlapping; zero and other fill
values; C set and clear; budgets 1 to 100000: 0 differ, registers, flags, cycles, memory and machine state compared);
`ccheck.py` full (1879 checkpoints), care (886) and photo (740) with their reloads: pictures, state, sound and flash the
same. Two faults the checks caught on the way, for whoever writes the next loop native: a round count that included the
round leaving the loop (memset: the verify build's prediction then waits at a head the code never reaches again, and every
later prediction waits behind it, so a verify run whose checks stop after the first power-up means that), and a page skip
that let a round reach across a page end (an endless loop at the first power-up).

**Set L3 (12 November): stores into pages the machine drops.** With `pix_drop_cache_ram(1)` (the board's setting; no PC
host sets it) the pages at 0x30700000..0x307FFFFF never come to exist, so every non-zero word the block natives stored there
(at every power-up and wake-up memcpy's aligned loop 0x7A34 copies 1 MB of flash to 0x30700000) went through `wr32` and the
slow write: two or three page lookups, `armmem_alloc` (which there only counts `cache_ram_writes`) and a page-cache drop,
262144 times. Now `nat_dst32` asks the machine once per page: `armmem_dropped(page, 1)` (new in `arm_mem.h` /
`pix_machine.c`) does what the slow write's `armmem_alloc` would do for a page it drops (the picture note when the page is
noted, the count) and says so; the page's other non-zero words are only counted and handed over in one call
(`armmem_dropped(page, n)`) when the page changes or the native ends; zeros cost nothing, as before. A page that does come
to exist (drop off, or another area) still goes the slow way, word by word. memset's loop (0x7AF2) with a non-zero value
goes the same way; the zero fills (0x1FC, 0x7AF2 with 0) already passed missing pages a page at a time and do not change.
First frame after power-up with drop on: slow writes 260704 -> 183, page lookups 783407 -> 2098, `cache_ram_writes` 260537
in both (first 300 frames: 272594 -> 12073 slow writes). The verify build now predicts 0 for a word stored into a dropped page
(what that page reads), so it can run with drop on (it showed 49116 false mismatches at 0x7A34 before). Checked: the verify
build over the full, care and photo paths and the full path with drop on, 0 mismatches (the dropped count, 781611 on the
full path, the same in the verify build, which runs the code, as in the machine build with natives); `t_direct_blk.py`
(2000 cases) and `t_direct_blk_drop.py` (3000 cases from a machine with drop on since power-up: destinations in the dropped
pages, at page ends, unaligned; sources with 0 to 100% zero words; the dropped count compared besides registers, cycles,
memory and state; a build that forgot the count: 5 of 300 differ): 0 differ; `ccheck.py` full, care and photo with their
reloads and full with `--drop-cache-ram`: everything the same. No state field added, nothing new in RAM.

**Set L4 (12 November): LZ4 unpacking.** 0x1005E706 is the firmware's `LZ4_decompress_safe` (LZ4 1.9: endOnInput, no
dictionary, not partial), with LZ4_readLE16 (0x10053406 and 0x100533E4, which asks whether the CPU is little-endian through a
word at 0x10081888, every time), LZ4_wildCopy8 (0x10053442), LZ4_write32 (0x10053402) and memcpy through the stub
0x1006B332: at a wake-up 13 calls, 21943 sequences, 3.2 of the 3.83 million instructions. The native is done a sequence
at a time from the loop head 0x1005EA32 (the token's `ldrb`, reached by branches) and from 0x1005EA30 (`ldr r4, [sp,
#0x20]` first; reached by a `bls` and by wildCopy8's return): the fast literal (literal length under 15, ip < iend - 16,
op <= oend - 32: memcpy(op, ip, 16) as 0x7916 does it for each alignment, IT blocks counted), the offset, then the 18-byte
match copy (match length under 15, offset 8 or more, match at or above the output's start: 79 instructions plus memcpy's
23 to 40) or the general match (the offset check, LZ4_write32(op, 0), the length bytes, the first 8 bytes, for an offset
under 8 four bytes and the inc32 / dec64 tables at 0x1008188C, the next 8, wildCopy8 for the rest). Every register, flag
and stack word (the pushes of memcpy and LZ4_readLE16 below sp, `[sp, #8]`, `[sp, #4]`, `[sp, #0x20]`) as the code leaves
them at the head. A sequence is first run dry: only the source bytes that decide its way are read (on pages checked to be
memory), which gives its way, its count and the ranges it reads and writes; it is done only when it fits the budget, its
writes go to RAM a native may write (plain, noted, or a page that does not exist; above the program RAM, which holds
memcpy) and meet neither its source bytes nor the routine's stack frame, and its reads are memory in one area. Then it is
done for real with the interpreter's own loads and stores, in the code's order, so an overlapping match reads what it just
wrote. Declined (the code's own, the native stops at the head before it): a literal length of 15 and the slow literal way
near the ends (both done since L5), the ends of input or output (`bhi 0x1005EAC8`), every error way, a dictionary, partial
decoding, `checkOffset` or `safeDecode` not 1, `sb` not 1, an IT block, the frame not in one page. No statics in the
machine's build (two `Lz` structs and the frame's constants on the C stack, about 300 bytes, counted from the source); the verify build keeps the sequence's stores in a
512-byte overlay that its reads look through and compares them byte by byte (its write log is 544 entries there). Checked:
the verify build over the full, care and photo paths and the full path with drop on: 0 mismatches (0x1005EA32 32716 /
43041 / 23977 sequences compared, 0x1005EA30 11805 / 15190 / 9159, at most 65 cut into by an interrupt; every other native
0 as before); `t_direct_lz.py` (15000 cases from synthetic frames: random LZ4 streams of 1 to 200 sequences, literal and
match lengths across 15 and 255, offsets 0 to 65535, output already there, outputs at page ends, on pages that do not exist,
in the picture unit's memory, in fast RAM, in the program RAM, overlapping the source; sources at page ends, in the flash
window, on hardware; garbage; the output's start above the match; stacks across a page or unaligned; the frame's switches;
budgets 1 to 1000000; entries at both pcs; two deliberate faults gave 4 of 200 differing): 0 differ (the flash at
0x60000000 is left out of its destinations: a state load does not put the flash back, so the two runs of a case that
writes it differ whatever the natives do); `ccheck.py` full, care and photo with reloads and full with `--drop-cache-ram`:
everything the same. Frames 224..226 of the power-up: 3.22 -> 0.24 million; the wake-up's loading (10436..10437): 3.05 ->
0.13 million; 0x7958's small copies, 600 declined calls a frame there, are gone with it.

**Set L5 (12 November): long literals and a delay loop.** The LZ4 native also does a literal length of 15 (its length
bytes) and the literal way near the ends when the code's checks there pass (wildCopy8 for the literals; 210 sequences at a
wake-up, mostly long literals, 105000 instructions). And 0x37EA, a delay (it counts a stack word down from 0x90A: `ldr r1,
[sp]; subs r2, r1, #1; str r2, [sp]; bhs`, 2315 rounds of 4 instructions, ten times at a wake-up), is done at its loop head
0x37F2 for the rounds that go round again (at least 10; the round that leaves is the code's). Checked: the verify build
over the three paths and the full path with drop on, 0 mismatches (0x37F2 34710 / 34710 / 23140 rounds compared, the LZ4
native 33027 / 43413 / 24232 and 11494 / 14818 / 8904); `t_direct_lz.py` 9000 more cases, `t_direct_delay.py` (1500
cases: counts 0 to 0xFFFFFFFF, stacks at page ends, unaligned, on a missing page, in the picture unit, in fast RAM; budgets
1 to 3 million): 0 differ; `ccheck.py` full, care and photo with reloads and full with `--drop-cache-ram`: the same.
`NAT_MAX` 24, 21 used. What is left of the wake-up (0.60 million): 0x100516F4 (zlib's inflate_fast; 13000 a frame in the
power-up's loading), 0x1004E3AA, 0x3F08, 0x3982, the LZ4 sequences at the ends of each block; the alarm's wake-up adds
frame 47730 (0.95 million, the same before and after: 0x10003836, a ten-instruction lookup of one bit in a flag array at
0x30001FFA, 21300 calls, then 0x10004D72, 0x10004E02, 0x10000C34, 0x10001A86: the game's own catch-up after the alarm).

**Set L6 (12 November): the tick's unblock loop.** In the room nearly every tick (16.7 a frame) found a task due and the
lean xTaskIncrementTick native declined it: the unblock loop 0x5BFC..0x5C62 (the delayed list's head due: uxListRemove
0x4D1A of its state item, of its event item when that is in a list, the top ready priority raised, vListInsertEnd 0x4CD2
into its ready list, r6 = 1 when its priority is at or above the running task's) ran as code, about 1700 instructions a
frame. The native at 0x5BA2 is now one routine for every way but the tick count's wrap: the common way, the unblock loop and
the scheduler-suspended way (the pended-tick count). It goes as the firmware's own disassembly does, load by load and store
by store, each store made at once with the word it replaces noted (host address and old word, on the C stack), so a decline
puts them back in reverse order and nothing is left written; loads see the stores before them, so lists that meet the
stack, the variables or each other give what the code gives (no overlap checks are needed). The flags are those of the
last `cmp r0, #1` at 0x5C24 (C, V) and of a `movs r6, #1` after it (N, Z); r1..r3 and lr are what the last list call left;
r4..r8 and pc are read back from the pushed words. Declines (the code's own, nothing written): an IT block, any load or
store unaligned or not plain memory through the page cache (also a page that does not exist yet), the tick count wrapping
(the delayed lists' swap and 0x5AEC), more than 48 stores (3 or 4 tasks unblocked in one tick), the budget, a popped pc
that is an exception return or not Thumb. No statics; 392 bytes on the C stack on a 32-bit target (the noted stores), 192
more in the verify build (their guest addresses, for the log of final words; it puts the stores back after noting them). No
slow-path reads or writes and no page lookups beyond those of the code (room: 181.1 page lookups, 48.4 hardware writes and
73.1 reads a frame before and after). RV32 (-O2) code: `nat_tick` 235 instructions before, now `nat_tick` 400, `tk_ld` 46,
`tk_st` 62, `tk_remove` 92 (+365 instructions, about 1.4 KB; inlined, the helpers made it several times larger).
Checked: the verify build over the full, care and photo paths and the full path with drop on: 0 mismatches (0x5BA2 239991
/ 338417 / 306673 / 239991 calls compared, 0 cut into by an interrupt; before: 15016 / 24795); `t_direct_tick.py` (scratch
folder `agent_load3`; 27000 synthetic kernels over five seeds, 12000 of them on the landed code and 15000 on the same code
with its helpers inlined, then 12000 more with set L7's build and the routine returning to a BKPT so that the run stops
there and its cycles are compared directly (before that a spin at the return hid a wrong count unless an interrupt
came; the stack's page now exists, so the common stack place runs natively too): ready lists of 0..3 tasks at 8 priorities, a delayed list of
0..6 tasks sorted or not, half of them also on an event list with dummy items or on another list, list indexes anywhere,
equal and higher priorities than the running task, wake times at and around the tick count, 0 and 0xFFFFFFFF, the tick
count before its wrap and at it, next unblock time stale either way, scheduler suspended, yield pending; stacks at a page
end, unaligned, on a missing page, on the variables' page, over a list; the delayed list over the pushed words or on the
variables, next pointers to hardware, a missing page, the flash window or flash, wild priorities, an unaligned word; lr
not Thumb or an exception return; budgets 5 to 100000; a quarter with interrupts on and a delay stub in front so that a
SysTick lands in the routine): 0 differ, registers, flags, cycles, memory and machine state compared (the native ran 8222
times, about 2540 of them unblocking; a build that counted one instruction too few for an index removal and forgot the
priority store's: 2 of 600 differ, 7 of 300 with the BKPT return; with it 4004 runs, 1665 unblocking, 0 differ); `ccheck.py` full, care and photo with their reloads and full with `--drop-cache-ram`:
everything the same; every other native's calls, cycles and declines on the full path the same as after L5. On the full
path 0x5BA2 now runs 240550 times with none declined (15374 run, 225176 declined before). The room (frames 13000..14000):
22480 -> 20842 interpreted instructions a frame (0x5BA2 1139 and 0x4CD2 268 gone, 0x4D1A 666 -> 353); per call the native
replaces about 98 instructions.

**Set L7 (12 November): a sort.** 0x1004DAD4 is a gnome sort of r1 pointers at r0 by the word each points to (unsigned;
`i = 0; while (i < n - 1) { if (*p[i] > *p[i + 1]) { swap; if (i > 0) i--; } else i++; }`): in the room 1.3 calls a frame of
about 490 instructions (49 rounds), on the full path 18824 calls of 306 on average. The native does it whole from its entry
on a copy of the array on the C stack (keys that lie in the array itself are read from the copy, so they see the swaps as
the code's loads would), counts the instructions (4 + 3 at the end, 2 a round's test + 9, 12 or 14 for its body) and only
then writes: the five pushed words, and the array when anything moved. Registers and flags as at the pop: r1 = n - 1, r2 the
index, r3 the last p[i + 1] loaded, the flags of the last `cmp r2, r1`. Declines (nothing written): an IT block, more than
64 pointers, the array unaligned, across a page or not memory (not writable when a swap is made; a read-only array that is
already in order is fine), a key unaligned, not memory or among the pushed words, the pushed words unaligned, across a page
or not plain writable RAM, a return the core must make, the budget. Statics: none; 256 bytes on the C stack. RV32 (-O2):
`nat_sort` 258 + `srt_key` 64 instructions (about 1.3 KB). Slow-path accesses: none; page lookups in the room the same
(181.1 a frame). NAT_MAX 24, 22 used. Checked: the verify build over the full, care and photo paths and the full path with
drop on: 0 mismatches (18824 / 26339 / 23939 / 18824 calls compared, 6 and 2 cut into by an interrupt on care and photo;
every other native 0 as before); `t_direct_sort.py` (12000 cases: 0 to 70 pointers, counts 0, 1, negative, at and past 64;
keys random, few values, equal, sorted, reversed, inside the array, on the pushed words, unaligned, on a missing page, on
hardware, in the flash window, in flash; arrays at page ends, across a page, unaligned, on a missing page, in the flash
window, in fast RAM; stacks odd; lr not Thumb or an exception return; budgets 3 to 100000; a quarter with a SysTick landing
in the routine; returns to a BKPT so the cycles are compared): 0 differ, the native ran 1870 times; a build that counted one
instruction too few for a step back from index 1: 4 of 300 differ; `ccheck.py` full, care and photo with reloads and full
with `--drop-cache-ram`: everything the same; every other native's counts on the full path the same as after L6. The room:
20842 -> 20192 interpreted instructions a frame.

**Set L8 (12 November): the tree search that calls memcmp.** memcmp (0x7838) alone does not pay: its calls are short (on
the egg screen 327 a frame of about 24 instructions, two word rounds). About 95% of them come from 0x202E, a binary tree
search by a 12-byte key: push {r4-r6, lr}; the key (ldm r5 after mov r5, r0) is stored into the end node's key at
0x3000E5F0 (stm), r4 = the root [0x3000E600]; for each node memcmp(key, node + 8, 12) through 0x3632 (`movs r2, #12; b.w
0x7838`): 0 ends it, less goes to [node], more to [node + 4]; it returns the node, or 0 for the end node 0x3000E5E8. On
the egg screen 18.4 searches a frame of about 17 nodes (about 10500 instructions a frame with memcmp), in the room 4.4 of
about 6. The native does a whole search from the entry: per node the way memcmp goes (words with `rev` and an unsigned
compare when key and node + 8 are both aligned, else bytes two a round) gives its count (word mismatch at word j: 7(j+1) +
6 after its 4-instruction entry, all equal 26; bytes: 3 more at the entry, 10 a pair, the mismatch 4 or 8 into its pair, 2
to return) and r0..r3; registers and flags as at the pop (r1..r3 and lr = 0x2059 from the last memcmp, the flags of `cmp
r4, r0` at 0x205E), the stack words (202E's push and the last memcmp's push {r4, lr} below it), the stored key. Reads that
meet the stored key see it (the end node's own key is the usual case; a key that overlaps 0x3000E5F0 is read as memcmp
reads it after the stm). Declines (nothing written): an IT block, the key pointer unaligned (the ldm would fault), a key,
node key or child pointer not memory in one page or meeting the pushed words, the stored key or the stack not plain
writable RAM, more than 1024 nodes, a return the core must make, the budget (all 1810 declines on the full path, 3% of the
calls, were the budget: the run slice ends inside a search). Statics none; 40 bytes of buffers on the C stack. RV32
(-O2): `nat_tsearch` 373 + `ts_rd` 78 instructions (+454 with the table entry and dispatch, about 1.8 KB). Slow-path
accesses: none; room page lookups the same (181.1 a frame). NAT_MAX 24, 23 used. Checked: the verify build over the full,
care and photo paths and full with drop on: 0 mismatches (52208 / 84515 / 64935 / 52208 searches compared, 806 / 648 /
372 / 806 cut into by an interrupt); `t_direct_ts.py` (14000 cases: random trees of 0..40 nodes ordered by keys from
alphabets of 2, 3 and 256 values, equal keys, keys searched in the tree or not, key pointers in the end node's key or next
to it, on the stack, unaligned, at a page end; nodes aligned and not (the byte compares; 2000 cases with only unaligned
nodes), across a page, on a missing page, in fast RAM; child pointers to hardware, a missing page, the flash window,
unaligned, or making a cycle; stacks odd; lr odd; budgets 3 to 100000; a quarter with a SysTick landing in the routine;
returns to a BKPT): 0 differ, the native ran 2806 times; builds one instruction short for a byte mismatch in a pair's second
byte and for a word mismatch in the last word: 11 of 300 (byte cases) and 2 of 600 differ. A first version took the key
pointer from r5 instead of r0 (the verify build showed every search mismatched) and declined unaligned child pointers,
which left the byte compares untested; both fixed. `ccheck.py` full, care and photo with reloads and full with
`--drop-cache-ram`: everything the same; every other native's counts as after L7. The room: 20192 -> 19225 interpreted
instructions a frame; the egg screen (3060..3310): 37890 -> 27592.

**The catch-up after time off (12 November).** At every power-up with a save (a wake-up, or a cold start of a machine on a
flash in which the toy saved and switched itself off) the game runs its pet one second at a time from the time it saved to
the clock chip's time: 0x10003A16 calls 0x1000390E once per second off (it calls 0x100046B8, 0x10004D72, 0x10004E02 and
about 25 small routines; the flag-bit test 0x10003836 is 46 calls a second, 0x10001A86 tests flags 0x14, 0x15, 0x1A, 0x1B
7.7 times a second). Measured with a cold start from the full path's flash at frame 14400 (the toy off after its save),
the clock chip carried over (`pix_rtc_set`) and the clock moved on by 0 to 86400 s: the steps were exactly the seconds
moved on plus 6, about 1400 to 1600 instructions a second off (1425 from the difference between 1200 and 7200 s off), 100% busy at about 870 seconds
a frame (1.6 million instructions, 22 native calls a frame): 10 minutes off 1.6 million, an hour 4.5 million (3 frames), 6
hours 37 million (24 frames), a day 154 million (97 frames). On the board at 481 ns an instruction that is about 0.7 ms a
second off, 2.5 s an hour, 60 s a day (the real chip: about 1.6 s a day). The alarm wake-up's frame 47730 (0.95 million)
is this after 557 s off; the board's 1.5 million run at a cold start fits about 14 minutes between the toy's own save and
the clock it was restarted with. Without the clock chip's registers and offset (a new machine's chip reads the PC's
clock, about 4.9 years after the path's set-up date) the catch-up never ends in practice (2952 of the first 3000 frames
at 1.6 million, the title screen showing). A native for the whole step would be a transcription of the game's pet
logic over some 30 routines; of the small ones only 0x10001A86 with its four 0x10003836 calls (about 23% of a step's
instructions) is above a native call's cost.

**Set L9 (12 November): the catch-up step's flag test.** 0x10001A86 asks whether any of the flag bits 0x14, 0x15, 0x1A,
0x1B is set, each through 0x10003836 (push {r4, lr}; cmp r0, #0xA2; blo; r1 = byte [0x30001FFA + (r0 >> 3)] >> (r0 & 7);
r0 = r1 & 1; pop), stopping at the first set: push {r4, lr}; four times `movs r0, #bit; bl; cbnz` (cbz for the last); then
`movs r0, #1` or `#0`, `b 0x10001438`, `b 0x100011E2`, `pop {r4, pc}`: 1 + 13 a bit tested + 4 instructions (57 when none
is set, the usual case). The native reads the two flag bytes 0x30001FFC / 0x30001FFD and leaves r0 the answer, r1 the last
tested byte shifted, lr the last bl's return, the flags of the last `lsrs` (C; V 0 from the cmp) and `movs` (N, Z), both
pushes on the stack. Declines: an IT block, the four stack words unaligned, across a page, not plain writable RAM or
meeting the flag bytes, the flag bytes not memory, a return the core must make, the budget. In the catch-up it runs 7.7
times a second off; also at each power-off (about 1300 calls). Statics: an 8-byte table (read only); RV32 (-O2) `nat_flags4`
142 instructions (the core 22109 in all, +143). NAT_MAX 24 -> 28 (+160 bytes: 4 slots of 40), 24 used. Slow-path
accesses: none. Checked: the verify build over the full, care and photo paths and full with drop on: 0 mismatches (10031 /
2127 / 922 / 10031 calls compared); a cold start on the full path's flash at frame 14400 (the toy off after its save) with
the clock chip carried over and the clock moved on by 1200 and 7200 s, 900 frames (`m_coldcheck.py` in `agent_load3`):
the verify build 0 mismatches for every native (0x10001A86 11084 and 53009 calls compared), and natives on against off
in two machines side by side: pictures (888 and 565), registers, cycles, power, clock and sound at 30 checkpoints, then
flash, clock chip and every RAM page the same; `t_direct_flags.py` (8000 cases: random flag bytes, stacks at a page end,
unaligned, on a missing page, in fast RAM, over the flag bytes; lr odd; budgets around each length; a quarter with a
SysTick landing in the routine; returns to a BKPT): 0 differ, the native ran 1507 times; a build with the C flag of the
wrong bit: 19 of 300 differ; `ccheck.py` full, care and photo with reloads and full with `--drop-cache-ram`: everything
the same; every other native's counts as after L8. The catch-up: 1425 -> 1026 interpreted instructions a second off
(from the difference between the cold starts at 1200 and 7200 s), plus 7.7 native calls.

**Set L10 (12 November): the catch-up step's two timer loops.** 0x10004D72 goes through 22 words at 0x30001F68
(0x30001468 + 0xB00, 4 apart), 0x10004E02 through 18 at 0x30002010 (+ 0xBA8, 8 apart), once a second off each; a round
(`add.w p, base, i, lsl #s; ldr.w r0, [p, #off]; cbz r0; ...; adds i, #1; uxth i; cmp i, #lim; blo`) does nothing more when
the word is 0, which 20 of 22 and 16.4 of 18 are. One native kind at both loop heads (0x10004D7C, 0x10004E0C, reached by
the blo): the rounds whose word is 0, as many as fit, 7 instructions each, stopping at the head before a word that is not 0
(or not plain memory, or unaligned) or at the loop's exit (0x10004DC0, 0x10004E66) when the count reaches the limit. It
leaves p as of the last round, r0 = 0, the count, the flags of the last cmp. The first round of each loop is reached in
order (not intercepted); 3 calls a step. The verify build does one round a call (compared where the code next reaches
the head or the exit). Statics none; RV32 (-O2) `nat_zskip` 162 instructions (the core 22274). NAT_MAX 28, 26 used. Slow-path
accesses: none. Checked: the verify build over the full, care and photo paths and full with drop on: 0 mismatches
(0x10004D7C 19164 / 7075 / 3311 / 19164 rounds compared, 0x10004E0C 14662 / 5331 / 2586 / 14662); cold starts at 1200 and
7200 s off (`m_coldcheck.py`): verify 0 mismatches for every native (0x10004D7C 20833 and 80827, 0x10004E0C 16116 and 65359
rounds), natives on against off the same at all 30 checkpoints and in flash, clock chip and RAM; `t_direct_zskip.py`
(8000 cases: random words, start counts 0 to the limit and beyond, the base register unaligned, at a page end, on a
missing page, on hardware; budgets that stop the run inside the loop; a quarter with a SysTick landing in it): 0 differ, the
natives ran 6394 times; a build that left p one word on after 4 rounds: 10 of 300 differ; `ccheck.py` full, care and photo
with reloads and full with `--drop-cache-ram`: the same; every other native's counts as after L9. The catch-up: 1026 ->
780 interpreted instructions a second off, plus 7 calls of 0x10001A86's native and 3 of these.

**The catch-up depends on the toy's date.** 0x1004434C (3 calls a step) turns a date and time into seconds since 2021
through 0x10044262, which counts the days of every year from 2021 (0x100441C0, leap test) and of every month before the
date's month (0x100441E6, which copies the 24-byte table of month lengths at 0x1007A6B0 onto its stack with memcpy every
time). Called directly: 55 instructions for 1 January 2022, 276 for 15 June, 528 for 31 December 2022, 577 for 31 December
2025. The path's toy is at 1 January 2022, so the step measured here is the cheapest one; in December the same step would
cost about 1400 instructions more.

**Set L11 (12 November): dates into seconds.** 0x1004434C (six halfwords at r0: year, month, day, hour, minute, second
into seconds since 1 January 2021; 3 calls a second in the catch-up) is done whole from its entry: 0x10044262's loops over
the years from 2021 (0x100441C0's leap test: 8 instructions, 12 for a century year) and the months before the date's month
(0x100441E6 with its 24-byte table copy by memcpy 0x7A2C, 20 instructions, and the leap test for February), with every
register and flag as at the pop (r1 = days * 675, r2 = 675, r3, r12 and lr from the last call made: 0x100441E6's memcpy
leaves r3 the table's fifth word and r12 0; N Z of the last `muls`, C V of 0x10044262's `subs`) and the stack words the
calls leave (4434C's and 44262's pushes, and after a month loop the last 0x100441E6 push, the table copy and memcpy's
push, 88 bytes in all). Fields are not checked by the code and not by the native: month 0 and 1 count no months, 13 counts
twelve, day 0 gives the day before, hours and minutes of any value are multiplied out, years before 2021 count no years.
Declines: a month above 13 (the table index would reach past the table into the stack), the date odd, not memory in one
page or meeting the 88 bytes of stack, the stack unaligned, across a page or not plain writable RAM, the table not memory,
an IT block, a return the core must make, the budget (a year far past 2021 makes the year loop long). Statics none; RV32
(-O2) `nat_date` 329 instructions (the leap test inlined; the core 22606). NAT_MAX 28, 27 used. Slow-path accesses: none.
To measure at the board's date, `coldsave.py` (scratch folder `agent_load3`) makes a second saved-and-off flash: the full
path with the set-up's clock set to 12 November 2026 (A ten times on the month, eleven on the day, four on the year),
taken 120 frames after its second switch-off (frame 15096; the clock chip then reads 12 November 2026, 00:03). Checked:
the verify build over the full, care and photo paths and full with drop on: 0 mismatches (10077 / 8525 / 6865 / 10077
calls compared); cold starts on both saves at 1200 and 7200 s off: verify 0 mismatches for every native (0x1004434C 3925
and 21911 calls at 2022, 3907 and 21781 at 2026), natives on against off the same at all checkpoints and in flash, clock
chip and RAM; `t_direct_date.py` (16000 cases: dates in 2021..2040 in every month, month ends, 29 February in leap and
other years, 2000, 2100, 2400, years before 2021 and up to 65535, months 0 and 13 to 65535, days 0, 32 and 65535, hours,
minutes and seconds out of range; the date odd, at a page end, on a missing page, on the stack; stacks odd; lr odd; budgets
5 to 100000; a quarter with a SysTick landing in it; returns to a BKPT): 0 differ, the native ran 3211 times; a build one
instruction short in the century rule: 3 of 600 differ; `ccheck.py` full, care and photo with reloads and full with
`--drop-cache-ram`: the same; every other native's counts as after L10.

The catch-up, interpreted instructions a second off (from cold starts at 1200 and 7200 s), at the two toy dates:

| | 1 January 2022 | 12 November 2026 |
|---|---|---|
| after L8 | 1425 | 3415 |
| after L9 (flag test) | 1026 | 3017 |
| after L10 (timer loops) | 780 | 2770 |
| after L11 (dates) | 618 | 1132 |
| after L12 (seconds into a date) | 508 | 506 |
| after L13 (0x100048E4) | 417 | 415 |
| after L14 (two test chains) | 269 | 267 |
| after L17 (0x10004DC2) | 168 | 167 |
| after L18 (0x100037C8) | 134 | 133 |
| after L19 (0x100046B8) | 69 | 68 |

**Set L12 (12 November): seconds into a date.** 0x10044382 (r0 seconds since 1 January 2021 into the six halfwords at r1;
once a second in the catch-up) is done whole: days and the rest of the day, 0x10044214's year loop from 2021 (the leap
test) and month loop (0x100441E6 with its memcpy for every month passed: eleven in November), the struct's stores, then
0x100442FA's hour, minute and second; every register and flag as at its `bx lr` (r0 the second, r1 the struct, r2 60, r3
the minute, r12 0, N Z of `movs r2, #60`, C V of the `adds` that made the day), the 88 bytes of stack the calls leave.
Declines: the struct odd, not plain writable RAM in one page or meeting the stack words, the stack unaligned, across a page
or not plain writable RAM, the table not memory, an IT block, a return the core must make, the budget. Statics none;
RV32 (-O2) `nat_s2d` 372 instructions (the core 22969). NAT_MAX 28 -> 32 (+160 bytes), 28 used. Slow-path accesses: none.
Checked: the verify build over the full, care and photo paths and full with drop on: 0 mismatches (1791 / 646 / 301 /
1791 calls compared); cold starts on the 2022 and 2026 saves at 1200 and 7200 s off: verify 0 mismatches for every native
(0x10044382 1216 and 7205 calls at 2022, 1209 and 7166 at 2026), natives on against off the same at every checkpoint and in
flash, clock chip and RAM; `t_direct_s2d.py` (16000 cases: dates 2021..2040 at day, month and year ends and 29 February,
-1 and +1 second around them, 0, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF and random seconds; the struct odd, at a page end, on
a missing page, in the flash window, on the stack; stacks odd; lr odd; budgets 5 to 100000; a quarter with a SysTick
landing in it; returns to a BKPT): 0 differ, the native ran 2923 times; a build one instruction short before December: 4
of 600 differ; `ccheck.py` full, care and photo with reloads and full with `--drop-cache-ram`: the same; every other
native's counts as after L11. With it the step costs the same at both dates.

**The switch-off runs the same step.** At the toy's switch-off (after its settings are written) 0x10003B34 runs the
catch-up step forward from now (`bl 0x10045EE8; 0x1000390E(t, 1); t++`) until the pet's halfword at [[0x30000008] + 8]
becomes non-zero: a search for the next second at which something happens to the pet, whose length depends on the pet's
state (on the 2026 save's second switch-off, frame 14975: 429 seconds). That frame: 642000 instructions after L11, 373000
after L12 (870 a second searched).

**Two ways of counting a step.** The table above is the net cost of a second off: the difference between two cold starts,
in which the frames the catch-up displaces (the room's own work that does not run while the CPU is busy with it) are
subtracted. The step's own code, counted inside a busy frame (`m_stepprof.py`: all instructions of frames 60..70 of a cold
start at 86400 s, divided by the steps in them), was 890 instructions after L12 and 799 after L13; the switch-off search's
frame (2026 save, frame 14975, 429 seconds searched) 870 and 780 a second searched. So a searched second costs what a
caught-up second costs (its loop adds 9 and `0x10045EE8` 2); the catch-up only looks cheaper per second because it
displaces the room.

**Set L13 (12 November): flag 5 by the pet's stage.** 0x100048E4 (once a second in the catch-up and the switch-off search)
asks, by the pet's stage, whether flag 5 should be set for this second, and leaves when the flag already says so: four
calls of 0x10000C34 (the pet's record: [0x3000250C] when its first halfword is the id at 0x30001F42; else 0x10000024 would
make it), stage 2, 3 or 4 (flag 6 through 0x10003836, else the minute of day less 420 against 780, 840 or 900), stage 1
([0x30001F48] - 1800 below 300), then flag 5 through 0x10003836 compared with the answer. Done whole for that way (one
call for four 0x10000C34 calls and one or two 0x10003836 calls): every register and flag as at its pop (r0 = r4 = the
answer, r1 the flag byte shifted, r2 the day count, lr 0x10004985, the flags of `cmp r0, r4`), its push and the last
call's push below it. Declines: the record not cached, the flag to change (b.w 0x10003858), a word read not memory or
meeting the 24 bytes of stack, the stack unaligned, across a page or not plain writable RAM, an IT block, a return the
core must make, the budget. Statics none; RV32 (-O2) `nat_pet5` 273 + `p5_rd` 73 instructions (the core 23318). NAT_MAX
32, 29 used. Slow-path accesses: none. Checked: the verify build over the full, care and photo paths and full with drop
on: 0 mismatches (1786 / 645 / 301 / 1786 calls compared); cold starts on both saves at 1200 and 7200 s off: verify 0
mismatches for every native (0x100048E4 1214 / 7203 at 2022, 1217 / 7210 at 2026), natives on against off the same at every
checkpoint and in flash, clock chip and RAM; `t_direct_pet5.py` (16000 cases: the record cached or not, pointer 0, odd or
on a missing page, stages 0..6 and 65535, flags 5 and 6 either way, minutes of day at and around each limit, the stage 1
word around its window, stacks odd or over the record, lr odd, budgets 5 to 100000, a SysTick landing in it, returns to a
BKPT): 0 differ, the native ran 2654 times; a build one instruction short for stage 4: 4 of 600 differ; `ccheck.py` full,
care and photo with reloads and full with `--drop-cache-ram`: the same; every other native's counts as after L12. The
full path's phases were not measured again (only the alarm wake-up and the power-offs run this step).

**Set L14 (12 November): two chains of tests.** 0x10004996 and 0x10004A5C (each once a second in the catch-up and the
switch-off search) leave at the first of seven tests that holds: 0x10003C54 (bit 1 of the byte at [0x30000008]), the pet
record's word +0x14 (+0x18) being 0 (through 0x10000C34), 0x10000D76 (flag 2 clear and flag 5 set, through 0x10000D16 and
0x10003836), 0x10000E00 (the word at 0x30001F60), 0x10001A86, 0x1000217C (the word at 0x30001FBC above 0, its tail through
0x10001AC8, 0x100016F8, 0x10000FAA, 0x10000DEE), then 0x10003D02(0) (or (1)): the word at 0x30002010 (+8) above 0 with bit 0
of the byte after it clear. In the catch-up all of them fail and 0x10003D02 says 1, then the pop. One native kind at both
entries does that way whole (one call for seven calls and the four 0x10003836 calls of 0x10001A86, whose own native call
it saves): 153 instructions (142 with flag 2 set, one more at 0x10004A5C), every register and flag as at the pop (r0 1, r1
the word 0x10003D02 read, lr its return, the flags of `cmp r0, #0`), its push and, below it, 0x10001A86's push and its last
0x10003836 push. Any other way declines (nothing written), as do the record not cached, a word read not memory or meeting
the 32 bytes of stack, the stack unaligned, across a page or not plain writable RAM, an IT block, a return the core must
make, the budget. Statics none; RV32 (-O2) `nat_chain` 451 instructions (the core 23772). NAT_MAX 32, 31 used. Slow-path
accesses: none. Checked: the verify build over the full, care and photo paths and full with drop on: 0 mismatches
(0x10004996 1435 / 18 / 122 / 1435, 0x10004A5C 1435 / 472 / 122 / 1435 compared); cold starts on both saves at 1200 and
7200 s off: verify 0 mismatches for every native (0x10004996 1035 / 5813, 0x10004A5C 915 / 5359 at each date), natives
on against off the same at every checkpoint and in flash, clock chip and RAM; `t_direct_chain.py` (20000 cases: each test
made to hold now and then, the record cached or not, the timer word 0, negative or positive and its bit, pointers to a
missing page or odd, stacks odd or over the record, lr odd, budgets around the lengths, a SysTick landing in it, returns
to a BKPT): 0 differ, the natives ran 1906 times; the first version counted 0x10000D76's call one instruction short (the
verify build showed every call mismatched; the direct test on that build: 44 of 400 differ); `ccheck.py` full, care and
photo with reloads and full with `--drop-cache-ram`: the same; every other native's counts as after L13 but 0x10001A86's
(10032 -> 7162 calls: the chains now do two of its calls a second). The step's own code in a busy frame: 799 -> 643;
the switch-off search's frame (2026 save, 429 seconds): 334000 -> 252000 (587 a second searched).

**Set L15 (12 November): the host cost of the LZ4 and CRC-16 natives.** Measured with a timing build (`tscpatch.py` in
`agent_load3`: every native call timed with the PC's time-stamp counter, calls and declines apart; `m_tsc.py` over the
first 300 frames of a cold start on the 2026 save): before, the LZ4 native cost 3.4 ticks a charged cycle (about 460 a
sequence: 190 for the dry run, 45 for the range checks, 225 for the real run through the interpreter's loads and stores),
the CRC-16 0.44 (the bit loop); for scale, interpreting costs about 18 ticks an instruction there. Now:
* The CRC-16 takes a byte by a 256-entry table (`crc_tab`, 1 KB read only: for the low byte of crc ^ data, the xor, the
  number of 1s shifted out, which gives the byte's instruction count 63 + that, and the last bit tested, which is r6) when
  r4 is 0xA001 (always from the entry; from the head the bit loop stays for any other r4). 0.12 ticks a charged cycle.
* The LZ4 native finds its commonest sequence (a fast literal under 15 and the 18-byte match: 79% of a power-up's
  22665) from the token and the offset alone (`lz_quick`), builds the ranges the dry run would note and checks them with
  the same `lz_ok`, so that sequence needs no dry run; when its source, its writes (plain RAM) and its match each lie in
  one page, `lz_direct` does it on host memory: the 16 literal bytes by memcpy (lz_ok has shown they do not meet), the
  match a word at a time in the code's order, the frame's words, memcpy's registers and instruction count from
  `lz_memcpy` run on the source bytes alone (`dry` 2), the rest as `lz_seq` leaves that way. Other sequences, and the
  verify build, go as before. 2.1 ticks a charged cycle; the rest is mostly the other 21% of the sequences (about 800 ticks
  each: dry run and real run of the longer ways), then lz_quick (about 50) and lz_direct (about 115).
Declines: 0x10045B16's one a call is the end of a run slice (the next byte no longer fits the budget; no work is done
before it, about 45 ticks), 0x1005EA32's are sequences the native leaves to the code (the ends of the input or output, the
error ways) or the end of a slice, each after a dry run of that sequence (about 330 ticks). Checked: a cross-check build
(lz_direct on a copy, the memory put back, lz_seq, everything compared: registers, flags, count, the written bytes and the
frame) over cold starts on both saves and the full path to frame 11000: 53261 sequences, 0 differ, and over 3000 cases of
`t_direct_lz.py`: 18272 sequences, 0 differ; the verify build over the full, care and photo paths and full with drop on: 0
mismatches (counts as before); cold starts on both saves at 1200 and 7200 s off: verify 0 mismatches, natives on against
off the same; `t_direct_lz.py` 15000 cases and `t_direct_crc.py` 3000 cases on the machine build: 0 differ; `ccheck.py`
full, care and photo with reloads and full with `--drop-cache-ram`: the same; every native's counts on the full path the
same as after L14. RV32 (-O2): the core 24739 instructions (+967: `lz_quick` 148, `lz_direct` 221, memcpy's emulation now
a function of its own, used by both ways), `crc_tab` 1 KB read only; no new statics in RAM.

**Set L16 (12 November): no dry run for the other LZ4 sequences; the block loops by page.** `lz_pre` decides any other
LZ4 sequence (long literals with their length bytes, the general match, wildCopy8) from its token, length bytes and offset
alone, makes every check `lz_seq` makes before or between its stores (the ends of input and output, the offset's reach,
the length overflows, the 8-byte round limits), so the real run cannot stop half-way, and builds ranges that hold the dry
run's (each way's reads and writes, the rounds counted, the inc / dec tables for an offset under 8), checked by the same
`lz_ok`; a bound on its instructions stands in for the dry run's count against the budget. A cross-check build (the dry
run made as well and compared: way, count within the bound, ranges inside) over cold starts on both saves and 3000 cases
of `t_direct_lz.py`: 16013 sequences, 0 differ. The block natives (0x1FC, 0x7AF2, 0x7A34) now do the rounds that lie inside
one destination page (and for a copy one source page) at once: a memcpy into plain RAM, the non-zero words counted for a
page the machine drops, a fill pattern stored without the per-word mode test; the last round's words read for the
registers. Host cost, TSC ticks a charged cycle (`m_tsc.py`, first 300 frames of a cold start on the 2026 save):

| native | L14 | L15 | L16 |
|---|---|---|---|
| LZ4 0x1005EA32 / 0x1005EA30 | 3.3-3.6 / 3.3-3.4 | 2.0-2.3 / 2.3-2.5 | 1.85 / 1.8-1.9 |
| CRC-16 0x10045B16 / 0x10045B08 | 0.44 / 0.44 | 0.12 / 0.13 | 0.13 / 0.13 |
| memcpy 0x7A34 (drop off / on) | 15.6 / 16.0 | | 2.4 / 2.6 |
| memset 0x7AF2 (drop off / on) | 10.5 / 8.4 | | 1.3 / 1.7 |

Checked: the verify build over the full, care and photo paths and full with drop on: 0 mismatches (counts as before);
cold starts on both saves at 1200 and 7200 s off: verify 0 mismatches, natives on against off the same; `t_direct_lz.py`
10000 cases, `t_direct_blk.py` 4000 and `t_direct_blk_drop.py` 4000 on the machine build: 0 differ; `ccheck.py` full,
care and photo with reloads and full with `--drop-cache-ram`: the same; every native's counts as after L15. RV32 (-O2):
the core 25314 instructions (+575: `lz_pre` 439, `nat_block` 800 in all).

**Set L17 (12 November): the five tests for timers 0 and 1.** 0x10004DC2 (r0 a timer index; 1.6 times a second in the
catch-up and the switch-off search, from 0x10004E02's loop) answers, for index 0 or 1, whether any of 0x10003C54,
0x10000D76, 0x10000E00, 0x10001A86, 0x1000217C holds; in the catch-up none does. Done whole for that way, one call for
five calls and 0x10001A86's four 0x10003836 calls: 121 instructions (110 with flag 2 set, 2 more for index 1), r0 0, r1 the
flag byte 0x30001FFD shifted by 3, lr 0x10004DF9, N Z of `movs r0, #0`, C 1 V 0, its push and below it 0x10001A86's push and
its last 0x10003836 push. Declines: any test that holds, another index, a word read not memory or meeting the 24 bytes of
stack, the stack unaligned, across a page or not plain writable RAM, an IT block, a return the core must make, the budget.
Statics none; RV32 (-O2) `nat_chain2` 267 instructions (the core 25608). NAT_MAX 32 -> 40 (+320 bytes), 32 used.
Slow-path accesses: none. Checked: the verify build over the full, care and photo paths and full with drop on: 0
mismatches (2871 / 491 / 246 / 2871 calls compared); cold starts on both saves at 1200 and 7200 s off: verify 0 mismatches
for every native (0x10004DC2 1953 / 11188 at 2022, 1953 / 11182 at 2026), natives on against off the same, also with drop
on (a standing check from this set on, for the block natives' page spans and lz_direct, which the verify build does not
see); `t_direct_chain2.py` (20000 cases): 0 differ, the native ran 4557 times; `ccheck.py` full, care and photo with
reloads and full with `--drop-cache-ram`: the same; every other native's counts as after L16 but 0x10001A86's (7162 ->
4291 calls on the full path). The step's own code in a busy frame: 643 -> 539; the switch-off search's frame (2026 save,
429 seconds): 252000 -> 196000 (457 a second searched).

**Set L18 (12 November): a state halfword after three tests.** 0x100037C8 (r0 a state) is called from the step when a
flag says so (on the saves here once a second through most of a long catch-up, a few times in the first 20 minutes):
when none of 0x10000D76, 0x10001A86, 0x1000217C holds, the halfword at [0x30000008] + 8 takes r0 when r0 is 0, when the
halfword is 0, or when it is not below r0. Done whole for that way (one call for three calls and 0x10001A86's four
0x10003836 calls): 108 to 113 instructions (11 fewer with flag 2 set), the store, r0 the record pointer (or the halfword
when not stored), r1 the flag byte 0x30001FFD shifted by 3, lr 0x100037DF, the flags of `cmp r0, r4` (or of 0x1000217C's
cmp and movs), its push and below it 0x10001A86's push and last 0x10003836 push. Declines: any test that holds, a word read
not memory or meeting the 32 bytes of stack, the halfword not plain writable RAM or meeting them, the stack unaligned,
across a page or not plain writable RAM, an IT block, a return the core must make, the budget. RV32 (-O2) `nat_chain3`
340 instructions (the core 25952). NAT_MAX 40, 33 used. Checked: the verify build over the full, care and photo paths and
full with drop on: 0 mismatches (10 / 8 / 7 / 10 calls compared); cold starts on both saves at 1200, 7200 and 86400 s off:
verify 0 mismatches for every native (0x100037C8 3 / 3641 / 82885 at 2022, 3 / 3645 / 82890 at 2026), natives on
against off the same (also with drop on at 1200 s, and at 86400 s); `t_direct_chain3.py` (20000 cases: the state 0, small,
65535 and wide, the halfword 0, below, equal and above it, each test made to hold now and then, the pointer odd, on a
missing page or in the flash window, stacks odd, budgets around each length, a SysTick landing in it, returns to a BKPT):
0 differ, the native ran 5335 times; a build that skipped the store for an equal halfword: 13 of 600 differ; `ccheck.py`
full, care and photo with reloads and full with `--drop-cache-ram`: the same. (The native statistics scripts listed only
32 slots until now; `m_verify2.py` lists 40.) The step's own code in a busy frame: 539 -> 483.

**Set L19 (12 November): three timed events, and the date natives as helpers.** 0x100046B8 (r0 a time t, r1 a span; once a
second in the catch-up and the switch-off search) turns t + span into a date in its frame (0x10044382), then for the
three entries of the table at 0x100779DC (hour, minute, second, a handler at +8) that date at the entry's time into
seconds (0x1004434C), calling the handler when t < it <= t + span. In the catch-up no handler is due. The two date natives
are now done by shared helpers, `dt_s2d` and `dt_date` (sp, arguments, lr and r4..r10 given, the results in a struct; a
pass that only checks and computes, then one that stores), with `nat_s2d` and `nat_date` thin wrappers, so the new
native `nat_ev3` reuses them: one call for four (a check pass first, so a due handler declines with nothing written),
every register and flag as at its pop (r0..r3, r12 and lr as the last 0x1004434C left them, the flags of `cmp r4, #3`), its
push, its frame and the stack words the calls leave below it. The verify build notes each word once (a later store to
the same word replaces the earlier note). Declines: a handler due, either helper declining, the stack not one plain
writable page from 88 bytes below the frame to the push, the table not memory, an IT block, a return the core must make,
the budget. RV32 (-O2): `nat_ev3` 290, `dt_date` 346, `dt_s2d` 383, the wrappers 63 and 62 (the core 26398, +446). NAT_MAX
40, 34 used. Checked: the verify build over the full, care and photo paths and full with drop on: 0 mismatches (0x100046B8
1784 / 645 / 301 / 1784, 0x1004434C 4714 / 6590 / 5962 / 4714 compared); cold starts on both saves at 1200, 7200 and 86400
s off: verify 0 mismatches for every native (0x100046B8 1212 / 7188 / 86067 at 2022, 1186 / 7019 / 84050 at 2026), natives
on against off the same (also with drop on, and at 86400 s); `t_direct_ev3.py` (12000 cases: times in 2021..2040 at day,
month and year ends and around the table's times, spans 0, 1, a minute, an hour, a day and wide, stacks odd, lr odd,
budgets, a SysTick landing in it, returns to a BKPT): 0 differ, the native ran 1100 times; a build one instruction short on
the last round: 21 of 300 differ; the date natives' own tests on the helpers, `t_direct_date.py` and `t_direct_s2d.py`
(6000 cases each): 0 differ; `ccheck.py` full, care and photo with reloads and full with `--drop-cache-ram`: the same.
The step's own code in a busy frame: 483 -> 418; the switch-off search's frame (2026 save, 429 seconds): 196000 -> 169000
(394 a second searched).

**Set L20 (12 November): the tick native's loads and stores inlined.** Timed in the room (`m_tscroom.py`: frames
13000..14000 of the full path, a timing build), xTaskIncrementTick's native cost 580 to 650 TSC ticks a call (6 a charged
cycle; vTaskSwitchContext's 86), about 27 us on the board. About 30 of a call's word accesses go outside the variables'
and the ready lists' pages (the TCBs, their list items, the stack), so host pointers for those two pages alone changed
nothing (686 to 697 ticks, tried and not kept); what costs is the call into `tk_ld` / `tk_st` for every access. They are
now inlined (the same code: the page-cache test, the undo note for every store, so a decline still leaves nothing
written): 450 to 475 ticks a call. RV32 (-O2): `nat_tick` 400 -> 1404, `tk_remove` 92 -> 496, the two helpers gone (the core
26398 -> 27698, +1300, about 5 KB). Checked: the verify build over the full, care and photo paths and full with drop on:
0 mismatches (0x5BA2 239970 / 338412 / 306672 / 239970 compared); cold starts on both saves at 1200 and 7200 s off:
verify 0 mismatches for every native, natives on against off the same (also with drop on); `t_direct_tick.py` (12000
cases): 0 differ; the fault-injection build (an index removal one instruction short): 6 of 600 differ; `ccheck.py` full,
care and photo with reloads and full with `--drop-cache-ram`: the same; every native's counts on the full path as after
L19.

**Where this work lives (sets L6 to L20).** The landed code is `pc_core/arm_core.c`; each set's copy is in the scratch folder
`agent_load3` as `setL6` .. `setL20` (`base` is what L6 started from). The tests and scripts are there too: direct tests
`t_direct_tick.py`, `t_direct_sort.py`, `t_direct_ts.py` (with `t_ts_force.py` for the byte compares), `t_direct_flags.py`,
`t_direct_zskip.py`, `t_direct_date.py`, `t_direct_s2d.py`, `t_direct_pet5.py`, `t_direct_chain.py`, `t_direct_chain2.py`,
`t_direct_chain3.py`, `t_direct_ev3.py` (all: DLL, cases, seed; natives on against off from one state, returns to a BKPT so
the cycles count, a SysTick landing in the routine), and the earlier `t_direct_lz.py` (`agent_load2`), `t_direct_crc.py`,
`t_direct_blk.py` (`agent_load`), `t_direct_blk_drop.py` (`agent_load2`); `runset.sh DIR TAG OUT` runs the standing set
(the verify build on the four paths, cold starts on both saves at 1200 and 7200 s off in the verify build and natives on
against off, also with drop on, `ccheck.py` four ways, native counts, the catch-up per second and the switch-off search);
`coldsave.py` makes the two saved-and-off flashes (`2022`: the full path at frame 14400; `2026`: the set-up's clock at 12
November 2026); `m_coldcheck.py`, `m_cold5.py` (instructions a second off), `m_colddiff.py`, `m_stepprof.py` (a step in a
busy frame), `m_off26.py` (the switch-off search), `m_stretch.py` (sustained stretches), `m_hot.py`, `m_room_counts.py`;
`tscpatch.py` with `m_tsc.py` / `m_tscroom.py` (host cost per native); `m_verify2.py` (the verify build over a path, 40
slots). In this README: the per-date table of the catch-up and the notes Set L6 .. Set L20 under "The heavy phases",
the catch-up note after Set L8, the phase table's columns up to L12. Builds in `agent_load3/w*` that were not landed:
`w21` (lean 0x729E / 0xA514 runner: no gain on the PC), `w22` (two-page host pointers in the tick: no gain).

**Menu transitions, and set L21 (12 November).** Measured on the care path with the measuring build (`m_trans.py`,
`m_frameprof.py` in `agent_load3`): the game draws at 30 frames a second (frames of about 30000 and 10000 to 28000
interpreted alternate); a transition has one or two heavy frames. Before L21, interpreted instructions in the heaviest
frames: room -> STATUS 106000 to 113000 (then fade frames of 45000 to 49000), STATUS -> FEED 36000, FEED -> FRIDGE 53000
and 81000 (and in the first of them 1.5 million cycles charged to the CRC-16 and LZ4 natives: the fridge's resources
loaded from flash), FRIDGE -> MILK 87000, the eating scene 63000 to 71000, FRIDGE -> FEED 80000 and 105000 (loading again),
FEED -> room 88000, STATUS -> TAMA STATS 105000 (loading), STATUS -> room 90000. Two simple loops were among the largest:
0x1004E0CE's search of the 32-byte object list for the entry with two halfwords (10400 instructions a call, a quarter of
leaving a menu and up to 43% of the food list) and 0x1004E3AA's pass over the list for the entries whose word +0x2C is
set (32500 instructions a call, a quarter of opening the fridge). Set L21: one native kind at both loop heads (0x1004E0E2,
0x1004E3C6, reached by their bgt), the rounds that go round again, as many as fit (8 instructions a round, 11 when the
first halfword matches), stopping at the head before the round that finds the entry or whose word is set, before an
entry not memory in one page, and before the round that leaves the loop. After it: FEED -> FRIDGE 81000 (the 53000 frame
gone), FRIDGE -> MILK 73000, the eating scene 36000 to 44000, FRIDGE -> FEED 56000 and 105000, FEED -> room 67500, STATUS
-> TAMA STATS 72000, STATUS -> room 69000; room -> STATUS unchanged at 106000 to 113000. What is left in those frames is
the scene rebuild: 0x1004C224 walks the scene tree (49 to 65 nodes, recursive), each node with seven calls of
0x1004D616 (28 instructions on the common way: 15 to 17% of the frame) and 0x1004D2C2, 0x1004D330, 0x1004D3CE; and the
object updates 0x26A2, 0x1004CB80, 0x1004BEE8, 0x2224, 0x1004C370 (flat). RV32 (-O2) `nat_scan` 260 instructions (the core
27961); NAT_MAX 40, 36 used. Checked: the verify build over the full, care and photo paths and full with drop on: 0
mismatches (0x1004E0E2 89660 / 123287 / 92314 / 89660, 0x1004E3C6 14179 / 36465 / 22281 / 14179 rounds compared); cold
starts on both saves (verify 0 mismatches, natives on against off the same, also with drop on); `t_direct_scan.py`
(16000 cases: lists of 1 to 130 entries, the keys matching one, both or neither halfword, words set now and then, start
indexes anywhere, counts beyond the list, 0 and negative, bases odd, at a page end, on a missing page, on hardware,
budgets that stop it inside, a SysTick landing in it): 0 differ, the natives ran 8087 times; a build one instruction short
for a half match: 19 of 600 differ; `ccheck.py` full, care and photo with reloads and full with `--drop-cache-ram`: the
same; every other native's counts as after L20.

**Set L22 (12 November): the scene tree's node.** One native at 0x1004C26C in 0x1004C224 (reached by the recursive
call's return or the branch around it) for a node's seven calls of 0x1004D616 (`mov r1, r8; add.w r0, r4, #off; bl`, the
items at r4 + 0x18 to + 0x108, 0x28 apart) when all seven take its common way (the item's bytes +1 and +0 both 0: item
+0x20 = item +0x14, item +0x24 = r8): 217 instructions, the items' stores, the last call's 48 stack bytes, r0 to r3, lr,
N and Z of the last adds (C and V 0), pc 0x1004C2B2. It declines for any item another way, items not plain RAM in one page
or meeting the stack bytes, the stack unaligned or across a page, an IT block, the budget. 0x1004D2C2, 0x1004D330,
0x1004D3CE and the 24-byte memcpy before the recursion stay with the code. Also: the tree search 0x202E (L8) declined
whenever a node's 12-byte key crossed into the next page; its reads may now cross when both pages are in the same area.
Heaviest interpreted frames (care path), L21 -> L22: room -> STATUS 113000 -> 99000 and 106000 -> 96000 (twice), its
fade frames 45000-49000 -> 41000-46000; STATUS -> FEED 36000 -> under 34000; FEED -> FRIDGE 81000 -> 78000; FRIDGE ->
MILK 73000 -> 62700; eating 44000 / 36000 unchanged; FRIDGE -> FEED 56000 + 105000 -> 47700 + 91400; FEED -> room 67500
unchanged; STATUS -> TAMA STATS 72000 -> 69000; the second FRIDGE -> FEED 55000 + 109000 -> 47000 + 95000; STATUS ->
room 69000 unchanged. The fade frames are not the rebuild: 0x26A2 17%, 0x1784 (a loop over 16 entries calling memcmp)
8%, memcmp, then 0x1004C370, 0x1004EDC2, 0x10050DAE; no small native takes them under 34000 without 0x26A2. RV32 (-O2)
`nat_node7` 181 instructions (the core 28205); NAT_MAX 40, 37 used. Checked: the verify build over full, care, photo
and full with drop on: 0 mismatches (0x1004C26C 386 / 1630 / 726 / 386 compared, 0x202E 85999 on care); cold starts on
both saves (verify 0 mismatches, natives on against off the same, also with drop on); `t_direct_node7.py` (16000 cases:
items on and off the common way, bases odd, at a page end, missing, the stack beside them, budgets 1 to 217 and more,
SysTicks landing in it): the native ran 2107 times; 3 cases differ, and they differ the same with the natives off in both
runs (the code after the node writes through random pointers to memory a state load does not put back), so they are the
test's; a build with r3 wrong: 2 of 300 differ; `t_direct_ts.py` 6000 and `t_ts_force.py` 2000: 0 differ; `ccheck.py`
full, care and photo with reloads and full with `--drop-cache-ram`: the same.

**Set L23 (12 November): LZ4's other sequences on host memory.** On the fridge's loading frames (13308 +26 to +28, 2.05
million LZ4 cycles) 11741 sequences went the L15 direct way (1.42 million cycles) and 2748 through `lz_pre` and then
`lz_seq` one instruction at a time (615000 cycles); of those, wildCopy8 was only 145000 cycles, the rest the fixed part
of each sequence (the fast 16 literals, LZ4_readLE16, the match's length bytes, offsets under 8). Set L23: `lz_direct2`
takes every sequence `lz_pre` accepts (the fast 16 or the long literals by wildCopy8, then the general match: length bytes,
inc32 / dec32 for offsets under 8, wildCopy8) on host memory when lz_pre's three ranges (source, the output the match reads,
the writes: plain RAM) each lie in one page: the stores in the code's order and grain (a word at a time where a match meets
its own output, memcpy where nothing meets), the frame's words, registers, flags and count as `lz_seq` leaves them; and
`lz_seq`'s own wildCopy8 runs a stretch at a time on host pages when it does go the long way. The machine's build only (the
verify build does one sequence through `lz_seq`). Host ticks per charged LZ4 cycle (timing build, best of four runs, before
-> after): fridge 13308 1.77 -> 1.46, eating 13534 / 13887 1.92 / 1.94 -> 1.65 / 1.67, TAMA STATS 14632 2.14 -> 1.60,
FRIDGE -> FEED 14805 2.30 -> 1.53, but 14353 1.85 -> 1.96 (all four runs). RV32 (-O2) `lz_direct2` 586, `lz_wild` 697
instructions (the core 28943). Checked: the verify build (full, care, photo, full with drop on: 0 mismatches, 0x1005EA32
33027 / 43413 / 24232 / 33027 compared); cold starts on both saves (verify, on against off, also with drop on); the LZ4
direct test (`t_direct_lz.py` in `agent_load3`, 9000 cases plus 12000 with `FOCUS=1`: long literals, offsets under 8,
long matches, output pages there, budgets that stop it inside): 0 differ; with a count one high in `lz_direct2` 27 of 400
differ; `ccheck.py` full, care, photo with reloads and full with `--drop-cache-ram`: the same.

**The park trip, and set L24 (12 November).** The care path's pet is a baby and cannot go out. A pet that can: the 2026
cold-start save (`coldsave.py`) with the clock moved on 15 hours (54000 s): the catch-up grows it into a child (an
evolution at wake-up, the toy's clock at 15:04), but it is sick (a skull; FEED, PARTY, ITEM BOX and GO OUT then ignore B):
MEDICINE (the tenth menu page, shown only while it is sick) twice cures it. A day on instead (140400 s) finds it dead
without care. The trip, `m_park.py` in `agent_load3` (a fourth path, no ccheck reference; natives on against off in two
machines and the verify build, both now in the standing checks): 3000 frames, MEDICINE twice, GO OUT (the sixth page),
PARK (fourth in its list), the walk through town, the park and its meeting (a conversation), the game brings the pet
home, the friend cards, SAVE FAVORITE? left to time out, the room until the toy switches itself off (frame 12636).
Interpreted instructions a frame (60 a second), L23: room 15100, menu to GO OUT 21000, town walk 13700, the park's meeting
21800, after it 14700, friend cards 22700, SAVE FAVORITE? 16800, room 14700; frames over 34000: one-off loading frames
(CRC-16 about 1.37 million cycles and LZ4 0.1 to 0.2 million: at 4931, 5519, 5810, 9668-9670, 10760; up to 84000
interpreted), the menu's first page (85000), every 45th frame of the meeting (36000 to 39000), and the switch-off (7
frames of 260000 and 1.34 million native cycles: the switch-off search). Nothing stays over 34000; the heavier stretches
are about 1.4 times the room. Top routines there: 0x26A2 10 to 11%, 0x1784's bucket (0x17EA) 4 to 6%, 0x1004D616 (its
other ways) 5 to 6%, 0x1004EDC2 3 to 4%, then the FreeRTOS critical sections and lists (0x4E12, 0x4E4A, 0x5C64, 0x4CEA,
0x5D5C: 50 a frame) and a flat tail. Set L24: `nat_pcache` at 0x17EA (boot ROM), the look-up in a 16-entry cache of
palettes (44-byte entries at 0x30003158; the request at 0x300054D8: type, byte, pointer), done whole when an entry
matches: the rounds, each memcmp (0x7838, modelled as in 0x202E's native), the 40 pushed bytes and memcmp's push, r0 to
r3, lr 0x185F, flags, the return. Declines: the type above 1, no entry matching (the code then fills one), the stack, table,
request or data not memory in one page or meeting the stack bytes, an IT block, a return the core must make, the budget.
After it: menu 20300, meeting 20900 (frames over 34000 35 -> 23), friend cards 22300, SAVE FAVORITE? 16300. RV32 (-O2)
`nat_pcache` 341 instructions (the core 29287); NAT_MAX 40, 38 used. Checked: verify (full, care, photo, full with drop,
the park trip: 0 mismatches, 0x17EA 20750 / 36874 / 35398 / 20750 / 25882 compared), cold starts on both saves (verify,
on against off, also drop on), the park trip on against off (469 checkpoints, also drop on), `t_direct_pcache.py` 9000
cases (the native ran 1254 times): 0 differ, a build one instruction off for the fourth entry: 14 of 400 differ;
`ccheck.py` full, care, photo with reloads and full with `--drop-cache-ram`: the same.

**The paths at 75 frames a second (12 November).** A frame is now 1,280,000 cycles, so ccheck's paths, written at 60, no
longer pressed where they did. Retimed by the screens (`agent_load3/e_align.py`): each press waits until the screen it
was made on at 60 appears, then stays as long again in seconds as that screen had stood; plain waits at the ends are
times 1.25. Every press found its screen in order on all three paths. `START` is 529; the new FULL, CARE and PHOTO and
the reload frames at 75 (with what they catch and the old frames) are in `ccheck.py`. The full path switches off and on at
9425 / 11601 as it did at 60 (8670 / 10411), then off at 15937 (14273), on at 59234, off at 61613; the care path off at
19459 and on at 21004 (18611 / 19847, as before); the photo path's encodes at 12266-12271, 15575-15580 and 18559-18564.
The cold-start saves are made again at 75 (`coldsave.py`, `v30/save_KIND_75.pkl`: the second switch-off + 150 frames;
the same toy dates and times). The park trip (`m_park.py`) at 75: MEDICINE three times (at 75 the third dose cures it;
at 60 the second did), GO OUT, PARK; 19136 frames. `tr_cov.py` indexes FULL by position (`[:35]`, `[:36]`): at 75
FULL has one token fewer before the hatching presses (the plain 600 before the egg-screen shutter is folded into the
press before it), so those indexes would need one less. Checked at 75 on pc_core (L24): the verify build on full, care,
photo, full with drop on and the park trip (also with drop on): 0 mismatches; cold starts on both saves at 1200 and 7200
s (1125 frames), natives on against off with and without drop: the same (RAM, flash, clock chip); the park trip on
against off: 638 checkpoints the same, also with drop on; `ccheck.py` full (2292 checkpoints), care (931), photo (800)
with reloads and full with `--drop-cache-ram`: pictures, state, sound and flash the same; `t_lazy.py` on the three paths:
0 pictures different.

**Stretches at 75, and set L25 (12 November).** The board's frame is now 13.3 ms: about 27,000 interpreted a frame with
pictures on the other processor. Per-frame counts at 75 (`m_frames.py`, `m_stretch.py` with 27000 and 30-frame windows):
nothing outside the camera and shutter stretches (and the cold start's catch-up and the switch-offs) stays over 27,000.
Measured at 75 (L24): room 17,600 a frame (busiest second 17,600); the egg screen (full path steps 23 to 28) 20,500 (its
busiest second 25,900; 722 of its 2152 frames over 27,000, the light ones between); the menus 20,000 to 21,500; the park
trip's menus and friend cards at most 23,100 in a second. The egg screen's top routine is new: 0x1006AF84 (12%), a ramp
written into two of the picture unit's line tables every frame (128 rounds). Set L25: `nat_ramp` at 0x1006AF84 does it
whole (the stores in order through the core's halfword store, so noted pages are noted as the code's stores would be,
the pushed words, r0 and r1, flags, the return); it declines for a count over 4096, a pointer pair outside the unit's
memory, the stack, an IT block, a return the core must make, the budget. The egg screen after it: 18,050 a frame, busiest
second 23,400. RV32 (-O2) `nat_ramp` 307 instructions (the core 29597); NAT_MAX 40, 39 used. Checked at 75: verify on
full, care, photo, full with drop on and the park trip (0x1006AF84 4864 / 5984 / 8272 / 4864 compared): 0 mismatches;
cold starts (verify, on against off, also drop on) and the park trip on against off: the same; `t_direct_ramp.py` 6000
cases (the native ran 1045 times): 0 differ, a build one instruction off for kind 1: 9 of 400 differ; `ccheck.py` four
ways and `t_lazy.py` on the three paths: the same.

**The games, the rocket game, and set L26 (12 November).** The games are in GO OUT > ARCADE (third in its list): two a
day by a theme that turns daily (12 Nov SPORTS: PING-PONG, FOOTBALL; 13 Nov LEISURE: COFFEE CUP, BALLOONS; 14 Nov NATURE:
FRUIT FALL, ROCKET). On the PC the date is moved on in SETTINGS > TIME (the day field; the pet does not age from it).
The rocket game: READY, GO, B pressed fast fills a gauge, take-off, flight (A and C steer, balloons), a parachute, the
landing, + G. Path `m_park.py` with `PIXPATH=rocket` (the 2026 save on 15 hours, MEDICINE three times, the date on 2 days,
GO OUT > ARCADE > ROCKET, 30 B presses, A / C, 14626 frames); natives on against off and the verify build in the standing
checks. At 75 (L25), interpreted a frame (mean / busiest second / equivalent): arcade 14,300 / 15,300 / 17,600; the
mashing 20,100 / 20,700 / 23,700; the take-off and first flight 25,600 / 30,200 / 29,600 (39 to 41 frames a second over
27,000); flight 19,400; loading frames at the start (127,000 interpreted, 1.9 million native cycles) and the landing.
Picture waits (a picture begun after every frame, drawn after the next): 22 in 3626 frames. Top in the take-off:
0x1004D616 12% (108 calls a frame, 97% on its common way, from callers other than the node block), 0x26A2 8%,
0x10049DB0 6%. Set L26: `nat_d616` at 0x1004D616 for that common way on its own (NAT_MAX 40 -> 48): 28 instructions, the
item's two stores, the 48 stack bytes, r0 to r3, flags, the return; declines as the node native. After it (L26): mashing
18,400 / 19,000; take-off 22,700 / 26,900 / 28,000; flight 17,700; arcade 13,900. RV32 (-O2) `nat_d616` 140 instructions
(the core 29740); 40 of 48 used. Checked at 75: verify on full, care, photo, full with drop on, the park trip and the
rocket game (0x1004D616 667658 / 818479 / 576404 / 667658 / 665176 / 742021 compared): 0 mismatches; cold starts, the
park trip and the rocket game on against off (also drop on): the same; `t_direct_d616.py` 6400 cases (the native ran
2990 times): 0 differ, a build with r3 wrong for odd values: 43 of 300 differ; `ccheck.py` four ways and `t_lazy.py` on
the three paths: the same.

**The sound step without 64-bit divisions (12 November).** On the board a sounding note cost about 2 us a sample in
`pix_audio.c` (1.3 to 1.4 ms a frame): each sample took about seven 64-bit divisions (two in `high()`, the quotient and
remainder of the part, three more for its 32 fraction bits). Now `high()` keeps the last position (whole periods and the
rest), so a sample's start is the last one's end and its end a step on (a division only when the wave or the position
jumps); the fraction bits are made only for a sample with a change of note inside (rare); and the part's quotient (at
most about AMP) is estimated in single precision and made exact from its remainder in whole steps. The samples are
bit for bit the same: `ccheck.py` full, care, photo with reloads and full with `--drop-cache-ram` (0 of 43277381 /
16326863 / 14261250 samples differ), and the old and new step side by side on the rocket game at 48000, 44100 and 22050
samples a second and on the park trip at 48000 (`agent_load3/t_audio_cmp.py`: every frame's samples the same).

**The display's blanking bit, and DMA channels 0 and 1 (12 November).** CONNECT > DOWNLOAD, PLAYDATE > INVITE and GIFTS >
RECEIVE hung for good on B (no button, no switch-off). Each first switches the CPU clock (0x10047CF8), which waits for a
frame edge on display +0xB4 bit 1 (`while (bit) ; while (!bit) ;`) with the frame interrupt on; the model raised the flag
and the interrupt together, the handler cleared the flag at once, and the bit was never seen. Now a read of +0xB4 also
shows the blanking: bit 1 up through the last sixteenth of every frame, whatever the handler cleared (the stored flag is
as before; `pixhw.Display.blank`, `hw_disp_blank` in pix_machine.c: only up inside the frame's run, so not machine state).
Past that, each of the three opens the camera view to read a code: the camera's lines go to its DRAM buffer and DMA
channel 0 copies them on in 0x1400-byte pieces (0x10046F30 -> 0x10050584, which waits on the channel's busy bit with no
time-out); nothing modelled that channel, so the copy never ended, and with the camera's line interrupt (11) on the
handler chain ran with an unset pointer and the core stopped. Now DMA channels 0 and 1 (0x40020000, 0x40020010; the
firmware's table at 0x1007175C) are modelled: +0 destination, +4 length in bytes, +8 control (bit 0 start, reads 1
while busy; bit 1 a mode; bits 24:16 the burst), +0xC source; a start copies at once and is done (`pixhw.Dma`,
`dma_wr` in pix_hw.c; an address that is not memory reads as zeros and is not written). No machine-state change. With no
code in front of the camera (the test picture) nothing is read: C leaves each of the three (back to the CONNECT list,
then the room), and left alone the camera view stays until the toy's usual idle switch-off (DOWNLOAD: off at frame
14499, about 90 s after B). These are camera code readers, not the infrared link. Checked: old against new side by side
on full, care and photo (the photo path's camera view and shutters use the same capture block): 0 differences; the
paths DOWNLOAD, INVITE, RECEIVE in `m_park.py` (1500 frames of camera view, C three times) natives on against off and
the verify build; the standing set at 75. PHONE > SOCIAL with one photo shows a "025~001" badge on an empty page and
returns by itself (C at once); the page is presumably meant to show QR codes that are not drawn.

The ESP32 port still needs: the board program around it (flash pages from the card, PSRAM pages, the display, touch to buttons,
sound out through the codec, writing back changed flash pages, frame pacing, the time from the board's clock), saving and loading
the machine's state (it is all in `PixState` and the ARM core's `cpu`, but holds page pointers that would need translating), and a
measurement of the interpreter's speed there.

### A picture in two steps (12 November)

On the board the toy's frames and its pictures used to share one processor core: a picture cost about 6 ms between two frames, and
when the toy was behind the pictures were the first thing dropped (the fade when a menu opens never showed). Now a picture is made
in two steps, so the drawing can run on the board's other core while the toy's next frame runs:

* `pix_picture_begin()`, on the machine's thread: copies the picture unit's memory (only the 4 KB pages written since the last copy)
  and the six display registers, decodes the sprite table, and notes every page of the program's memory the drawing can read: the
  whole data of every sprite that is on, and the bitmap's lines (`ppu_prepare`). About 0.8 ms on the board.
* `pix_picture_finish565(out)`, on any thread: draws from the copy and those pages and changes nothing of the machine's
  (`ppu_render`). About 3.8 ms on the board's core 0 in the room.

Between the two the picture is "in flight". Everything that can change what a picture is made of already went through
`pic_changed()` (the first write into a noted page, a new page among them, a flash write, pages given back): that now first calls
`PixHost.picture_wait`, which returns only when the drawing is done. So a picture is always of one moment, the one its first step
saw. Writes to the picture unit's own memory do not wait (the picture has its copy). `pix_picture565()` is the two steps in one, and
`pix_picture_same()` speaks of the picture begun. `ppu_row565` (the panel read back for a photo) waits too: it uses the same scratch.

What changed for a host that does not use the two steps: a picture now notes all of every sprite's data, not only the rows it drew,
so `pix_picture_same()` says "not the same" a little more often (full path: 3,713 new pictures instead of 1,993; never a wrong one).

Checked with `t_lazy.py <dll> <path> [every] [late]`: two copies of the machine run a scripted path; one draws every frame's picture
at once, the other begins a picture and draws it one to three frames later, or at the moment the machine has to wait for it (the
PC host's `pixpc_lazy_begin` / `pixpc_lazy_take`). Every late picture must equal the one drawn at once, the two machines must stay
identical, and no drawing may read a page its first step did not note (`PIX_STAT_PICTURE_MISSES`). About 139,000 late pictures over
the three paths and several timings, also with `pix_drop_cache_ram`: none different, no misses. `ccheck.py` is unchanged by it on all
three paths and with `--drop-cache-ram`. On the PC the machine had to wait for 5-36% of the late pictures, depending on the path; on
the board, where the drawing is done 4 ms after it starts, the room showed no waits at all.

On the board (pix.ino, "pictures drawn on the other processor core"): a task on core 0 does the second step and hands the picture to
the display task. Normal running flat out in the room went from about 1.06x real time (when a picture cost 6 ms between frames) to
1.80x. Its status lines count the pictures, the waits and the pages drawn without a note.

### The frame rate (12 November)

The game is paced by the picture unit's frame interrupt (it draws on every second frame; scenes last a fixed number of frames), and
the sound and the clock by timers, so a wrong frame rate makes every animation and scene uniformly slow or fast while beeps, music
and the clock stay right. That is what the owner saw beside a real Pix: "going to the park seems a bit slow", with the board holding
its 60 frames a second throughout (board log).

Measured from a phone video of both toys side by side (`IMG_4850.mov`, 29 frames a second, frame times from ffmpeg's `showinfo`):

* The real toy's baby refuses milk (FEED > FRIDGE > MILK when it is full): the kitchen scene is on its screen for 88 video frames,
  3.035 s from its first frame to the first frame of the MILK page after it. In the emulator the same scene lasts 228 frames
  (feed the care path's baby MILK four times: three scenes of 318 frames in which it drinks, then 228-frame refusals, always).
  228 / 3.035 = 75.1 frames a second (one video frame either way: 74.3 to 76.0).
* The control, in the same video: the board, then at 60 frames a second, shows its pet eating (the 318-frame scene) for 152 video
  frames, 5.24 s; 318 / 60 = 5.30 s.
* The fade from the room to the menu, 9 emulator frames from its first step to the page, takes about 3 video frames (0.10 s) on the
  real toy: 0.12 s at 75, 0.15 s at 60.

75 Hz is 1,280,000 cycles of the 96 MHz clock a frame. With both machines at 75, `ccheck.py` finds them the same on all three paths
(pictures, state, sound, flash), but the paths' scripts were timed for 60: waits that depend on real time (the 25 s to the toy's
switch-off, sounds) now fall on other frames, so the toy switches off at other points than the frame numbers earlier sections give.

On the board (240 MHz): the room holds 75 frames a second with a frame of 8.3 ms on average against 13.3 ms; flat out 115 frames a
second, 1.54 times real time (it was 1.8 times at 60).

### EXPLORE and the camera's colour conversion (12 November, evening)

GO OUT > EXPLORE (first in its list) is the camera view with the pet, and after a while a friend, walking in front of it: PLEASE
WAIT while the camera starts, then 15 camera frames a second through the scaler, 192 x 144 from 320 x 240, in strips of 8 lines
(3072 bytes to 0x180028C0 and 0x180034C0 in turn). On the board it was far below real time, and no instruction count showed why:
the game's code is light there (16,700 interpreted a frame at 75, under the room's 17,600; frames of 27,000 to 34,000 alternate
with light ones). The cost was in the hardware model. `pix_hw.c` did the scaler's conversion (`pixhw._yuv565`: numpy float32) as
float32 arithmetic emulated in 64-bit integers: five roundings a pixel, each a loop of 64-bit shifts to find the top bit, and a
64-bit division a pixel for the input column. On the PC that made a camera-view frame 800 us of host time against the room's 80;
on a 32-bit chip it is a few thousand instructions a pixel, 27,648 pixels a camera frame.

Now the conversion is tables that give the same result for every input. With y a whole number, red and blue are exactly
clip(y + floor(k c)) for all y and c. Green is clip(y + floor(-0.344 cb - 0.714 cr)) except for 38 (cb, cr) pairs whose sum lies so
near a whole number that float32's rounding decides, differently from y to y (2,546 of the 2^24 inputs): those pairs have their
green listed for every y. `gen_yuv.py` makes `pc_core/pix_yuv_tab.h` (two 256-entry offsets, two 256-entry green terms in 2^-16,
the 38 pairs, three 768-entry clip tables that hold the 5/6/5 bits in place) and checks it against numpy float32 for all 2^24
inputs before writing. In `pix_hw.c` the chroma work is done once a pair (`yuv_pair`), a pixel is three table reads (`yuv_px`); the
input column of each output pixel comes from a table kept from call to call (`sc_xmap`, not machine state: made again whenever the
widths differ). The step-by-step arithmetic stays as `yuv565_exact`, and the old line loop stays for widths over 1024, an odd input
width or a line that reaches past the kept input. The album's plain mode (`sc_plain`) uses the same tables.

Checked: `t_yuv.py` (tables against the step-by-step arithmetic and against numpy: 0 of 16,777,216 differ each); the build before
and after side by side through EXPLORE, 10,544 frames (CURED, GO OUT, B, B; the scratch `m_two.py`), with the test picture and with
a camera that sees random bytes (every chroma pair comes up): pictures and sound every frame, registers, cycles, clock, RAM, flash
and clock chip the same; `ccheck.py` full (2292 checkpoints), care (931) and photo (1616) with reloads; `t_lazy.py` on the three
paths: 0 pictures different. Host time a camera-view frame on the PC: 804 us before, 232 after.

On the board with the tables (flashed 17:14, the owner in EXPLORE 17:31): 0.68 to 0.70 of real time, 52 frames a second, a frame
18 ms on average (worst 47); no picture waits at all (the lazy test's waits do not happen there: the drawing is done before the
strips land). A 3 s profile of the toy's processor in the camera view: the interpreter 46% (21,000 instructions a frame), the
natives 12%, the ROM's memcpy 11% (the lines into the toy's DRAM, the strips into the scaler's input, the natives' copies), `sc_output`
10% (about 75 cycles a pixel: at 192 from 320 nearly every pixel is a new chroma pair), other model code in flash 7%. About 6 ms of
the 18 follow the camera's frame rate.

So the camera's rate is now a host setting, `pix_camera_fps(n)` (1 to 30; `cam_fps` in `pix_hw.c`, kept across `pix_init`, not
machine state; the reference and every check run at 30). The game takes every second frame at 30 and at 10 (15 and 5 a second) and
every frame at 6 and at 4. The board's camera is a still picture, so it sets 4 (`PIX_CAMERA_FPS` in the app's `core.h`). Tried in the C
machine at 4: EXPLORE (PLEASE WAIT as long as before, the first camera picture 29 frames later, a friend comes about 2 s later, and
another friend than at 30: what the game meets depends on the camera's timing), two photos in CAMERA > TAKE PHOTO > OUTSIDE (6 encodes,
SAVED!, the view again, C leaves; the scratch path `camview`), and natives on against off on EXPLORE (also with drop on) and on
CONNECT > DOWNLOAD: no differences. ccheck's photo path cannot be used at 4: its presses were timed with the camera at 30 and the egg
screen's timing follows the camera. Interpreted instructions a frame in EXPLORE hardly change with the rate (16,600 at 30, 15,300 at
6): what the rate saves is the model's and the natives' work. Flashed 17:45. On the board (the owner in EXPLORE, 17:47 to 17:49): the camera view with the pet alone 1.01 to 1.03 of real time at a
frame of 7.2 to 8.8 ms; the stretch with pet and friend playing 0.91 to 0.98 for about 20 s (13.2 ms a frame, worst 35), then 1.01 at
10.5 ms. What is left there are freezes: frames of 0.33 s, 6 to 14 in a row (3 frames a second for 2 to 5 s), when a friend comes
and around leaving. On the PC that is 0x10047A5E, the game's reading of the camera's colour: every pixel of the picture through
0x100478C4 (three values a pixel, by way of 0x26A2 and 0x257C), sorted into 13 ranges (table 0x1007AD60), the commonest of 9 classes
returned: 3.75 million interpreted instructions in 3 frames (8246 to 8248 of the EXPLORE path at 30; the same at 4). It decides what
EXPLORE finds. A native for it is the next step.

**Set L28 (12 November): the colour reading and the camera's strip wait.** One call of 0x10047A5E, 128 x 128 pixels of
the picture at 0x30659000 (stride 128) with the mask object 0x30101BF0 (one piece of 128 x 128, 2 bits a pixel, 56% of
its pixels count). Per pixel: 0x1006B3AA -> 0x2B6C (the mask: the object's frame through 0x257C, the pieces, then the
pixel by format; about 100 instructions, most of the share counted as 0x26A2 because 0x2B6C is no call target), then
for a counted pixel 0x100478C4 (pixel to hue / saturation / value: R, G, B from the RGB565 word, min and max, hue in
degrees by sdiv, saturation 255 (max - min) / max, value max: a pure function of the pixel), the range search over the
13 entries at 0x1007AD60, the count halfword, and 0x10045EE8 -> 0x1006B1DE / 0x1006B070, which stores 0x5AFA55AA into
0x4000800C: the watchdog, a register that only keeps what is written (the 0.6 slow entries a pixel). The whole call is
3.7 million cycles, three frames, so it cannot be one native (a native must fit before the next event); `nat_colour` at
the inner loop's head 0x10047A82 (reached by the blt at 0x10047B1E) does the rounds that go round again, into the next
row too, as many as fit, every instruction counted as the code takes it (the mask's piece loop and found path for all
four pixel formats, the colour conversion's branches, the search's six tests an entry). It leaves the stores as the
last round does (the mask's push or the watchdog's push below sp, the last counted pixel's three halfwords, the
counts), registers and flags as at the head, and the watchdog's stores as one store through the core's own path (as
the last one, at its time) with the epoch stepped for each. Declines: the stack unaligned or [sp-36, sp+0x4C) not plain
RAM in one page, a class above 8 in the table, the mask object (aligned, 0x1C bytes), its header, more than 8 pieces or
a piece odd or across a page, or the 0xBCBC size table not memory or meeting what the rounds write, the picture odd,
the watchdog register a page of memory, an IT block, a budget under 100 (no round is shorter than 107); a round whose
picture or mask pixels are not memory or meet those writes is left to the code. The pieces' sizes are powers of two and
the found path's offsets 0 or more, so its sdiv / mls remainders are masks. The colour conversion and search are
remembered for the last pixel value (65% of the picture's pixels equal their left neighbour). Second, `nat_waitb` at
0x1004637A in 0x10046372 (`ldrb r0, [r4]; cmp r0, #0; beq`: the wait for the byte 0x30000720 that the camera's line
interrupt's driver sets, before a picture is taken and on the way out of EXPLORE): nothing but the CPU writes memory
inside a run and the CPU is in this loop, so while the byte is 0 the rounds that fit before the next event are done at
once (at least 10; 3 instructions each), r0 0, the flags of `cmp r0, #0`.

Interpreted instructions, before / after (natives on; the measuring build): the colour reading on the EXPLORE path
(frames 8246-8249 at camera rate 30, 8276-8279 at 4) 3,696,000 / 34,800 at 30 and 3,696,000 / 22,300 at 4 (what is left
is a round the code makes each time an event cuts the native's budget: 153 and 86 calls); the frames themselves now
10,400 to 38,000. Leaving EXPLORE with C (`EXP='b:2900 c:400 c:400 600'`, frames 10652-10655 at 30, 11060-11064 at 4):
4,286,000 / 500 at 30 and 5,939,000 / 230 at 4 in the wait (the frames 1.27 million each before; 2,200 to 70,000 now).
CAMERA > TAKE PHOTO > OUTSIDE (`camview`): the same wait before each shutter, 420,000 to 5.5 million in 1 to 14 frames
(more at 4), gone. Host cost: RV32 (-O2) about 116 instructions a pixel on EXPLORE's picture and mask (203 with random
pixels: few repeats), counted in Unicorn on the native's own round code; x86 about 54 TSC ticks a pixel; no 64-bit
arithmetic. `nat_colour` 776 RV32 instructions with its helpers inlined, 736 bytes of stack; `nat_waitb` 67 (the core
31310); NAT_MAX 48, 42 used. The verify build now also drops a prediction pending at a state load (`arm_state_set`), so
direct tests can run it.

Checked: the verify build over full, care, photo and full with drop on (0x10047A82 8177 rounds compared, the shutter's
picture; 0x1004637A 704539 / 1063285 / 1840540 / 704539), the cold starts (verify, on against off, also with drop on),
the park trip, the rocket game, DOWNLOAD / INVITE / RECEIVE, and EXPLORE, EXPLORE left with C and camview at camera rates
30 and 4, with and without drop: 0 mismatches (0x10047A82 8118 at 30 and 8155 at 4 on EXPLORE; 0x1004637A up to 7.4
million on camview at 4), natives on against off the same everywhere (pictures, registers, cycles, power, clock, sound,
flash, clock chip, RAM); `t_direct_colour.py` (6000 cases: windows of 1 to 40 by 1 to 12, starts anywhere, strides and
offsets of every kind, pictures odd, at a page end, missing, on hardware, the mask none or 0 to 6 pieces (and 40) of all
formats with and without the size bit, around the window or away, objects and pieces odd or across a page, counts at
0xFFFF, stacks unaligned and across a page, budgets cutting anywhere, a quarter with SysTicks landing in it): 0 differ,
the native ran 1342 times; with `FULL=1` a 256 x 256 picture holding every RGB565 value, on against off 0 differ and the
verify build 130793 rounds compared, 0 mismatched; a build one cycle off on one hue branch: 11 of 400 differ;
`t_direct_waitb.py` (3000 cases: the byte 0 or set, odd, at a page end, missing, in flash, on hardware, budgets 1 to
400000, a third with interrupts on): 0 differ, 1760 runs, the verify build 1017742 rounds compared, 0 mismatched; a build
with C wrong on odd counts: 75 of 400 differ. `ccheck.py` full, care, photo with reloads and full with
`--drop-cache-ram`, `t_lazy.py` on the three paths, `t_yuv.py`: all the same. Found on the way, not changed: the scaler
stop's wait native (0x1006C16E) reads 0x40026118 through the core before it decides, so when it declines (the channel's
bit already clear) the epoch has one step more than the code's (`t_direct_waitb.py` sees it when the byte is set and the
code goes on into the stop; that word is left out of those cases).

What is left over 100,000 interpreted in a frame on these paths: the cold start's catch-up (frames 31 and 52-215 of the
2026 save, up to 308,000), loading frames after MEDICINE, after leaving EXPLORE and after the photos (101,000 to
119,000: LZ4, CRC-16, memcpy, the scene rebuild), the switch-off at the end (7 frames of about 210,000 and 1.1 million
native cycles), and on camview the shutter's read-back of the panel (0x10047B8C: 128 x 128 pixels, three calls of
0x1006F54C a pixel, each 8 accesses to the display interface 0x400500C0 / C8; 3 frames of 0.67 to 1.28 million after
each shutter, about 3.2 million in all). That one is done by hardware accesses with effects (each start bit reads the
next panel byte), so a native would have to make every one of them through the core, and the verify build to predict
them without; not done.

The camera picture can also change by itself: the menu row "Camera picture" has "random" after the last file (another file of
/pix_camera after every use of the camera, read by a task of its own into a second buffer and swapped in while the camera is off),
and `camera_picture.py --variations N` cuts N random parts out of one picture. The Pix app's serial command `F/pix_camera/name.yuv,153600`
(the protocol of `tools/sdput.py`; only that folder, only that size, only while the toy is off) puts a picture on the card, and `R`
chooses "random". The 24 parts of two TamaTown map pictures the owner supplied are in `tools/pix/camera_pictures/` (and on the card
since 18:10, "random" chosen). The row also has five flat colours after "random": red, yellow, blue, white, black, the Pix colour
chart's (237,28,36 / 255,242,0 / 63,72,204 / 255,255,255 / 0,0,0), which are what the game's colour reading (0x10047A5E) sorts a picture
into: with one chosen the camera sees only that colour. In the C machine FEED > COOK then makes an ingredient of that colour for each
(black gives a grey one).

The lesson for the models: what `pix_hw.c` does runs on the board too, and its cost is not in any count of interpreted
instructions. Time the host per frame on the PC for each kind of screen, and treat 64-bit arithmetic per pixel or per sample as
too slow for the chip.

## Cooking (13 November)

FEED > COOK (third in FEED's list): TAKE 2 FOOD PHOTOS!, the camera view with a dashed red circle, two photos with the
shutter, then a pot seen from above. Each photo drops into the pot as a round picture, the photo itself cut by the circle;
a hint (the toy, a finger on its middle button) waits for B, then the picture splashes and becomes a star-shaped blob in the
colour the game reads from the photo (the owner's real toy: red, yellow, blue, white or black, and "the images morph into
blobs"; the test picture gives blue, a flat red camera red). After the second, a hint with a left-right arrow asks for
mixing; mixed, the pot fills with clouds, the dish, EAT / FRIDGE; EAT: the pet eats at its table, the FEED menu, the recipe
page with the new dish, the room by itself. Worked out from the code and by running it (logs of executed addresses, of
calls with their arguments and of writes, in debug builds of the C machine; scratch folder `agent_cook`).

**What was wrong: the picture unit's 8-bit sprites.** The pot (two 128 x 128 sprites), the dishes and the round photo
(64 x 64) are sprites of 8 bits a pixel (attribute bits 1:0 = 3), and the renderer looked their colours up at palette bank
x 16, as for 2- and 4-bit sprites. They take 256-colour banks: colour = bank x 256 + pixel. From the firmware's palette slots
(0x30003158, copied into the palette copy 0x18010C2C by 0x104A through 0x1004EFFA, which writes colour bank x 256 + index):
16 small slots for 2- and 4-bit images (slot n's 16 colours at bank 0, index n x 16 + i; the allocator 0x17EA returns
n << 8) and 14 large ones for images of colour modes 2 and 3 (slot n's 256 colours at bank n + 1, index i; the allocator
returns (n + 1) << 8). The sprite builders (0x26A2 and the one calling 0x9754 at 0x321E) put that value >> 8 into the
attribute's bank and give modes 2 and 3 both depth 3, 8 bits (0x1CBA). An image of colour mode 4 (16 bits a pixel: the
photo) gets bank 15 (0x2770): the loader (0x241C) turns it into 8 bits with its own 256 colours (0x970E -> 0x1004F6DE..: a
palette from the picture, a 4096-entry table from 12-bit colour to the nearest palette entry, 0x1004F4BE, then the pixels
through it into the sprite memory, 0x1004F79C; a pixel with bit 15 set, outside the circle, becomes 0, clear) and writes
those colours to bank 15 (0x2434). So the "fixed 3-3-2 table" at 0xF00 is only what set-up leaves there; every converted
picture replaces it. With bank x 16 the photo read colours 0xF0..0x1EF, nearly all 0: the black square with a few stray
colours. The pot was drawn wrongly as well (its colours came from the 4-bit palettes at 0x10..0x4F: black outlines, other
shades); nobody had noticed.

Now `ppu.py` and `pix_ppu.c` use bank x 256 for 8 bits a pixel and bank x 16 otherwise. 6 bits a pixel (depth 2) is left at
x 16: the firmware never makes a sprite of that depth (0x1CBA), so the chip's rule for it is not known. In `pix_ppu.c` the
palette tables `pal565` and `pal888` now have 4096 entries (16 KB each on a 32-bit target, were 2 KB) and a picture fills
only the 256-entry stretches its sprites can reach (`Pic.banks`; the pot scene: 0, 1, 2 and 15). Nothing of the machine's
state changed: the state layout stays 4.

The drop-in now shows the round photo in 256 colours until B; the splash and the blob that follow are other sprites (the
blob a 4-bit sprite of bank 1 or 2, recoloured by the game). Bank 15 is one bank: while two converted pictures were on
screen at once they would share the last one's colours (not seen: the first photo is a blob before the second comes).

**Mixing.** The three touch pads are three plain input pins (port 2 bits 0..2, read by 0x100449A2 -> 0x1006D7A4, bit-band):
nothing analogue, no other register. The poll runs once a game step (every 3 frames at 75 Hz, 25 times a second) and keeps
now / before for the shutter, A, B, C at 0x30002A64 / 0x30002A74. A gesture recogniser (0x100434B6, 18 detectors of 6 bytes at
0x300029E0: state, counter, flags; switched on by 0x100434A4) runs from a 10 ms FreeRTOS software timer (called from 0xBB0,
about 100 times a second) on those two snapshots; 0x10043E6E latches each detector's "found" bit once a game step and
re-arms it, 0x10043FAE(n) reads it. Detectors 0..3 are taps of A, B, C and the shutter; detector 5 is a slide A -> B -> C
(0x100437D8) and 4 the slide C -> B -> A (0x10043716):
- state 0: the start button down alone (the other two up) -> 1, counter 0;
- state 1: the middle button newly down (down now, up at the poll before) with the far button up -> 2 (the start button
  may still be down; this also cancels the middle button's tap); the far button newly down -> 0; more than 21 timer ticks
  (about 210 ms) -> 0;
- state 2: the far button newly down with the start button up -> found (and the far button's tap cancelled); the start
  button newly down again -> 0; more than 21 ticks -> 0.
While the start button stays down alone a timed-out detector arms again at once, so lingering at an end is fine; the
middle is not. The mixing scene (0x1001491E, scene object at [0x300000BC]) asks 0x10043FAE(4) and (5) every game step:
each slide, either way, adds 1 to +0x88 (the first one's direction sets +0x8A bits 0/1) and plays melody 16; at 11 the
mixing is done (+0x90 = 0x10000, +0x8C follows it by 0x400 a step). Nothing in the emulator was missing: the presses tried
before (A, B, C, B held 8 frames, 20 apart) are too slow for the 210 ms window.

Measured on the C machine from the hint (`agent_cook/mixtest.py`, the count after 23 slides; 11 = mixed):
- presses `a:w b:w c:w b:w ...` (8 frames each, w apart): mixed for w = 0..6 (a new button every 8 to 14 frames); w = 8
  (16 frames, 213 ms) 4 of 23 slides; w >= 10 none.
- a finger in zone A, B, C, B, A, ... D frames each, each zone's button down while the finger is in it but at least H
  frames: with H <= 4, D = 3..15 mixes (D = 1, 2: a zone is missed by the 25 Hz poll; D = 16: 10 of 23); with H = 8 (the
  board's MIN_TAP_FRAMES) D >= 6; with H = 12 (the board's INPUT_TAP_MS, 150 ms, at real speed) D >= 8. With the ends held
  20 or 40 frames and only the middle crossed in D frames, D = 2..15 mixes for H = 3 and H = 12.
So a slide counts when the middle zone is reached within about 200 ms of the start zone being seen alone, the far zone within
about 200 ms of the middle, and the start zone is up when the far zone is reached. The board's 150 ms minimum hold breaks a
quick continuous rub (start zone still down when the far zone comes), and can hold the middle zone down through a quick turn
at an end so that it does not rise again.

**Checked** (13 November): `ccheck.py --path cook` (new: the photo path, then the whole scene: two photos, both drop-ins, the
mixing as 24 presses, the dish, EAT, the room; 52130 frames) with `--reload 46620,48230` (just after the second shutter, the pot
coming; during the mixing): 1905 of 1905 pictures (565 too), state, sound (33362523 samples) and flash (185 erases) the same; no
JPEG encode in the scene (its shutter only reads the panel back, the food photos are not saved); full, care and photo with their reloads unchanged; `t_lazy.py` on all four paths: 0 pictures
different, 0 unnoted pages (cook: 26065 late pictures); `t_yuv.py` 0 of 16777216; natives on against off over the cooking path
from the 2026 save (`m_exp.py cmp`, PIXPATH=cook with the mixing and EAT, 14480 frames, also with drop): 0 differences, RAM,
flash and clock chip the same; `ppu.py` against the C renderer on that path every 10th frame from 6800 (848 pictures, 888 and
565): 0 differ.

Interpreted instructions over 100,000 in a frame on the cooking path (from the 2026 save, the measuring build, natives on):
- the screenshot after each shutter (0x10047B8C, the panel read back through 0x1006F54C): 3 frames each, up to 1.28 million;
- the game reading the photo (0x10014EF2 through the image pixel reader 0x26A2 / 0x257C / 0x326E), one frame after each
  photo: 575,000 and 541,000 (plus 0.7 million native cycles);
- the 16-bit photo turned into 8 bits for the pot (0x970E: 0x100506DC 63%, the nearest-colour table 0x1004F4BE 23%): 5 frames
  of about 1.26 million each per photo, about 6.3 million in all, twice;
- an image of colour mode 2 unpacked to bytes (0x1C68, 6 bits a pixel to 8): 215,000 when the second photo drops in, and
  122,000 every 20 to 21 frames during the mixing animation (11 frames);
- the recipe page after eating: 185,000 (scene loading: LZ4, CRC-16, the rebuild).
Not fixed then; set L29 below.

**Set L29 (13 November): the food photos' stalls.** Seven natives (`arm_core.c`; NAT_MAX 64, was 48, now 49 used; the table of
special pcs 128 entries, was 64, so its lookups stay short), largest first:
- **The panel read-back** (`nat_rdback` at the pixel loop's head 0x10047BD6 in 0x10047B8C, reached by the blt at 0x10047C0A):
  three calls of 0x1006F54C(0) a pixel, each two reads of 0x400500C0, a write of the second & 0xFF00, 0x1007270C's read and
  write of (it & ~7) | 3 (a one-byte read transfer), the poll of bit 0, the write of the first & 0xFF00 and the read of
  0x400500C8; packed into RGB565 and stored; each row ends with the watchdog. The earlier judgement was that a native would
  have to predict accesses with effects. It does not: it *makes* every hardware access of the code, in the code's order,
  through the core's own `rd32` / `wr32` with the cycle count at the instruction that makes it (`left` set for each, as
  `slow_read` / `slow_write` read it), the pixel stores through `wr16` in their place and the stack words as each push makes
  them. So whatever the display interface does with an access (here a write with bit 0 set reads the next panel byte,
  `pix_hw.c display_wr`; a picture-unit row is drawn when a read reaches it) happens as with the code. The instructions
  are counted (58 a call with one poll, 4 more for each further poll, 193 a pixel, 31 more at a row's end); a round starts
  only when it fits with one poll and a row's end, and a poll that finds bit 0 still set polls again while that fits, else
  the native stops at the poll loop's head 0x1006F5A8 inside the call with the state the code has there. The verify build
  cannot run code and native both (the accesses would be made twice): there it declines, and the native is checked by
  natives on against off, by a log of every display access (address, size, value, direction, cycle) compared on against
  off (`t_trace.py` with a test-only build of `pix_hw.c`, `tracepatch.py`) and by a direct test with a scripted display
  interface (the core's hardware hooks replaced from Python: random bytes, bit 0 kept for 0 to 3 more polls, every access
  logged with its cycle). What remains of its cost is the accesses themselves (24 a pixel through the machine's register
  routing): on the PC 9.9 x86 ticks a charged cycle against about 25 a interpreted instruction.
- **The square root** (`nat_sqrt`, 0x100506DC: 64-bit, an unrolled ±2^k search from 2^30 or 3 x 2^30, then two adjustments;
  pure function of r1:r0; 300 to 340 instructions a call). Below 2^32 (all the quantizer's distances) the first 15 steps
  always go down and the rest fit 32-bit arithmetic (`sq_core`); checked against the plain 64-bit form of the steps for
  every x below 2^32 and 50 million random 64-bit x (`rv/sqx32.c`, 4,345,217,343 inputs, 0 differ).
- **The nearest-colour search** (`nat_desc`, 0x1004F4BE, the whole call): a tail-recursive descent of the octree, each level
  its watchdog, the distance to the node's centre through `sq_core`, the best kept, then the first of the eight children
  whose cube holds the colour; the stack words as the last level leaves them, the watchdog's stores as one store at the
  last one's time with the epoch stepped for each (as `nat_colour`). Node fields read one by one (a node may lie across a page).
- **The octree's build from the photo** (`nat_build` at 0x1004F2F0 in 0x1004F2BC): a pixel whose slot holds a leaf gets its
  distance added; an empty slot (the insert 0x1004F16C) is the code's: the native stops at the head before it.
- **The pixels into 8 bits** (`nat_pxw` at 0x1004F79C in 0x1004F712), **the cooking scene's reading of a photo** (`nat_pread`
  at 0x100150B8 in 0x10014EF2, state 0x67: 64 x 64 pixels through the scene object's mask, 0x8000 where it does not count;
  the mask as `nat_colour`'s `col_mask`, with the r3 / ip / lr of every way, since they reach this loop's head; it is a loop
  of its own, not 0x10047A5E entered another way: that is called right after it on the 128 x 128 picture and `nat_colour`
  does it) and **the 6-bit unpacking** (`nat_unpack6` at 0x1C74 in 0x1C68, four pixels a round): loop natives in the
  established way, as many whole rounds as fit, stopping at the head; the verify build does one round.

Interpreted instructions on the cooking path (from the 2026 save, the measuring build, natives on; the window of each burst
from 2 frames before to 4 after), before / after, at camera rate 30 (and 4):

| burst | before | after | frames over 100,000 |
|---|---|---|---|
| shutter read-back, each photo | 3,229,000 (3,204,000) | 94,000 (53,000) | 3 / 0 |
| the game reading the photo, each | 696,000 (665,000) | 186,000 (156,000) | 1 / 0 |
| 6-bit unpacking at the second drop-in | 298,000 (300,000) | 92,000 (94,000) | 1 / 0 |
| 16-bit photo to 8 bits, each | 6,384,000 (6,361,000) | 616,000 (593,000) | 5 / 2 |
| mixing animation, each of 11 (4) frames | 212,000 (213,000) | 109,000 (110,000) | 1 / 0 |
| recipe page | 332,000 | 332,000 | 1 / 1 |
| all bursts | 23.6 million (21.6) | 3.4 million (2.1) | 31 / 5 (23 / 4) |

Host cost (x86 rdtsc in a test-only build, `tscpatch.py`, cooking frames 7700-9300; the interpreter there about 24 to 27
ticks an instruction, all host work included): `nat_sqrt` 112 ticks a call (0.39 a charged cycle); `nat_desc` 567 a call
(0.52); `nat_build` 0.32 a cycle (about 110 a pixel); `nat_pxw` 1.3 (about 24 a pixel); `nat_pread` 0.58 (about 70 a
pixel); `nat_unpack6` 1.0 (25 a round of four); `nat_rdback` 9.9 (about 1,900 a pixel, nearly all its 24 accesses).
RV32 (-O2, Unicorn): `sq_core` 258 instructions a call over the quantizer's distances (the loop that calls it included).
No 64-bit arithmetic per pixel except the square root's final two adjustments.

Checked: the verify build over full, care, photo and full with drop on, the cold starts, park, rocket (also with drop),
DOWNLOAD / INVITE / RECEIVE, cook, camview, EXPLORE and EXPLORE left with C at camera rates 30 and 4, with and without drop:
0 mismatches (0x100506DC 19,276 calls compared, 0x1004F4BE 32,352, 0x1004F2F0 15,870, 0x1004F79C 16,378, 0x100150B8 16,348, 0x1C74 77,752, all over the cook paths at both rates; every earlier native 0 as before); natives on against off on all of those: the same everywhere (pictures, registers, cycles,
power, clock, sound, flash, clock chip, RAM); the display-access log on against off on cook, camview and EXPLORE at 30 and
4 and on cook with drop: the same (874,150 display accesses on cook at 30, 872,965 at 4, 887,800 / 886,580 on camview, 73,743 / 73,603 on EXPLORE); direct tests on synthetic inputs, the machine build and the verify build
(`t_direct_sqrt.py` 3000 cases, `t_direct_oct.py` desc / build / pxw (octrees as the code builds them and random ones, 1500 each), `t_direct_px.py` pread / unpack6 (1500 each), `t_direct_rdback.py` 1500 cases with polls and 500 without: 0 differ, the natives ran 899, 631, 1101, 755, 299, 1772, 875 and 290 times; the verify build 311, 223, 952, 21,363, 12,533 and 3115 rounds compared, 0 mismatched. The tests start far from a SysTick and return to a sled of `adds r7, #1`, so a wrong count shows in r7), each with a deliberately wrong build that it catches (one count or access cycle off by one: 38 of 600, 54 of 400, 62 of 400, 151 of 400, 169 of 300, 22 of 600 and 105 of 400 differ; `mutants.py`); `ccheck.py` full, care, photo and cook
with their reloads and full with `--drop-cache-ram`, `t_lazy.py` on the four paths, `t_yuv.py`: all the same.

What is left over 100,000 interpreted on the cooking path: two frames of each photo's conversion (about 154,000 and
243,000): the octree's insert 0x1004F16C (84% of the first; its descent creates nodes through 0x1004F6DE and the memclear
0x7AE4) and the reduction passes 0x1004F3D2 / 0x1004F388 / 0x1004F45C (recursive walks of the whole tree, 75% of the
second). A native for them would have to buffer its writes to be able to decline half way (nodes are found and made as it
goes, a pass can approach a tick's length); not done. And the recipe page after eating (185,000: scene loading, flat).
On the board (inferred from the counts and the PC's tick ratios, not measured there): a photo's stall was about 10 million
interpreted instructions (about 5 s at 0.48 us each); now about 1.1 million interpreted plus the natives' host time, mostly
the read-back's accesses (about 0.6 s), about 1.2 s in all.

Still not known: the chip's bank rule for 6-bit sprites; whether the real drop-in matches in detail (only the owner's
description); the blob's colour classes were looked at for the test picture and flat red only.

**Set L30 (13 November): LZ4 sequences in a streak.** On the board one screen load (FEED, then COOK) spent about 107 ms
in the two LZ4 natives (about 9,000 sequences a frame, 6 microseconds each), long enough to break up the confirm jingle.
On the PC the same frames cost about 200 host ticks a sequence. Measured first (a timing build with the loop split by
way): the quick way (`lz_quick` + `lz_direct`) cost about 190 ticks a sequence and made 81% of the sequences, the
`lz_pre` way (`lz_pre` + `lz_ok` + `lz_direct2`, nearly all a fast literal with a long match: 2,735 of 2,752 sequences,
match length about 64 on average) about 330, and the dry runs, long literals and call ends were small.
Set L30: `lz_streak` (`arm_core.c`, machine build only) runs before the old ways at each turn of `nat_lz4`'s loop and does
as many sequences as it can of the two common kinds: the fast literal with the 18-byte match, and the fast literal with
the general match (length bytes, offsets under 8 through inc32 / dec32, wildCopy8). A sequence is taken only when
`lz_quick` and `lz_direct` (or `lz_pre`, `lz_ok` and `lz_direct2`) would take it: the same checks on the same bytes, the
same meets against the source and the frame, the same budget bounds; its source and match pages readable and its write
pages plain RAM in the page cache (two pages of one area as `lz_range` has them; a page not in the cache is looked up as
`nat_rp` / `nat_wp` do), and the same stores in the same order and grain. Anything else ends the streak (a page that is
not plain RAM: one that does not exist yet or a noted one; a range over more than two pages; a long literal; the ends of
input or output; the frame met) and that sequence goes the old way, after which the streak starts again. In a streak no
store goes the interpreter's way, so no page changes its kind and the host pointers held stay good: the last source,
output and match page are kept and compared before the page cache is asked. What every sequence overwrites (all
registers, the flags, the frame's words below sp and at `[sp, #8]`) is made once, at the streak's end, for its last
sequence, exactly as `lz_direct` / `lz_direct2` leave it; memcpy's r2 and r12 by `lz_memcpy` (`dry` 2) on that
sequence's 16 source bytes (they cannot have changed: its own stores do not meet them and nothing ran after it).
`[sp, #0x20]` and `[sp, #4]` are stored by each general match. memcpy's instruction count for the 16 bytes depends only
on the alignments of op and ip + 1 (r2 is always 16; checked in `lz_memcpy`: no source byte enters a branch), so
`lz_kmt` (16 bytes, the only new static) is filled once from `lz_memcpy` itself. The general match's checks run in 32 bits
when its offset is 8 or more and its three ranges each lie in one page below the last pages (the 64-bit `lz_pre` form
otherwise). `lz_hwords` copies 8 bytes at a time when the output is 8 or more ahead of its source (each byte is still read
after its own store) and no longer calls memcpy for short runs. The verify build is unchanged (one sequence a call
through `lz_seq`). Stack: about 300 bytes more at the deepest (the streak's state and the `Lz` copy for memcpy's
registers).

Host cost, x86 rdtsc in a test-only build (`tsc2patch.py` in `agent_lz`: `agent_cook2/tscpatch.py` plus a sequence
count), best of five runs, before -> after:

| frames | sequences | LZ4 ticks | ticks a sequence | ticks a charged cycle |
|---|---|---|---|---|
| cook 6903-6904 (FEED) | 14,634 | 2.95 M -> 1.04 M | 202 -> 71 | 1.44 -> 0.51 |
| cook 7158-7159 (COOK) | 15,679 | 3.09 M -> 1.01 M | 197 -> 64 | 1.40 -> 0.46 |
| power-up, frames 0-299 | 21,909 | 4.31 M -> 1.74 M | 197 -> 79 | 1.37 -> 0.55 |

The four cook frames as a whole: 12.0 -> 7.6 M ticks (LZ4 6.04 -> 2.05 M). Inside the streak a sequence costs about 57
ticks (the 18-byte match about 38, the general match about 90, a range across a page end about 330 through windows); on
a synthetic stream of 18-byte matches (`m_bench.py`) 158 -> 28 ticks. What is left outside it in frames 6903-6904 (about
230,000 ticks): about 80 sequences whose output runs into a page that does not exist yet (83 pages made in those two
frames, about 575 ticks each for the allocation alone; the rest is `lz_seq` through the interpreter's stores, which the
allocation needs), the end of each call (a failed attempt, about 470 ticks) and a few dry runs. That is why the power-up
gains less (frame 54: 137 ticks a sequence). On the board (an estimate from the PC ratios, not measured there): the
screen load's 107 ms in LZ4 becomes about 35-40 ms if the board scales like the PC; less gain if the toy's PSRAM pages,
read and written as before, dominate there.

Checked: the verify build over full, care, photo, full with drop on, the cold starts on both saves at 1200 and 7200 s
(and at 1200 with drop on), park and rocket (also with drop), DOWNLOAD / INVITE / RECEIVE, cook, camview, EXPLORE and
EXPLORE left with C at camera rates 30 and 4, with and without drop: 0 mismatches (0x1005EA32 33,222 / 43,213 / 43,702 /
33,222 sequences compared on full / care / photo / full with drop, 0x1005EA30 11,533 / 14,618 / 16,765 / 11,533; cook
36,893 and 11,258; every other native 0 as before); natives on against off on all of those paths (pictures, registers,
cycles, power, clock, sound, flash, clock chip, RAM): no difference; `t_direct_lz.py` (agent_load3) 9,000 cases and
12,000 with `FOCUS=1` on the machine build, 3,000 on the verify build: 0 differ; `t_direct_streak.py` (agent_lz, new: the
streak's kinds mixed with others, offsets 8..17 often, output / source / match / frame at page ends, ranges across pages,
output into pages that do not exist or hold only zeros, source, output and frame in one page, literals of zeros, budgets
anywhere, both entries; the code returns to a loop that counts in r7, so a wrong count shows) 9,000 cases on the machine
build and 1,500 on the verify build: 0 differ (an instrumented build counts its streak: 300 cases gave 25,911 streak
sequences, 19,448 / 5,643 fast 18-byte / general, 600 / 220 through windows); deliberately wrong builds (`mut_lz.py`), 400
cases each: one `lz_kmt` entry one high 67 differ, the page caches kept across streaks (a stale pointer after the old way
made a page) 6, the last sequence's source not noted (memcpy's registers of the wrong sequence) 103, a general match's
count one low for offsets under 8 94, the 18-byte match's last halfword read before its 16 bytes are stored 51, the frame
meet forgotten for the general match 11 (with the frame placed in the output's page; 0 with the general layouts); a byte
at a time for a word across a page end gave 0, and cannot differ: every word copied that way is 4 or more ahead of its
source (inc32 / dec32 give 4..9); `ccheck.py` full, care, photo and cook with their reloads and full with
`--drop-cache-ram`, `t_lazy.py` on the four paths, `t_yuv.py`: all the same.

Other natives in the four cook frames (rdtsc, ticks a call): 0x202E 59 calls, 878 a call (3.6 a charged cycle); 0x5BA2
(the tick) 54 calls, 316 a call (7.6 a cycle); 0x7A34 20 calls and 577 declines (31 ticks each); 0x7958 8 calls, 5,670 a
call; 0x1004E0E2, 0x7AF2 and the CRC-16 30,000 to 50,000 ticks in all; together under 300,000 ticks against 4.9 million
interpreted instructions, which are most of what is left of those frames. What is left for LZ4: the sequences into new
output pages (they need the interpreter's store path for the allocation, its zero-store and drop rules), long literals,
and the windows path at page ends.

## A second ROM: the earlier Pix (13 November)

`roms/pix_v3.bin` is an earlier Pix (firmware of March 2022) on the same hardware: the same `SNC7320A` header, the same
memory map, the boot block at flash 0x1000 (to 0xDA3D) and the main code at 0x11000 (to 0x8B574, run in place at
0x10000000 as the Party's). Nothing in the hardware models is tied to a firmware; what is tied to the Party is where its
code and variables are.

**How a ROM is recognised.** By its `rom_id`, the CRC-32 of flash 0x1000..0x20FFF (state files carry it): the Party
0x58DBBBD0, v3 0x81450A54 (`PIX_ROM_ID_PARTY`, `PIX_ROM_ID_V3` in `pix_machine.h`). `pix_machine.c` has a table of the
known ROMs: the FreeRTOS idle loop that the CPU always skips to the next interrupt, the guarded idle points, and the
function that installs the natives. `pix_rom()` (`PIX_ROM_UNKNOWN`, `PIX_ROM_PARTY`, `PIX_ROM_V3`), `pix_rom_id()` and
`pix_idle_loop()` tell a host which one is loaded. An unknown ROM gets no idle points and no natives, and the Party's idle
loop address as before. `pixpc.py` knows the two idle loops the same way (`IDLE_LOOPS`, by the same CRC); until now it
set 0x6258 for any ROM, which in v3 is the `dsb` of the kernel's assertion stop (`msr basepri; dsb; isb; b .`), reached
only on a failed assertion. `ccheck.py --rom roms/pix_v3.bin` checks v3 on its own paths (below); the Party is unchanged
(its paths, its START, its results).

**Finding v3's code.** v3 is the same program compiled for an earlier game: much of its code is the Party's
instruction for instruction but at other addresses, with other RAM addresses, and often with other structure offsets.
The tools (scratch folder `agent_v3`; they compare and produce address tables and evidence, no code): `cmpfn.py` walks the
Party's code and v3's in lockstep over the control flow from a pair of entries (fallthrough, branches, IT blocks, the
`movw / movt / bx ip` stubs into the main code, tbb tables, the double division's `lr + 4k` returns), requiring every pair
of instructions to have the same size, mnemonic and operands except branch targets, literal-pool loads (their values
compared) and pc-relative address arithmetic, each of which it records as an address pair; `global_map.py` starts it from
the vectors, the main loop and every Party function whose first 16 bytes occur once in v3, and follows function-pointer
literals (86,000 instructions of the Party mapped); `prove.py` then compares, for each native, exactly the code the native
transcribes (its own code from its entry, and the callees it covers, with callees chosen per native), the data it reads by
a fixed address byte for byte, and translates every Party address written into the native through that comparison;
`checknr.py` checks the C table below against `prove.py` field by field. The shifts are not uniform (boot +0, +0x6C,
+0x90, +0xE0, +0xFE, +0x104, +0x106 ...; main from -0x28A near its start to -0x9E60 near its end), so every address has its
own v3 value.

**v3's idle task loop and waiting loops.** The FreeRTOS idle loop is at 0x6338 (`bl 0x63C4; ldr r0, [r6]; cmp r0, #1;
bls`; 0x63C4 reads the tick count at 0x300011E0 + 0xC: the Party's 0x6258, 0x62E4, 0x300012E4). The two guarded idle
points are found by the same code: **0xC8A** (the start-up's wait for the logo melody: `bl 0x9720` to 0x1003F1DA, which
loads the note player's pointer 0x30002F00 and returns 1 when it is 0; `cmp r0, #0; beq 0xC8A`; the Party's 0xC92,
0x963C, 0x10047E42, 0x3000310C: the same instructions) and **0x9BA** (the main loop's wait for the next game step, at the
same address as the Party's: 0x63C4, the 64-bit division 0x737E, 0xAA28 / 0xA618 / 0xA9A0 (integer to double, double
division, double to integer) and the tick wait 0x5F28, all the Party's routines instruction for instruction; the loop
itself differs only in the step structure's offset, `[r4, #0x50]` for the Party's `[r4, #0x54]`). The guard (README
"Waiting loops") is the same mechanism: a point is skipped only when the CPU comes back to it with the same registers and
nothing has happened.

**The natives in v3.** The natives whose routine is the same in v3 are installed by `arm_natives_pix_v3()` (`arm_core.c`)
at v3's addresses. Those with no Party address written into them take only a table entry (the Native's pc and exit, its
registers); for the others the addresses are a table per ROM (`NatRom`: `NR_PARTY`, `NR_V3`), and the native's body is an
always-inline function taking it, instanced once a ROM (`nat_X` for the Party, under its old name and kind, `nat_X3` for v3
with kinds `NAT_*3`): the compiler puts each instance's values in as immediates as before. vTaskSwitchContext and
xTaskIncrementTick, the hottest, are left exactly as they were for the Party (their x86 code is identical to the last
set's, instruction for instruction) and v3 has a copy of each taking `NR_V3`. LZ4's addresses are in its per-call
constants (`LzC`, filled from the table once a call). Nothing of the saved state changed: the Party's saves load as
before (the state's layout, the idle loop address in it, the ROM id).

| native | Party | v3 | the v3 addresses it uses (Party's in brackets) |
|---|---|---|---|
| sprite table into the picture unit (NAT_LOOP16) | 0x1004ED6A | 0x100460E6 | exit 0x100460F4 (0x1004ED78) |
| palette into the picture unit | 0x1004ED88 | 0x10046104 | exit 0x10046112 (0x1004ED96) |
| word copy | 0x10045F98 | 0x1003D4F8 | |
| `__aeabi_uldivmod` | 0x729E | 0x737E | |
| scaler stop's wait (2 entries) | 0x1006C16E, 0x1006C168 | 0x1006335A, 0x10063354 | lr 0x10064E4B (0x1006DC5F), return 0x10063361 (0x1006C175); its callees with the channel table (tbb) the same |
| camera view's masked copy | 0x1004E9DC | 0x10045D58 | exit 0x10045D6A (0x1004E9EE) |
| scatter-load fill, zero fill, memset, memcpy x 2 | 0x1B8, 0x1FC, 0x7AF2, 0x7A34, 0x7958 | the same addresses | |
| vTaskSwitchContext | 0x5FDA | 0x60BA | variables 0x300011E0 (0x300012E4), ready lists 0x3000E770 (0x3000E978) |
| xTaskIncrementTick | 0x5BA2 | 0x5C82 | the same two, lr 0x5D13 / 0x5D1F / 0x5D37 (0x5C33 / 0x5C3F / 0x5C57) |
| `__aeabi_ddiv` | 0xA514 | 0xA618 | reciprocal table 0xA7C0 (0xA6BC; its 256 bytes the same) |
| CRC-16 (entry, loop head) | 0x10045B08, 0x10045B16 | 0x1003D028, 0x1003D036 | pop 0x1003D058 (0x10045B38) |
| LZ4 (loop head, long match's return) | 0x1005EA32, 0x1005EA30 | 0x10055E32, 0x10055E30 | `one` 0x10077A28 (0x10081888), inc32 / dec64 0x10077A2C / 0x10077A4C (0x1008188C / 0x100818AC), returns 0x1004A80F, 0x10055BAF, 0x10055BBF, 0x10055CCD, 0x10055CD7, 0x10055CFD, 0x10055E31 (0x1005340F, 0x1005E7AF, 0x1005E7BF, 0x1005E8CD, 0x1005E8D7, 0x1005E8FD, 0x1005EA31) |
| delay loop | 0x37F2 | 0x3882 | head |
| gnome sort | 0x1004DAD4 | 0x10044E50 | |
| tree search with memcmp | 0x202E | 0x212C | end node 0x3000E3DC, its key 0x3000E3E4, root 0x3000E3F4, lr 0x2157 (0x3000E5E8, 0x3000E5F0, 0x3000E600, 0x2059) |
| date into seconds | 0x1004434C | 0x1003B9A8 | table 0x10070968 (0x1007A6B0, the same 24 bytes), returns 0x1003B9BB, 0x1003B8DD, 0x1003B855, 0x1003B865, 0x1003B8F9 |
| seconds into a date | 0x10044382 | 0x1003B9DE | returns 0x1003B9FD, 0x1003B8A9 |
| three timed events | 0x100046B8 | 0x10004148 | table 0x1006E6C0 (0x100779DC), returns 0x1000415B, 0x1000419B (0x100046CB, 0x1000470B) |
| object list scans (2) | 0x1004E0E2, 0x1004E3C6 | 0x1004545E, 0x10045742 | (which scan is now the entry's `src`, as the table already said; the pc it returns to the entry's pc) |
| scene tree node | 0x1004C26C | 0x100435E8 | lr 0x1004362F (0x1004C2B3); 0x1004D616 with its tbb the same |
| 0x1004D616 alone | 0x1004D616 | 0x10044992 | |
| ramp into line tables | 0x1006AF84 | 0x10062384 | pointer pairs 0x10077B20 (0x10081980) |
| camera strip byte's wait | 0x1004637A | 0x1003D8D4 | head (the 3-instruction loop; the routine around it differs) |

Not in v3's table, and why:
- **the same routine, not taken:** the block cache look-up 0x17EA (v3 0x1856): v3's 16-entry cache at 0x30002F4C runs
  across a page end, which the native declines (it would never run); the square root 0x100506DC (v3 0x10047ADC) and the
  6-bit unpacking 0x1C74 (v3 0x1D7A, `NAT_UNPACK6_3` exists): the same code, but no checked v3 path reaches them, so they
  wait for one.
- **different in v3:** the camera's line interrupt 0x100469EE (its callees 0x100469DE and 0x1004FC04 differ); the colour
  reading 0x10047A82, the shutter's read-back 0x10047BD6, the octree's search, build and pixel natives (0x1004F4BE,
  0x1004F2F0, 0x1004F79C): each makes the watchdog call 0x10045EE8 -> 0x1006B1DE, which in v3 pushes two registers fewer;
  the catch-up step's flag test 0x10001A86 (its tail differs), timers 0x10004D7C / 0x10004E0C (other structure offsets:
  0xAF0 / 0xB84 for 0xB00 / 0xBA8), flag 5 by stage 0x100048E4 (another flag number, 0xA3 for 0xA2), the chains
  0x10004996, 0x10004A5C, 0x10004DC2, 0x100037C8 (other tests).
- **not found in v3:** the cooking scene's reading of a photo 0x100150B8 (v3's COOK is greyed out).
(Stage B, below, took the block cache look-up, the 6-bit unpacking, the watchdog's callers, the camera's line
interrupt for its common way and three of the catch-up natives; the square root and the chains are still out.)

**The v3 paths** (`ccheck.py`, START 700: v3 shows its language menu later): **full**: the Party's set-up presses go
through v3's set-up (four languages, the second English; clock, nickname, birthday, the photo of yourself with the shutter,
favourites, the egg in space, the egg arriving), then 7500 + 37500 + 7500 + 7500 frames: the first power-off (9594), the
clock chip's wake-up (11770), hatching, the second power-off (16105), the alarm's wake-up (59405) and the third (61783);
67793 frames. **care**: set-up and hatching, then FEED > FRIDGE > milk, STATUS (TAMA STATS), PLAY (v3's third menu where
the Party has PARTY), BATHROOM > TOILET, then CAMERA (the seventh) > TAKE PHOTO > OUTSIDE, out with C, in again, back to the
room; 23986 frames. v3's menu: STATUS, FEED, PLAY, BATHROOM, ITEM BOX, GO OUT, CAMERA, PHONE, CONNECT, MEDICINE, NOTEBOOK,
SETTINGS; it switches itself off after about 30 s left alone in the room (the wait before CAMERA is 1500 frames).

**Checked** (13 November): v3: `ccheck.py --rom roms/pix_v3.bin` full with `--reload 1500,2700,9000,14000,30000`
(set-up, the camera view with frames coming in, the room, after hatching, switched off): 2297 of 2297 pictures (565 and
the held picture too), registers, cycles, power, clock and clock chip at every checkpoint, sound (43,386,735 samples) and
flash (30 erases) the same; care with `--reload 15000,16100,20500,21400` (FEED, STATUS, the camera view twice): 878 of 878,
15,350,536 samples, 42 erases, the same; both also with `--drop-cache-ram` and with `--no-idle-skips`: the same. (The same
two paths with no natives and no idle points, before any of this set, also gave 0 differences.) The verify build over
both paths, with and without drop-cache-ram: 5,355,026 (full) and 15,756,437 (care) calls compared, 0 mismatched, every
native in the table compared but the two left out (the scaler wait's first entry 111 times, the block loops, LZ4 32,105
and 10,954 sequences, the kernel natives 594,530 / 288,582 on care, the strip wait 1,700,327, the dates, the node, the
ramp); natives on against off over both paths, with and without drop (`agent_v3/s3/m3.py cmp`): 2260 and 800 checkpoints,
0 differences (pictures 888 and 565, registers, cycles, power, clock, sound every frame), flash, clock chip and RAM the
same. `prove.py`: 34 of 34 comparisons the same; `checknr.py`: every NatRom value and table entry as proven.
The Party, on the landed build: its `ccheck.py` runs (`--reload 2364,13809`: 2292 of 2292; `--path care --reload
13956,23630`: 931; `--path photo --reload 12110,12267,15578,23439,42052`: 1616; `--path cook --reload 46620,48230`: 1905;
full with `--drop-cache-ram`: 2292): everything the same; the verify build over full, care, photo, full with drop, the cold
starts, park, rocket, DOWNLOAD / INVITE / RECEIVE, cook, camview, EXPLORE and EXPLORE left with C at 30 and 4, with and
without drop: 0 mismatches, every count as before this set (full 5,448,892, care 23,954,443, photo 39,486,507 compared);
natives on against off on all of those and on the four ccheck paths (`m3.py party`): 0 differences, flash, clock chip and
RAM the same; `t_lazy.py` on the four paths, `t_yuv.py`: the same. Host speed (x86, `agent_cook2/tscpatch.py` builds, the
Party's full path frames 0..16000, best of six runs alternately): the two kernel natives are the last set's machine code
unchanged (`asmcmp.py`: `nat_tick`, `nat_taskswitch`, `tk_remove`, `fast_run`, `arm_run` and 101 other functions identical
instruction for instruction); per call, every native within the run-to-run spread (-34% .. +5%, most within 2%: the
tick 458.0 / 457.6 ticks, LZ4 8976 / 9013 a call; LZ4's own benchmark `agent_lz/m_bench.py` 28.2 / 27.5 ticks a quick
sequence, 56.0 / 55.1 mixed, 129.6 / 132.4 general). The whole run was 2 to 5% slower in some sets of runs and the same in
others; it is code placement (everything after the natives moved): with natives off (no native code runs at all) it was
+4.5% before the hot loop was aligned and -2.6% with `fast_run`, `fast32`, `exec16`, `exec32` aligned to 64 in both builds,
and two builds of the old source with only unused padding added moved it by +0.05% and -2.4%. Nothing was aligned in the
landed source.

**Measured** (the measuring build with `prof_total`, natives and idle skips on; `agent_v3/s3/m3.py table`): interpreted instructions per frame
(natives' and idle skips' cycles not counted), frames the toy is on, 75 frames a second:

| stretch (path, frames) | frames | mean | median | over 27,000 | over 100,000 | most |
|---|---|---|---|---|---|---|
| start-up (full 0..700) | 700 | 10,754 | 6,395 | 67 | 3 | 322,028 |
| set-up menus (full 700..2420) | 1720 | 16,695 | 13,469 | 520 | 2 | 213,433 |
| set-up: the photo of yourself (full 2420..2980) | 560 | 25,200 | 8,725 | 94 | 7 | 1,279,016 |
| favourites, the egg in space (full 2980..5600) | 2620 | 16,698 | 6,981 | 724 | 5 | 189,827 |
| the egg in the room (full 5600..9594) | 3994 | 12,930 | 6,981 | 204 | 2 | 126,233 |
| wake-up, hatching (full 11770..14100) | 2330 | 13,676 | 7,299 | 195 | 2 | 139,911 |
| the room with the baby (full 14100..16105) | 2005 | 16,830 | 15,639 | 596 | 1 | 705,944 |
| the alarm's wake-up, the room (full 59405..61783) | 2378 | 18,189 | 6,972 | 783 | 6 | 564,035 |
| menus: FEED .. BATHROOM (care 14100..19600) | 5500 | 17,235 | 15,446 | 1330 | 13 | 328,470 |
| the camera views (care 20300..23000) | 2700 | 15,875 | 8,455 | 468 | 4 | 331,001 |
| all of full / care | 16309 / 21811 | 15,623 / 15,792 | | 3185 / 3871 | 28 / 41 | 1,279,016 |

Before this set (no idle points, no natives) the idle loop alone filled every frame. Most frames over 27,000 are the
game steps, by a little: in the room and the menus the frames go round in threes, about 27,100 to 27,900, 15,000 to 16,200
and 6,100 to 6,800 (a game step every third frame at 75 a second), so the room's and the menus' "over" frames are under
3% over the budget; those over 100,000 are screen loads (LZ4, the CRC, the scene rebuild), the wake-ups'
catch-up, and the shutter's read-back of the panel in the set-up photo (1.28 million, three frames: the Party's native
for it does not fit v3's watchdog call). The routines that take the most in the frames over 27,000 (`m3.py table` with
`A0` / `A1`; v3 address, and the Party's where the map gives one): in the room and menus 0x10043264 (Party 0x1004BEE8)
5-7%, 0x28CE (inside the Party's 0x2798..0x28A0, beside the object update 0x26A2 = v3 0x27AE) 5-10%, 0x100419B0
(0x1004A620) 5%, 0x100442BC (0x1004CF40) 3-4%, 0x1004474A (0x1004D3CE) 3%, 0x10068818 (0x10071508) 2-3%, 0x10041140
(0x10049DB0) 2-6%, 0x1004613E (beside the palette copy, 0x1004EDC0) 3-5%, 0x17F0 (0x1784, the block cache's caller) 2-6%,
0x1D44 (beside the 6-bit unpacking, 0x1C3E) 3-9%; in the photo of yourself 0x10066738 (0x1006F54C) 17% and 0x10069A44 /
0x100699A8 (0x1007270C / 0x1007267C): the panel read-back, and 0x1003EF0E / 0x1003ED74 / 0x1003F054 (the colour reading
0x10047A5E / 0x100478C4); in the camera views the capture driver 0x10062EDC (0x1006BCF0) and 0x10069E78 3% each (the line
interrupt without its native); at start-up 0x100405CC (0x10049238) 12%.

What I would do first in stage B (not done here): (1) the block cache look-up for v3 with its cache across a page end
(the native exists; it needs the table read from two pages), 2-6% of the heavy frames everywhere; (2) the natives that
make the watchdog call (read-back, colour reading, the octree's) with v3's watchdog routine as a parameter (it pushes two
registers fewer), which removes the 1.28-million frames of the set-up photo and the camera's colour reading; (3) the
camera's line interrupt for v3 (its two differing callees read), for the camera views; (4) the game step itself, the same
work on both ROMs: the object update 0x26A2 / 0x27AE with its helper (0x28CE), 0x1004BEE8 / 0x10043264 and 0x1004A620 /
0x100419B0, which make the step frame just over 27,000 on v3 (about 1,000 instructions saved there would bring the room and the
menus under the budget); they are not natives on the Party either.

### Stage B: v3's heavy frames (13 November)

What stage A left out or did not reach is in, and the game step of the room and the menus is under the budget; scratch
folder `agent_v3b` (evidence `prove_b.py`, `checknr_b.py`; the measuring scripts `s/step.py`, `s/fncalls.py`, `s/tab.py`;
the direct tests `t/t3_*.py`; the deliberately wrong builds `mut3.py`). Nothing of the saved state changed; `pix_machine.c`
and `.h` did not change (the v3 table is still installed by `arm_natives_pix_v3()`, now 50 entries; NAT_MAX 64).

**The block cache look-up across a page end** (`nat_pcache_r`, both ROMs). The table's addresses are now NatRom fields
(`pc_tab`, `pc_r4`, `pc_req`, `pc_ret`); a table that runs across a page end (v3's 0x30002F4C .. 0x3000320B) is read from
its two pages into a copy first. The Party's table lies in one page, so its instance has no copy (the compiler drops the
branch). New for v3 only (`pc_fill`, 0 in the Party's table: its misses decline as before): when no entry matches, the
native does the scan too and stops at the fill's first instruction (0x18E4) with the state the code has there (the 40
pushed bytes, memcmp's push if it ran, r0..r3 as the last entry left them, r5 16, r6 the free entry, sp 40 below, the
flags of `cmp r6, #0`). In v3's room every step makes 3 such misses (5 entries in use with the same key word, so 5
memcmps each): 600 instructions a step.

**The watchdog call.** The Party's 0x10045EE8 -> 0x1006B1DE -> 0x1006B070 is 23 instructions from its first to its pop,
the store 0x5AFA55AA into 0x4000800C the 19th, `push {r4, r5, r6, lr}`, and it leaves r1 0 (`mov r1, r0`) and lr
0x1006B1EF. v3's 0x1003D408 -> 0x1006858C -> 0x10068C48 is 15 instructions, the store the 13th, `push {r4, lr}`, r1
0x5AFA55AA (`ldr r1, =0x5AFA55AA; str r1, [r0, #0xc]`), lr 0x10068595; both leave r0 0, N 0 Z 1, C and V as they were,
r2 r3 untouched (`prove_b.py wd` follows both). These are NatRom fields (`wd_n`, `wd_st`, `wd_r1`, `wd_lr`, `wd_push`),
and the natives that make the call take them: a row's end is 9 (the octree's build) or 12 (the pixels into 8 bits)
instructions besides the watchdog's; the store's time is 5 + `wd_st` into it; the push writes `wd_push` words ending at sp
(v3's leaves the square root's first word at sp-12 in the build; in the octree's search v3's push lies under the square
root's, so the word at sp-80 that the Party's leaves is not written). The octree's search, build and pixels into 8 bits
(`nat_desc_r`, `nat_build_r`, `nat_pxw_r`) are otherwise the same code in v3 (`prove_b.py`: 105, 53 and 31 instructions
from their heads; v3 0x1004683A, 0x1004666C, 0x10046B18 with the return addresses 0x1004689D, 0x100466D7 / 0x10046669,
0x10046B0D). The shutter's read-back (`nat_rdback_r`, v3 0x1003F09E): v3's pixel loop and its calls are the Party's
(0x10066738 / 0x100699A8 / 0x100699EC / 0x10069A44 for 0x1006F54C / 0x1007267C / 0x100726C0 / 0x1007270C, 107
instructions compared), but v3's row end makes no watchdog call: 7 instructions, no store, r0 r1 lr as the last pixel left
them (`rb_wd_ret` 0). Its other addresses are NatRom fields (`rb_*`).

**The colour reading is another routine in v3** (0x1003EF0E; `nat_colour3`, written for v3's code, at its inner loop's head
0x1003EF32): the same frame and mask call, other registers (r4 x, r5 y, r6 the picture, r7 the pixel's address), the
colour conversion 0x1003ED74 the Party's 0x100478C4 instruction for instruction (`col_hsv`), then no table: fixed tests
give the class (7: saturation <= 45 and value >= 100; 8: saturation <= 128 and value <= 100; else by hue: 0 above 330 or up
to 30, then 31..90, 91..150, 151..210, 211..255, 256..285, 286..330 for 1 to 6; any other hue is not counted), and no
watchdog call. Its mask routine 0x2C22 is the Party's 0x2B6C but for three things (`col_mask3`): the size table's address
made in one instruction fewer (0xBD68 directly, the Party's 0xBCDC - 0x20; the 32 bytes the same), 2-bit and 4-bit pixels
taken from the other end of each byte (pixel s at bits 2 (s ^ 3) and 4 (s ^ 1): v3 keeps 4-bit images nibble-swapped, see
below), and the way out when no piece holds the pixel 2 instructions (`mov r0, r1; pop`, the Party's 3). In v3 ip reaches
the loop's head after a counted pixel (nothing overwrites it), so the mask's ip on the not-found way is kept too.

**The camera's line interrupt** (`nat_camline_r`, v3 0x1003DED4): the handler and the capture driver are the Party's up to
the call of 0x100469DE (`prove_b.py`: 145 instructions with 0x10065A18, 0x10062EDC, 0x10068698); v3's 0x1003DECA and
0x10046F64 differ (no test of the scaler object's +0xC bit, a callback through the object's +0xC instead), so v3 takes the
native's first way only, the byte (v3 0x3000061C) clear (52 instructions + 2 per buffer index); with it set the code runs
(`cl_kinds` 0). The byte, the driver's variables (0x3000124C), the flag byte (0x300012A0) and three return addresses
are NatRom fields; the Party's kinds 1 and 2 keep their literals.

**The game step.** Measured first (`s/step.py`: the frames of the room (full 14100..16105) and the menus (care
14100..19600) whose count lies between 20,000 and 60,000, by function and by pc): the room's step frame was 27,322 on
average (596 of 2005 frames over 27,000). Its biggest parts were not the routines stage A named alone but scans: v3
0x100419B0 (the Party's 0x1004A620) walks an array of 40 objects (0x1AC bytes each) three times and 0x100442BC
(0x1004CF40) one of 60 (0x1B0 bytes), skipping those whose flag bit 0 is clear (37 and 42 of them): 1,700 instructions a
step; then the block cache's misses (600), and two leaf functions called 13 times a step: 0x10048146 (an integer square
root by Newton's steps, 71 a call) and 0x100481AE (the nearest index in the 1025-word table at 0x10074080 by halving, 114
a call). The chains, flags4, zskip and pet5 natives of the Party are catch-up natives: they do not run in a step. New
natives for v3's code: `nat_oscan3` at the four loops' heads (0x100419C0, 0x100419EA, 0x10041A14, 0x100442E0: the rounds
that skip, 11 instructions each; f->src picks byte or halfword flag and which registers the round leaves), the block
cache's misses above, `nat_isqrt3` (0x10048146) and `nat_bsrch3` (0x100481AE), each whole from the call (the Party has
the same two at 0x10050D46 / 0x10050DAE; not taken there). The scene node's seven 0x10044992 calls with r5 (v3
0x100432AA, 18 nodes a step, 380 instructions) were left: not needed. After: the room's step frame 23,921 on average,
24,416 at most (0 of its step frames over 27,000); the menus' 24,125 (42 frames over 27,000 between 20,000 and 60,000,
were 1,263: the FRIDGE's list and screen changes, below).

**The catch-up** (the wake-ups' frames over 100,000): the same measurement on the alarm's wake-up (full 59430..59452, five
frames of 100,000 to 480,000) put a fifth of it in v3's 0x1D44, which the Party does not have: v3's loader copies a 4-bit
image with the two pixels of each byte swapped (8 instructions a byte; `nat_nib3` at 0x1D4E, written for v3's code, as
`nat_unpack6`), and most of the rest in the catch-up routines the Party has natives for. Three of them are the same in v3
but for constants (`prove_b.py`, loose walks that list each differing operand): the timer loops (`nat_zskip_r`, v3
0x10004798 / 0x1000481E, the offsets 0xAF0 / 0xB84 for 0xB00 / 0xBA8, 23 and 17 timers for 22 and 18), the four flag
bits (`nat_flags4_r`, v3 0x100017FC: flag bytes 0x30001ECE, return 0x10001805, its tail one instruction shorter) and flag
5 by the stage (`nat_pet5_r`, v3 0x1000435E: the record pointer 0x30002368, the id 0x30001E2A, the stage-1 word
0x30001E30, the flags 0x30001ECE, return 0x100043FF; v3's flag reader compares with 0xA3, the Party's with 0xA2: the
same flags for flags 5 and 6). The chains (0x10004996 -> v3 0x10004410 and the others) are other code in v3 (no
0x10003D02 test at the end; the timer handling follows), so not taken.

**The 6-bit unpacking** (v3 0x1D7A) is in: the new v3 path below reaches it (the album's stickers). The square root
(0x10047ADC) is still out: no v3 path found makes a 16-bit image into 8 bits (v3 has no COOK; CAMERA, the album and its
EDIT, GO OUT, PHONE, CONNECT, NOTEBOOK tried with the baby; GO OUT and PHONE are locked for it). The octree's natives are
in v3's table all the same: checked by the direct tests on v3's code (below), not on a path.

| native (stage B) | Party | v3 | v3's values (NatRom / table) |
|---|---|---|---|
| block cache look-up | 0x17EA | 0x1856 | table 0x30002F4C (across a page end), r4 0x30004F4C, request 0x300052CC, lr 0x18CB, miss -> 0x18E4 |
| octree's search | 0x1004F4BE | 0x1004683A | lr after the square root 0x1004689D; the watchdog (above) |
| octree's build | 0x1004F2F0 | 0x1004666C | 0x100466D7, 0x10046669 |
| pixels into 8 bits | 0x1004F79C | 0x10046B18 | 0x10046B0D |
| read-back of the panel | 0x10047BD6 | 0x1003F09E | lr 0x1003F0A5 / AD / B5, 0x10066775, 0x10069A67, poll 0x10066794, 0x100667A7; no row-end watchdog |
| camera line interrupt | 0x100469EE | 0x1003DED4 | byte 0x3000061C, driver 0x3000124C, flag 0x300012A0, lr 0x1003DEE5 / 0x10062F13, pop 0x1003DEF6; byte clear only |
| 6-bit unpacking | 0x1C74 | 0x1D7A | head |
| timer loops (2) | 0x10004D7C, 0x10004E0C | 0x10004798, 0x1000481E | offsets 0xAF0, 0xB84; 23, 17 timers; exits 0x100047DC, 0x10004878 |
| four flag bits | 0x10001A86 | 0x100017FC | 0x30001ED0, 0x10001805, tail 3 |
| flag 5 by stage | 0x100048E4 | 0x1000435E | 0x30002368, 0x30001E2A, 0x30001E30, 0x30001ECE, 0x100043FF |
| colour reading (v3's own) | (0x10047A82) | 0x1003EF32 | `nat_colour3` |
| object scans (v3's own) | - | 0x100419C0, 0x100419EA, 0x10041A14, 0x100442E0 | `nat_oscan3` |
| nibble swap (v3's own) | - | 0x1D4E | `nat_nib3` |
| integer square root, nearest index (v3's own) | - | 0x10048146, 0x100481AE | `nat_isqrt3`, `nat_bsrch3` |

**A third v3 path** (`ccheck.py --rom roms/pix_v3.bin --path photo`): set-up and hatching, then CAMERA > TAKE PHOTO >
OUTSIDE, the shutter (the panel read back, SAVED!), out, CAMERA > ALBUM: the photo, EDIT > FILTERS / STICKERS, out to the
room; 26557 frames. Every v3 path has the set-up's photo of yourself, which reads the panel back and the camera picture's
colour (16384 pixels, 3 frames each).

**Checked** (13 November, the landed source; `runset_b.py`): v3: `ccheck.py --rom roms/pix_v3.bin` full with `--reload
1500,2700,9000,14000,30000`: 2297 of 2297 pictures, sound (43,386,735 samples), flash (30 erases), power, clock and clock
chip the same; care with `--reload 15000,16100,20500,21400`: 878 of 878, 15,350,536 samples, 42 erases; photo (new) with
`--reload 15500,15928,22000,23500` (the camera view, inside the shutter's read-back, the album's EDIT twice): 961 of 961,
16,995,976 samples, 3 JPEG encodes and 2 decodes the same; each also with `--drop-cache-ram` and with `--no-idle-skips`:
the same. The verify build over the three paths, with and without drop: 6,102,712 (full), 16,786,170 (care), 17,172,163
(photo) calls compared, 0 mismatched; among them, on care: the block cache 70,796 (stage A: 43,839, hits only), the scans
146,567 / 146,579 / 146,613 / 150,909, the nibble swap 254,494, the square root and the nearest index 48,961 / 49,285;
the colour reading 8,177 rounds on each path; the line interrupt 883; on full the timer loops 19,567 / 14,232, the four
flags 10,047, flag 5 1,779; on photo the 6-bit unpacking 1,152. (The read-back cannot be verified that way, as in L29:
natives on against off and its direct test.) Natives on against off over the three paths, with and without drop (`s/m3.py
cmp`): 2260, 800 and 886 checkpoints, 0 differences, flash, clock chip and RAM the same. Direct tests on v3's code
(`t/t3_*.py` with V3=1; the earlier sets' tests with v3's ROM and heads): the octree's search / build / pixels 1500 cases
each, 0 differ (the natives ran 636, 2800, 762 times; the verify build 206, 3,709, 23,761 rounds compared, 0 mismatched);
the read-back 1500 cases with polls and 500 without, 0 differ (870 and 281 runs); the 6-bit unpacking 1500, 0 differ
(1,772 runs; verify 3,612); the colour reading (`t3_colour.py`, the L28 test with v3's registers) 3000 cases, 0 differ
(580 runs; verify 4,839 rounds), and with `FULL=1` every RGB565 value, 0 differ; `t3_math.py` isqrt / bsrch 3000 cases
each, 0 differ (1,780 and 850 runs; verify 612 and 284). Deliberately wrong builds (`mut3.py`, one v3 count or address
each): desc 169 of 400 differ, build 14 of 400, pxw 81 of 400, read-back 80 of 300, colour 24 and 8 of 600 (two
mutants), 6-bit unpacking 105 of 400, isqrt 238 and bsrch 73 of 600; the ones without a direct test caught by the verify
build over a path: the block cache's miss 26,957 mismatched, the scans 293,192, the nibble swap 825, the line interrupt
883, the timer loop 1,622, the four flags 10,047, flag 5 1,779. `prove.py` 34 of 34 the same; `prove_b.py` 12 of 12 the
same (the loose walks list each differing operand); `checknr.py` and `checknr_b.py`: every NatRom value and table entry
as proven, the eight entries written for v3's code listed.
The Party, on the landed build: its `ccheck.py` runs (`--reload 2364,13809`: 2292 of 2292; care `--reload 13956,23630`:
931; photo `--reload 12110,12267,15578,23439,42052`: 1616; cook `--reload 46620,48230`: 1905; full with `--drop-cache-ram`:
2292): everything the same; the verify build over full, care, photo, full with drop, the cold starts, park, rocket,
DOWNLOAD / INVITE / RECEIVE, cook, camview, EXPLORE and EXPLORE left with C at 30 and 4, with and without drop: 0
mismatches, every count as before (full 5,448,892, care 23,954,443, photo 39,486,507); natives on against off on all of
those: the same; the direct tests of the re-templated natives with the Party's ROM (octree 1500 each, read-back 1500 +
500, pread / unpack6 1500, colour 3000, square root 3000): 0 differ; `t_lazy.py` on the four paths, `t_yuv.py`: the same.
Machine code (x86, `asmcmp.py`): the tick, the task switch, `tk_remove`, `fast_run`, `arm_run`, `fast32`, `exec16`,
`exec32` and the natives not re-templated identical instruction for instruction; the re-templated ones the same length
but for the read-back (+16 instructions) and the line interrupt (+8, the same number of memory operands), their stack
frames the same but for the read-back (+16 bytes). (One run of the set ran out of memory with 18 processes at once; its
26 failed jobs, all MemoryError, ran again four at a time and passed.)

**Measured** (stage A's table, the same build kind and stretches: interpreted instructions per frame, natives' and idle
skips' cycles not counted, frames the toy is on; `s/tab.py`), stage A / stage B:

| stretch (path, frames) | mean | median | over 27,000 | over 100,000 | most |
|---|---|---|---|---|---|
| start-up (full 0..700) | 10,754 / 9,816 | 6,395 / 6,395 | 67 / 8 | 3 / 2 | 322,028 / 322,028 |
| set-up menus (full 700..2420) | 16,695 / 14,887 | 13,406 / 12,485 | 520 / 17 | 2 / 0 | 213,433 / 75,542 |
| set-up: the photo of yourself (full 2420..2980) | 25,200 / 13,473 | 8,725 / 8,452 | 94 / 56 | 7 / 0 | 1,279,016 / 48,471 |
| favourites, the egg in space (full 2980..5600) | 16,698 / 14,561 | 6,981 / 6,981 | 724 / 489 | 5 / 1 | 189,827 / 129,114 |
| the egg in the room (full 5600..9594) | 12,930 / 11,793 | 6,981 / 6,981 | 204 / 13 | 2 / 0 | 126,233 / 77,085 |
| wake-up, hatching (full 11770..14100) | 13,676 / 12,302 | 7,299 / 7,299 | 195 / 9 | 2 / 1 | 139,911 / 100,563 |
| the room with the baby (full 14100..16105) | 16,830 / 15,032 | 15,639 / 14,198 | 596 / 1 | 1 / 1 | 705,944 / 337,261 |
| the alarm's wake-up, the room (full 59405..61783) | 18,189 / 15,653 | 6,972 / 6,972 | 783 / 783 | 6 / 5 | 564,035 / 262,685 |
| menus: FEED .. BATHROOM (care 14100..19600) | 17,235 / 15,030 | 15,441 / 14,005 | 1330 / 51 | 13 / 4 | 328,470 / 115,485 |
| the camera views (care 20300..23000) | 15,875 / 14,348 | 8,455 / 8,451 | 468 / 128 | 4 / 1 | 331,001 / 118,016 |
| all of full (16309 frames) | 15,623 / 13,581 | 7,250 / 7,250 | 3185 / 1378 | 28 / 10 | 1,279,016 / 337,261 |
| all of care (21811) | 15,792 / 13,803 | 7,716 / 7,712 | 3871 / 783 | 41 / 9 | 1,279,016 / 322,028 |
| photo: CAMERA, the shutter, SAVED (photo 15050..17500) | - / 13,972 | - / 8,467 | - / 144 | - / 0 | - / 51,320 |
| photo: the album, EDIT, stickers (photo 21000..25800) | - / 15,425 | - / 6,888 | - / 998 | - / 3 | - / 117,883 |
| all of photo (24382) | - / 13,801 | - / 7,241 | - / 2507 | - / 10 | - / 322,028 |

The game step's frame alone (`s/step.py`, the frames between 20,000 and 60,000): the room with the baby 27,322 -> 23,921 on
average, at most 24,416 (596 -> 0 over 27,000); the menus 26,237 -> 24,125 (1,263 -> 42 over 27,000).

**What is left over 27,000** (the measurement says where): (1) heavier step frames than the room with the baby: the room
after the alarm's wake-up (the pet older; 36,354 a step before stage B's last two natives, 33,949 after, 31,451 to 38,317: 0x10041140, the
Party's 0x10049DB0, 5 calls of 550 a step, then the node update 0x10043264, the sprite builder 0x27AE / 0x28CE, the
scene's 0x1004613E), the egg in space and the album's EDIT screens (32,000 to 35,000 a step: the sprite builder with 20 or
more sprites, 0x28CE 150 to 300 a sprite, 0x1004613E, 0x100436EC), and the FRIDGE's list among the menus (27,000 to 27,800,
22 sprites). Bringing those under the budget needs natives for the sprite builder (0x27AE with 0x28CE and its calls
0x23C2, 0x1AB4, 0x1DC0, 0x2688: hundreds of instructions a sprite on many ways), the scene node's update (0x10043264 with
0x1004474A, 0x100445DE, 0x1004463E, 0x100446AC) and 0x10041140: large natives, a design decision (the Party has none for
them either). (2) Over 100,000: screen loads (LZ4, the CRC, the rebuild), the start-up's frame 31 (322,028), the
switch-off (frame 16104, 337,261), the wake-ups' catch-up (the alarm's: 100,000 to 263,000; its chains, other code in v3,
are not natives, and v3's flag reader 0x10003324 is called some 4,000 times a frame from them). (3) The camera views:
the line interrupt with the byte set (v3's other callees) and the capture driver.

Nothing the board app must do differently: the ROM is told apart as before (`pix_rom()`), the new natives are in
`arm_natives_pix_v3()`. Stack: `nat_pcache3` 200 bytes on x86 (no copy of the table: only the entry across the page end,
44 bytes, is copied), `nat_colour3` 632 (the Party's `nat_colour` 856 stays the largest).

## Download codes (13 November)

CONNECT > DOWNLOAD (the ninth menu page, third in its list; the same in v3) shows the camera view and reads a QR code
with the camera: the codes of the Pix's printed and online catalogue, one per downloadable item. Until now no code was
ever read in the emulator, whatever picture the camera saw. The reason was in the hardware model, not in the pictures.

**The camera's strips are JPEG blocks.** The code reader does not use the picture the screen shows. Its frames come from
the camera interface's strips themselves: the capture callback (0x1004699A) copies each 0x1400-byte strip with DMA
channel 0 (0x10046F30 -> 0x10050584) into one of two 0x25800-byte frame buffers (0x30147D40, 0x3016D580 in the runs) and,
when a frame is whole, sends it to the reader's task (0x10046F72). The task makes its picture with 0x10046AB4: per 8-line
band, per 16 x 8 piece of 256 bytes, it takes the first 64 bytes as an 8 x 8 block and the next 64 as the block to its
right and skips 128: **the strip is in the JPEG encoder's MCU order** (64 Y left, 64 Y right, 64 Cb, 64 Cr; the order
scaler mode 3 makes for the encoder, "Taking a photo"). The models stored the sensor's lines one after another (Y Cb Y Cr),
which the scaler, also modelled as reading lines, turned into a correct view: the screen looked right while the reader saw
a picture cut into 32-pixel stripes. The 8- or 16-line strips of the capture block (+0 bit 9) are the heights of 4:2:2 and
4:2:0 MCUs, so the real block evidently writes blocks, and the scaler (which reads the same strip for the view) reads
them; the JPEG decoder, whose strips go only to the scaler, is taken to write the same order.

Now (`pixhw.Capture._line`, `pixhw.mcu_strip`, `JpegDecoder._put`; `cap_line`, `sc_take`, `jd_put` in `pix_hw.c`, the
same bit for bit):
- **Capture**, with 8-line strips (+0 bit 9, always set by the firmware): line r of a strip is stored as row r of each
  16 x 8 piece's four blocks, at piece x 256 + block x 64 + r x 8 from the strip's start (+4 less r lines). Without bit 9
  the lines go one after another as before (never used).
- **Scaler mode 2** (the camera's scaled view and the album's plain mode): a channel 6 transfer of 16 w bytes (w a
  multiple of 16) is one 8-line strip of w pixels in MCU order and is put back into lines as it comes in; other lengths
  are taken as they are (not seen). The camera's 0x1400 is w = 320, the album's decoder strips w = 128.
- **JPEG decoder**: each MCU is written as its four blocks at strip + 256 x MCU (it wrote 8 lines of pixel pairs).
Everything the screen shows is unchanged (checked below); only the bytes in the strip buffers differ. No state layout change.

**The reader** (task "qrdec task" 0x10046B3E, created by 0x10046C2A; its context at [0x30000740]): a C port of ZXing's
QR reader, its error messages in the ROM ("Too little dynamic range in luminance", "Could not find three finder
patterns", ...); an error sets a message pointer at 0x300013C0 and the call returns 0.
- Picture: the Y bytes of the frame's middle **192 x 192 (columns 64..255, rows 24..215)**, 8 bits, into 0x9000 bytes at
  ctx + 0x20. The view on the screen is narrower: the scaler makes 352 x 264 of the 320 x 240 frame and the screen shows
  its middle 128 x 128, which is frame columns about 102..217, rows 62..177. A code may fill more than the view.
- 0x10070778(image {192, 192, Y}, ctx + 0x10, out): a global threshold from a 32-bucket histogram of 9 rows (0x1006D254,
  ZXing's GlobalHistogramBinarizer: the two peaks must be more than 2 buckets apart), the bit matrix (0x1006B670), the
  finder patterns, the alignment pattern and the perspective sampling (0x1006CD0C, the modules into ctx + 0x14), the
  format information, unmasking, codewords, Reed-Solomon correction (0x1006C764) and the data segments (0x1006CA94: the
  bytes into `out`). 1 = found, 0 = not found (`out` then holds the error message).
- The task: found -> slot word 0 and the 0x1000 bytes of `out` copied after it (two slots of 0x1010 at ctx + 0x204C, by
  ctx + 0x2048); not found -> slot word 1; the slot goes on the result queue (ctx + 8), the busy flag ctx + 0x406C is
  cleared and the next frame is taken. About one call every 5 toy frames at camera rate 30.
- The DOWNLOAD scene (0x1000E0FC) polls 0x10046EE6(scene + 0x60) without waiting: 1 = a code was read (scene + 0x6C on:
  the bytes), 0 = nothing or not a code.

**What the game does with the bytes** (0x1000D510; v3 0x1000D516). A catalogue code holds 53 bytes in one byte segment
(version 3, level L, 29 x 29 modules, mask 2): 3 bytes in clear (all codes "MRB"), then 50 bytes XOR a 32-character
key, repeating: the first 32 hex digits of SHA-256 of the 3 clear bytes followed by the 32-character string at 0x10082DD0
(v3 0x10078EB0) (0x10048E28 / 0x10049000 / 0x100491B2). Decrypted: "TMG" (the Party also accepts "TG2"), a type byte (7
= an item; other types carry a pet's profile for PLAYDATE / GIFTS), the item's number, its group, 44 zeros. The item id
is group x 256 + number (0x301F = group 48, accessories, number 31: Apple hat). Then:
- the Party only: a meal or snack (id >> 12 = 0 or 1) is refused if the look-up 0x10000634 finds it (none of the
  catalogue's is);
- 0x1000DCF4 (v3 0x1000DC68): refused if the id is one of 17 at 0x30000034 (v3 0x30000038): 0x0001, 0x0002, 0x1001,
  0x1002, 0x1035, 0x2001, 0x2002, 0x2011, 0x5000..0x5008, and the type must equal the last one received (settings +0xF46,
  v3 +0xF12; 0xFF accepts types 0 and 6 only). Refused or not a code: back to the CONNECT list, no message.
- accepted (0x1000DD58, v3 0x1000DCC8): the type into +0xF46, the id into **settings + 0xFA0** (0x30002408; v3 +0xF6C),
  the flag +0xF44 (v3 +0xF10) = 1; the settings are saved (flash 0x7FC000 / 0x7FE000). The screen: the item on yellow
  rays for about 250 frames, then the room, where it falls from the top and lands beside the pet; when the pet picks it
  up, the item's collection page shows it taking its place (seen with the skateboard: ITEMS). A background (group 80) also
  sets +0x7E and +0x80 and the room changes to it at once.

`qr_catalog.py CATALOGUE [out.csv]` reads the catalogue's pictures without the toy (a hand-written reader for clean
pictures: format information, unmasking, codeword order, segments; no error correction) and decrypts them with the
ROM's string: `qr_catalog.csv` has all 242 pictures (the 240 on the catalogue's pages and two more), group, number,
page, name, level, mask, the payload and its decrypted fields. Every one is "MRB" + "TMG", type 7, its file's number and
group, zeros after: the code names an item, nothing more (no date, region or check value). The two pictures not on any
page, 16-53 and 32-17, are ids 0x1035 and 0x2011 of the refused list.

`qr_picture.py code.png out.yuv [--module 3] [--at X Y] [--mask 0 | --keep]` makes the camera frame: it reads the
picture's payload, encodes it again (with mask 0 unless told otherwise; `qr_catalog.encode` gives every catalogue picture
module for module with its own mask) and draws it black on white at 3 pixels a module in the middle of a 320 x 240 Y Cb
Y Cr frame. Mask 0 because the reader never reads the catalogue's own picture of Strawberry earrings (48-40, mask 2:
"Estimated bottom right corner out of bound." on every try, in both ROMs, at any size and place); with any other mask
it reads at once.

**Checked in the C machine** (from the 2026 cold-start save, DOWNLOAD as `m_exp.py PIXPATH=download`): with
`qr_picture.py`'s frames, mask 0, 3 pixels a module, all 240 catalogue items accepted in the Pix Party and in v3 (v3 from
its own set-up, the pet grown to a child, CONNECT > DOWNLOAD), 16 and 17 frames after the code reached the camera; the two
extra codes read and refused; with the catalogue's own modules all but 48-40. The code is read from 2 to 6 pixels a
module wherever the code with a quiet zone of 4 modules lies inside the 192 x 192 window; not when part of it is
outside, not mirrored, not inverted (light on dark), not with dark and light 20 apart (120 / 140; 100 / 150 is read).
The earlier frames of 3 and 4 pixels a module are read now; the 7-pixel one (203 pixels) does not fit the window, the
mirrored ones never read.

**Cost**, Pix Party, measuring build: a call that finds nothing is about 2.1 to 2.2 million interpreted instructions
(the Y picture 0x10046AB4 about 47%, the bit matrix 0x1006B670 25%, the finder search 0x1006D974 / 0x10072364 /
0x1006D514 the rest); the room's own work in the camera view is about 20,000 a frame. A successful call is about 4.0
million. From the code reaching the camera to the reader's task leaving: 16 frames, 10.35 million instructions (two calls
on frames without the code, then the successful one), 609,000 a frame on average, 2.09 million at most. On the board,
which interprets about 27,000 instructions in a 13.3 ms frame (2 million a second), a call that finds nothing is about
1.1 s and a successful one about 2 s: about 2 to 3 s from the code appearing to the "received" screen, while the toy's
own frames crawl (the camera view is CPU-bound by the reader whether or not a code is shown).

**The host's hook** (13 November, built; C machine only, the Python reference has none). On the board the camera route is
not usable: the reader keeps the toy at about 1.6 frames a second and a camera frame comes every few real seconds. So a
host may answer the reader itself, a deliberate intervention like choosing the camera's picture, off unless asked:

    void pix_qr_host(int on);                                 // default off; kept across pix_init, not machine state
    int  pix_qr_give(const uint8_t *payload, uint32_t n);     // at most 0x7F bytes (a catalogue code: 53); 1 = too long
    int  pix_qr_waiting(void);                                // 1 until the toy's decoder has taken it

With it on, two entries in the native table (`arm_natives_qr` in `arm_core.c`, appended by `idle_apply` after the ROM's
natives, with or without `pix_natives`; never in the verify build) stand in for the reader task's two calls:
- the picture step, Party 0x10046AB4 (called only from 0x10046B92), v3 0x1003DF9C (from 0x1003E074): returns at once.
  Its only output, the 192 x 192 Y picture at ctx + 0x20, is read by nothing but the decoder.
- the decoder, Party 0x10070778 (only from 0x10046BA8), v3 0x1006797C (from 0x1003E08A), r2 = out: with a payload
  waiting, its n bytes and a 0 go to `out` through the core's own stores and r0 = 1, and the payload is taken; otherwise
  r0 = 0 and nothing is written. That is exactly what the decoder leaves after a read: filled with 0xAA beforehand, `out`
  held the 53 bytes and one 0 after a real read, the message and its 0 after a failure, nothing else (both ROMs). The
  error pointer 0x300013C0 the decoder sets on a failure is read only inside the decoder (its 11 users all lie in
  0x1006C000..0x10072800), so it is left alone.
- Both return to lr (`bx lr`); r1-r3, r12, lr and the flags stay as at the entry. What follows each call reads none of
  them: after the picture step `ldr r0, [r5]` (v3 `[r6]`), stores, `add.w`, `mov`, `adds r0, #0x18` (flags set) and the
  decoder's call; after the decoder `cmp r0, #1`, then either `ldr r0, [sp]; str r7 (v3 r5), [r0], #0xC; mov r2, r8 (v3
  movs r2, #0x80); mov r1, r4; bl memcpy` or `ldr r0, [sp]; str r6 (v3 r7), [r0]` and the queue send with r1, r2, r3
  set first. Each entry costs **1 cycle**, the return's: the program's call instruction has been charged already, and
  with 1 the entry always fits the cycles left before the next event, so it never falls back to running the real
  routine. The toy's timers and clock go on from there as after any instruction.
- An entry declines (the program's code runs) only if lr is not that one call's return.

The payload is the host's, outside the saved state (`arm_core.c`): one waits at a time, a new one replaces it, it is
taken by the next decoder call, kept by `pix_state_load` and dropped at the toy's power-up (switching on, and
`pix_init`). `qr_catalog.csv`'s `payload_hex` is what to give for a catalogue item; anything else goes through the
game's own checks (a refused id or a foreign payload: back to the list without a message).

Checked (C machine, both ROMs):
- **Hook off, the machine as before:** the build before and the build with the hook side by side, every frame (picture,
  registers, cycles, power, clock, sound; flash and clock chip at the end): Party full, care, photo, cook, v3 full, care,
  photo, 0 differ; a camera read of 48-18 in DOWNLOAD (pictures, interpreted instructions every frame, the item, the
  flash), Party and v3, 0 differ. The standing set on the hook's build (`agent_qr/runset_qr2.py`, 56 jobs): `ccheck.py`
  Party full / care / photo / cook with their reloads and full with drop 2292 / 931 / 1616 / 1905 / 2292, v3 full / care /
  photo with reloads 2297 / 878 / 961, all identical; the verify build and natives on against off over full, care, photo,
  DOWNLOAD / INVITE / RECEIVE, cook, camview, EXPLORE and EXPLORE left at camera rates 30 and 4 (with drop too), v3 full /
  care / photo: 0 mismatches, 0 differences; `t_lazy.py` four paths 0 different; `t_yuv.py` 0.
- **A download through the hook** (from the DOWNLOAD screen, the payload given 60 frames in), against the camera read of
  the same code: Party one item of each group (00-38, 16-30, 32-05, 48-18, 64-09, 80-12, 96-03), v3 32-05, 00-38, 64-09:
  the same item id and flag in the settings and in the saved flash copies, the same pages written, the same screens
  (the item on the rays, the room, the item falling in, the background for 80-12); the rays' sparkles and the pet's
  animation phase differ, as they do whenever the read lands on another frame (two camera runs whose read falls on the
  same frame are identical frame for frame).
- A refused id (16-53, 0x1035) given: taken, back to the CONNECT list, no item, as with the camera. A download code given
  in PLAYDATE > INVITE or GIFTS > RECEIVE: refused the same way (back to their list). With the hook on and nothing given,
  INVITE and RECEIVE through to the room are frame for frame the same as with the hook off (11,016 and 11,064 frames,
  flash and settings the same).
- Nothing given: the screen stays, C leaves it as before. Interpreted instructions a frame in the view, Party: 18,932 on
  average (at most 36,573) against 461,072 (1,450,180) at camera rate 30; 13,511 (22,510) against 132,548 (1,956,846) at 4.
  v3: 21,149 (41,766) against 463,288 (1,452,480); 13,015 (21,242) against 131,884 (1,907,655).
- From the give: at camera rate 30 taken 1 frame later, the flag 3 (v3 2), the rays 13 (v3 171); at rate 4 taken 13
  frames later (the next camera frame), the flag 15 (v3 14), the rays 197 (both). The long gaps are the camera's stop on
  the way out, which waits for the scaler (the toy's code at 0x1006C16E / v3 0x1006335A, "Taking a photo"): the same
  wait follows a camera read at rate 4 and leaving the view with C (about 170 frames); it depends on where in the camera
  frame the stop falls, not on the hook.
- Saved while a payload waits and loaded (it stays), or saved with the screen up and loaded into a fresh DLL with the hook
  set again and the payload given: the same 600 frames as without the save, both ROMs. Hook on, natives on against off:
  700 frames, 0 differ, flash and RAM the same, both ROMs.

At camera rate 4 (the board's setting) the read came 29 toy frames after the code reached the camera (the next whole
camera frame, then one call of 3.9 million). v3 is the same reader (0x1006797C walks the Party's 0x10070778 instruction
for instruction over 4,741 instructions; its picture 0x1003DF9C is 0x10046AB4's code): a call that finds nothing is
2.09 million there, the room 28,000 a frame.

**Checked** (13 November, the landed source; scratch folder `agent_qr`, `runset_qr.py`, `oldnew.py`): the C machine before
and after the change side by side, every frame (picture, registers, cycles, power, clock, sound), at the end flash and
clock chip: Party full 67,622 frames, care 25,512, photo 44,644 (the album's 32 strips), cook 52,130; v3 full 67,793,
care 23,986, photo 26,557: 0 differ. `ccheck.py` full `--reload 2364,13809` 2292 of 2292; care `--reload 13956,23630` 931;
photo `--reload 12110,12267,15578,23439,42052` 1616; cook `--reload 46620,48230` 1905; full `--drop-cache-ram` 2292; v3
full `--reload 1500,2700,9000,14000,30000` 2297, care `--reload 15000,16100,20500,21400` 878, photo `--reload
15500,15928,22000,23500` 961: pictures, machine state, sound, flash and JPEG counts the same everywhere. The verify build
over full, care, photo, DOWNLOAD / INVITE / RECEIVE, cook, camview, EXPLORE and EXPLORE left at camera rates 30 and 4,
and v3 full, care, photo: 0 mismatches; natives on against off over the same (the camera paths also with drop on): 0
differences, RAM the same; `t_lazy.py` on the four paths: 0 of 94,954 late pictures different; `t_yuv.py`: 0 of 16,777,216.

### The heap: deleted tasks and the idle skip (13 November)

With the host's hook on, the owner's toy froze on the board on the third visit to DOWNLOAD: FreeRTOS's malloc-failed hook
(Party 0x4EE4, v3 0x4FC4) printing "malloc failed %d" for ever. The cause was not the hook and not the toy: it was the
emulator's idle skip, and a camera read leaked the same way (it even fails on the second visit).

- The code reader lives in a task of its own ("qrdec task", created by 0x10046C2A / v3 0x1003E102 with a stack of 0x800
  words) and three queues; while it is up the FreeRTOS heap (heap_4, its free count at 0x30001338, v3 0x30001234) has
  10,944 bytes less. On the way out the scene deletes the queues (464 bytes back) and the task deletes itself (`vTaskDelete
  (NULL)` after its reply to 0x1001). A task that deletes itself is freed later by the idle task:
  prvCheckTasksWaitingTermination (Party 0x6204, v3 0x62E4) gives back its TCB and stack while
  uxDeletedTasksWaitingCleanUp (0x300012E8, v3 0x300011E4) is not 0.
- The idle loop is `0x6258: bl 0x6204; ldr r0, [r6]; cmp r0, #1; bls 0x6258` (v3 0x6338, `bl 0x62E4`). The core skipped
  it at 0x6258 itself, the `bl` (README "Timing and load": it was taken to "only re-read two counters"), so the cleanup
  never ran: every task that deleted itself kept its memory. 10,480 bytes a visit to DOWNLOAD, INVITE or RECEIVE; the
  set-up's photo leaves 4,336 more. From the room (22,208 free) a visit leaves 11,728, the next 1,248, and the third
  cannot create the task. On the real toy the idle task runs the loop and frees them.
- Now (`arm_idle_unless`, `arm_core.c`; the machine sets the counter's address per ROM in `idle_apply`, `pixpc.py` the
  same in the reference): the idle loop is skipped only while that counter is 0; while it is not, the loop runs as code
  and frees the tasks, and the skip resumes. Not part of the saved state (set again on every power-up and state load).
- The hook itself: the picture step it skips only writes the 192 x 192 Y buffer, which nothing but the decoder reads;
  the decoder it answers takes a 4,608-byte bit matrix from the same heap and gives it back before it returns, writes
  `out` and its error pointer. A hooked visit and a camera-read visit leave the heap the same.

Checked (C machine, camera rate 4, from the room, each visit followed until the room again): before the change, both ROMs,
three visits left with C: free 22,208 -> 11,728 -> 1,248, the third "malloc failed"; three camera reads: 11,728, then
"malloc failed" on the second. After it: ten visits with an item given through the hook (all seven groups), ten left
with C, and ten mixed (items, C, INVITE and RECEIVE left with C), and five camera reads with the hook off, in each ROM:
every item accepted, the heap 11,264 free while the reader is up and back to 22,208 after every visit, no "malloc
failed". On the ccheck paths the change shows from the set-up's photo on (Party frame 2470, v3 2642): the CPU's
registers and cycles (the idle task's cleanup runs), never a picture, a sample of sound or the flash; the heap ends at
22,208 instead of 17,872. Both machines (C and the reference) have it, so ccheck finds them the same.

### Set L31: the clock switch's two waits (13 November)

Choosing CONNECT > DOWNLOAD (also PLAYDATE > INVITE, GIFTS > RECEIVE, their way out, and the other scenes that call it)
runs the CPU clock switch (Party 0x10047CF8, v3 0xD1A in the boot code, reached through the stub 0x100624F6), which waits
twice, back to back, while the confirm jingle plays. In the C machine each took one whole busy toy frame (Party frames
7658 / 7659 after the choice at 7624: 1,250,884 and 1,220,069 interpreted instructions; v3 860 / 861 after 826:
1,279,169 and 1,208,788); on the board about a second each, and the jingle broke up.
- **The jingle's end, feeding the watchdog** (Party 0x10047D14: `bl 0x10045EE8; bl 0x10047E42; cmp r0, #0; beq`; v3 0xD36:
  the same through the stubs 0x9644 -> 0x1003D408 and 0x9720 -> 0x1003F1DA, `movw / movt ip; bx ip`). The melody test
  loads the note player's pointer (Party 0x3000310C, v3 0x30002F00) and returns 1 when it is 0; the watchdog call is the
  one of "A second ROM" (NatRom `wd_*`). A round: 33 instructions in the Party, 31 in v3, the store of 0x5AFA55AA into
  0x4000800C the 20th / 17th. The pointer is RAM that only the CPU writes; the note player that clears it runs from a
  FreeRTOS software timer, so after a tick (an event).
- **The display's blanking** (`bl 0x100712A0; cmp r0, #0; bne` at 0x10047D28 while +0xB4 bit 1 of 0x40050000 is set, then
  `beq` at 0x10047D30 while it is clear; v3 0xD4A / 0xD52 through the stub 0x9766 -> 0x100684A4, the same four
  instructions: `ldr r1, =0x40050094; ldr r0, [r1, #0x20]; ubfx r0, r0, #1, #1; bx lr`). 7 instructions a round (v3 10),
  the read the 3rd (6th). The bit is the end-of-frame flag or the blanking (`pix_hw.c`, "The display's blanking bit"); it
  changes only at the machine's frame points (a run's end), by the CPU's writes (none in the loop) or in the display's
  interrupt (an event), and reading it has no effect. On the paths only the beq loop goes round (the bit is clear when
  the bne is reached).

Natives (`arm_core.c`, `ARM_COLD`; NAT_MAX 64: the Party now 50 entries, v3 53, plus the hook's two): `nat_mwait` /
`nat_mwait3` at the jingle wait's head, `nat_vbwait` / `nat_vbwait3` at both heads of the blanking wait (`f->src` 1 for
the bne, 0 for the beq); one body each (`nat_mwait_r`, `nat_vbwait_r`) taking the ROM's NatRom, whose new fields are
`cs_stub` (the stub's 3 instructions in v3, 0 in the Party), `mw_ptr`, and ip as v3's stubs leave it (`mw_ip`
0x1003F1DB, `vb_ip` 0x100684A5); everything else comes from the table entry's pc (lr after a call is head + 5 or + 9)
and the watchdog's `wd_*`. Both do as many whole rounds as fit before the next event (the verify build one) and stop at
the head, as `nat_waitb`:
- the jingle wait, while the pointer is not 0: r0 0, r1 as the watchdog leaves it (`wd_r1`), lr after the melody test's
  call, ip the stub's (v3), the flags of `cmp r0, #0`, the watchdog's push below sp ({r4, r5, r6, lr} / {r4, lr}); the
  watchdog's stores as one store through the core's own path at the last one's time, the epoch and the write count
  stepped for each (as `nat_colour`). Declines: the pointer 0 (the code makes the round that leaves) or not memory, an
  IT block, the stack unaligned or its push not plain RAM in one page or over the pointer, 0x4000800C memory, the budget
  under a round.
- the blanking wait, while the bit is as the head waits on: r0 the bit, r1 0x40050094, lr after the call, ip the stub's
  (v3), the flags of `cmp r0, #0`; each round's read counted (the epoch and the read count stepped for each), the last
  one made through the core's own path at its time. When that read says the loop ends there, it is taken back (epoch,
  count, cycle count as before) and the code makes it itself, so a decline leaves nothing behind (unlike the scaler
  stop's wait, L28). Declines besides: 0x400500B4 memory, an IT block, the budget.
The verify build: a prediction of these four whose round an event cut (the epoch moved on) and that is past its cycles
can only end as interrupted, so it is dropped then (`native_verify_at`, these kinds only). Without that, the jingle's
last predicted round (the timer task clears the pointer inside it, the code leaves the loop and never comes back to the
head) held up every later check until the next clock switch; v3's blanking wait was never compared.

Interpreted instructions (the measuring build, natives on; camera rate 4, the host's hook on; Party from the 2026
cold-start save, v3 from `agent_qr`'s snapshot `v3child`), the 120 frames from the choice, before / after:

| | Party (choice at 7624) | v3 (choice at 826) |
|---|---|---|
| all 120 frames | 4,162,519 / 1,719,678 | 4,032,558 / 1,538,933 |
| the jingle wait's frame (+34) | 1,250,884 / 4,771 | 1,279,169 / 2,558 |
| the blanking wait's frame (+35) | 1,220,069 / 23,341 | 1,208,788 / 11,955 |
| frames over 27,000 | 13 / 11 | 14 / 11 |
| most in a frame | 1,250,884 / 39,093 | 1,279,169 / 35,983 |

Hardware reads and writes counted by the core in those frames are the same before and after (Party 37,785 writes in
+34; 102,430 reads and 14,605 writes in +35; v3 41,200; 81,589 and 12,357): the natives charge them all, the frames'
cycles are now native (+34 1,246,113 cycles in 15 calls; +35 480,348 in 6 and 716,380 in 8). What is still over 27,000
there: the CONNECT list's game-step frames from the choice to +27 (every third frame, Party 37,800 to 39,100, v3 34,000
to 34,700; Party 0x26A2 22%, 0x1004EDC2 7%, 0x1000C536 5%, 0x1004A620 4%; v3 0x28CE 13%, 0x27AE 9%, 0x1004613E 8%,
0x1000C60E 6%: the sprite builder and the scene's step, as in stage B's "What is left") and the camera view's first frame
(+36: 30,271 / 35,983). The screen-load frames just before the waits (+31 to +33) are interpreted 7,500 to 20,600 but
1.24 to 1.27 million native cycles each: CRC-16 (0x10045B08 / B16, v3 0x1003D028 / 36; about 1.27 million cycles in +31
and in +33) and LZ4 (0x1005EA32 / 30, v3 0x10055E32 / 30; about 0.93 million in +32, with 0.2 million of CRC), the
DOWNLOAD screen's resources being loaded and checked; on the board their cost is those natives' host time, not counted
here.

Checked (`agent_wait`, `runset.py`, 90 jobs, all passing):
- the verify build over the Party's DOWNLOAD / INVITE / RECEIVE (`explore/m_exp.py`, PIXPATH, camera rates 30 and 4; the
  same at both): 0x10047D14 26,165 / 120,741 / 119,268 rounds compared, 0x10047D30 51,171 / 51,172 / 58,026, 0
  mismatched (interrupted 6 / 22 / 11 and 5 / 4 / 4); v3's DOWNLOAD (`v3dl.py`: `v3child`, CONNECT > DOWNLOAD, 1500
  frames of the camera view, C three times; 4,308 frames) at 30 and 4: 0xD36 27,080, 0xD52 40,758, 0 mismatched. The
  bne heads (0x10047D28, 0xD4A) are never entered with the bit set on these paths: the direct tests cover them. Every
  other native's counts on those paths are the build before's but xTaskIncrementTick's, 3 to 12 fewer (a tick inside a
  predicted round is not predicted); the standing verify runs (full, care, photo, the ccheck paths and the camera paths
  below) do not reach the clock switch and give the counts as before.
- natives on against off (pictures 888 and 565, registers, cycles, power, clock, sound every frame; flash, clock chip,
  RAM): the Party's three paths at 30 and 4 and with drop-cache-ram at 4, v3's DOWNLOAD at 30, 4 and with drop: 0
  differences.
- `t_direct_cs.py` (the Party's and, with V3=1, v3's code; 3000 cases each kind on the machine build: the pointer 0 or
  not, the stack in RAM, across a page end, unaligned, on a missing page, over the pointer, in flash; the flag set or
  clear (the state's remembered register patched, since the firmware's frame interrupt always clears it); registers,
  flags (IT blocks too), budgets 1 to 400,000, a third with a SysTick landing in it): 0 differ (the natives ran 954 /
  2,427 / 1,343 / 2,300 times); the verify build 1500 cases each: 0 differ, 298,953 / 3,193,238 / 534,478 / 2,767,031
  rounds compared, 0 mismatched. Deliberately wrong builds (`mut.py`, 400 cases each): the Party's jingle round one
  long 74 differ, its epoch one high 76, v3's round one long 117, v3's pushed lr wrong 43; the Party's blanking round one
  long 248, the read not taken back on a decline 148, v3's round one long 224, v3's ip wrong 167.
- with the host's hook on, camera rate 4 (`hookitem.py`): CONNECT > DOWNLOAD, the payload given 300 frames after the
  choice, 1500 frames: Party 48-18 and v3 32-05 accepted (item 0x3012 / 0x2005, flag 1, taken 312 frames after the
  choice in both); the new build with natives on, off and the build before, every frame from 5 before the choice:
  pictures, registers, cycles, power, clock, sound the same, the settings' flash copies, the whole flash, the clock
  chip and RAM the same.
- the standing set: `ccheck.py` Party full `--reload 2364,13809` 2292 of 2292, care `--reload 13956,23630` 931, photo
  `--reload 12110,12267,15578,23439,42052` 1616, cook `--reload 46620,48230` 1905, full `--drop-cache-ram` 2292; v3 full
  `--reload 1500,2700,9000,14000,30000` 2297, care `--reload 15000,16100,20500,21400` 878, photo `--reload
  15500,15928,22000,23500` 961: pictures, state, sound, flash the same; the verify build over full, care, photo, the
  m_park DOWNLOAD / INVITE / RECEIVE, cook, camview, EXPLORE and EXPLORE left at 30 and 4, v3 full / care / photo: 0
  mismatched; natives on against off over the same (the camera paths also with drop): 0 differences; `t_lazy.py` on the
  four paths: 0; `t_yuv.py`: 0 of 16,777,216.

### The clock switch and the timers' clock (13 November)

After any visit to a code-reading screen (CONNECT > DOWNLOAD, PLAYDATE > INVITE, GIFTS > RECEIVE) the emulated toy's
sound was 1.6875 times too high and stayed so until a power-down (the owner heard it on the board): the cursor beep 1113.1
Hz instead of 659.6, a frame 2,160,000 cycles instead of 1,280,000. The cause was in the ARM core, not in the timers: it
had no NVIC software trigger (STIR, 0xE000EF00), so the boot ROM's clock change never happened, while SysTick was
reprogrammed for the new clock anyway.

**What the clock switch does** (Party 0x10047CF8, v3 0xD1A; r0 = MHz, raised to 96 if lower: of the callers 102 / 87 ask
for 48, 11 / 9 for 96, 8 / 6 for 162, the code-reading screens). Read from the code and seen in the C machine:
1. the current clock from the boot ROM's 0x3F6E (via 0x1006B4E0): the source at 0x4500000C bits 2:0 (4 = the PLL / 2:
   0x3F32, 12 MHz x (0x45000004 bits 9:4 + its fraction)), shifted right by 0x45000010. If it is already the one asked
   for, return.
2. the two waits of Set L31 (the jingle's end, the blanking); the melody player stopped (0x10047DAC); the MPU off
   (0x441A), interrupts off (`msr primask, 1`);
3. 0x423E(MHz x 10^6): the wanted clock into 0x1800001C, interrupt 63 enabled (0xE000E104 = 0x80000000) and triggered
   through STIR (0xE000EF00 = 0x3F); pending while primask is set;
4. 0x42C6(MHz x 1000): SysTick for 1 ms at the new clock (the count scaled, reload MHz x 1000 - 1);
5. interrupts on: interrupt 63 (0x432A) runs: 0x41E2 -> 0x406A sets the PLL (0x45000004 bits 9:4 = MHz / 6, the fraction,
   bit 10 the update; 0x500 at 96 MHz, 0x5B0 at 162), 0x1800001C's value read back through 0x3F6E into 0x18000014 (the
   clock the boot ROM's delays 0x3F08 count with), the RAM controller's timing for half of it (0x3844 at 0x40040000) and
   half of it into 0x18000018 (48 / 81 MHz: the bus clock; the "48 MHz" this file used to name);
6. the MPU on; timer 3 set up again (0x1004FB5C(3): its settings block +0 = 0x3F6E's clock, then its reload: 1 kHz, 96,000
   or 162,000); the melody player enabled (0x10047D8C); the sound-on bit (0x10047E52).
Each note does the same as step 6 for timer 6 (0x10047DBA -> 0x1004FB5C(6)): the period register is the current clock in
MHz x the note's period in µs. So the firmware assumes that the timers count at the CPU clock and recomputes every reload
from the clock it reads back from the PLL; it never assumes a fixed timer clock.

**The clock tree, as the firmware needs it:** SysTick, the timers (3 and 6 at least, so the sound) and the boot ROM's
delay loops all at the CPU clock (96 or 162 MHz); the RAM controller at half of it. Nothing in the code points to a
peripheral clock that stays at 96 MHz. With that reading the toy's pitch and its tick rate are the same at either clock,
because the firmware reprograms both. Certain: the register writes and the arithmetic above. A judgement, not checked on
a real toy: that the real timers do count at the CPU clock (the firmware's recomputation only makes sense if they do).

**Before:** the core ignored the STIR write, so interrupt 63 never ran: the PLL stayed at 0x500 and 0x18000014 at 96 MHz, so
0x3F6E kept saying 96 MHz, but SysTick was set for 162 (step 4 does not ask the PLL). The machine's clock (`hw_cpu_hz()`,
`pixhw.cpu_hz`: (SysTick reload + 1) x 1000) became 162 MHz, the timers counted at it, the firmware computed their reloads
for 96: notes and timer 3 x 1.6875. On the way out the switch to 96 found 0x3F6E already saying 96 and returned at step 1,
so it stayed like that until the next power-up.

**Now** (`arm_core.c`, `scs_write32`): a write to STIR makes external interrupt (value & 0x1FF) pending, as a write of its
bit to the pending register. Nothing else changed: the timers, SysTick, the sound (`pix_audio.c` takes its cycles-to-samples
rate from `hw_cpu_hz()`), the camera's line timing (`hw_cpu_hz() / (fps x lines)`), the frame's length (`hw_cpu_hz() / 75`)
and the clock chip (per frame) were already right for any clock the firmware really sets. The Python machine runs the same
core (`pix_ref_win.dll`), so both have it. `pix_win.dll` (not rebuilt) does not. In the C machine, into DOWNLOAD and back:
the PLL 0x500 -> 0x5B0 -> 0x500, 0x18000014 96 -> 162 -> 96 MHz, SysTick reload 95,999 -> 161,999 -> 95,999, timer 3's
reload 96,000 -> 162,000 -> 96,000, a 1351 µs note 129,696 counts at 96 MHz and 218,862 at 162.

Checked (`agent_wait`, `runset2.py`, `notes.py`, the coordinator's `pitch2.py`):
- note pitches (clock / timer 6's period at every frame), CONNECT > DOWNLOAD left with C, then the menu's presses again:
  before the fix, after the visit the beep was 1113.1 Hz (659.6 before it) and C's note 1249.1 (740.2); now 659.6 and
  740.2, in both ROMs. FreeRTOS ticks a frame 13 / 14 (13 1/3) before, in and after the visit, in both builds. The clock
  chip is the same as in the build before. `pitch2.py` (the loudest 30 ms after each press, hook on and off): the menu's
  A after a visit 1104 / 1017 Hz before (Party / v3, hook on) and 603 / 617 now (619 / 636 before the visit; this
  measure varies by note), frames 1,280,000 cycles again after the visit.
- the toy's paths that never enter CONNECT are frame for frame what they were (the build before and this one side by
  side, every frame: Party full 67,622, care 25,512, photo 44,644, cook 52,130; v3 full 67,793, care 23,986, photo
  26,557: 0 differ, flash and clock chip the same), and the verify build over the standing paths gives the counts it gave
  before.
- the L31 natives on the fixed model: the verify build over the Party's DOWNLOAD / INVITE / RECEIVE at 30 and 4: 0x10047D14
  26,165 / 120,741 / 119,268 compared, 0x10047D30 113,921 to 121,680 / 99,943 to 99,950 / 106,883 to 106,902 (more than
  before: the way out now switches back and waits again), 0 mismatched; v3 DOWNLOAD: 0xD36 27,080, 0xD52 87,890 / 92,123,
  0 mismatched; natives on against off there (30, 4, drop at 4): 0 differences; the direct tests on the verify build as
  before; with the hook: Party 48-18 and v3 32-05 end in the same item, flag, settings flash and whole flash as the build
  before (natives on against off: 0 frames differ; against the build before the frames differ from the clock switch on,
  as they should).
- the standing set: `ccheck.py` Party full / care / photo / cook with their reloads and full with drop 2292 / 931 / 1616 /
  1905 / 2292, v3 full / care / photo 2297 / 878 / 961, all identical; the verify build and natives on against off over
  the other paths: 0 mismatched, 0 differences; `t_lazy.py` 0; `t_yuv.py` 0.
Interpreted instructions in the 120 frames after the choice (the Set L31 table): Party 1,719,678 -> 1,721,934, v3
1,538,933 -> 1,540,108. The switch's frames now also run interrupt 63 and the PLL code, and the boot ROM's delays count at
162 MHz; most in a frame 43,162 / 37,138 (+36).

## The board on its cell (15 November)

What the board app (`firmware/pix`) does to save the cell, and how to see what it saves. Nothing of this is in the two machines:
the toy runs the same frames either way.

While the toy is switched on nothing is saved: the chip runs at 240 MHz (a usual room frame needs about half of what it can
do, the heavy screens all of it) and the panel is lit at the menu's brightness. While it is switched off (most of a day):

- **at once** the panel is off and asleep and the touch chip sleeps (`inputTouchOn`, from the renderer task). The touch chip
  scans at full rate whenever it is awake; the owner chose that the keys wake the toy and the glass does not. Its wake-up is
  a reset, and it is read again 200 ms later.
- **2 s later** the chip's clock goes to 80 MHz, the speaker amplifier off and the sound chip (ES8311) into its standby
  (`boardAudioStandby`: volumes to nothing, converters and references off, clocks off; its power register 0x0D then reads
  FC). On the frame that wakes the toy, a key's or its own clock chip's (a pet that calls), `powerFull` sets the sound chip
  up again from its reset (`boardAudioResume`) and `powerAmp` switches the amplifier on 30 ms later; the toy's wake-up
  takes about half a second before its first sound. The first five standbys after a start read the sound chip's 70
  registers before and after and print how many differ (register 0x45 is not touched by the chip's reset and is put back
  by hand).
- **on the cell** (a cell fitted, no USB power) the chip light-sleeps up to 250 ms at a time (50 ms before), and never past
  the frame on which the toy's clock chip wakes it (`pix_wake_frames`), so a call comes on time. Keys A and C end a sleep
  at once. Key B is the power chip's: after each sleep the renderer task is asked to read the keys (`screenPollNow`), and
  `boardReadKeys` (TamaBoard) now takes "pressed and released between two reads" as a tap where it used to lose it.

**The battery log.** The power chip gives the cell's per cent and voltage, not the current, and a log taken over USB never
sees the light sleep, so the drain is read from a file: every 5 minutes one line into `/pix_battery.csv` on the card
(`batlog.cpp`; written only while the toy is off, so a card write never holds up a frame), and serial `L` prints it. The
columns: the board's time and up time in seconds, per cent, millivolts, power (B cell, U USB, C charging, N no cell), and
for the 5 minutes just past the seconds the toy was on, the chip was in light sleep and at the slow clock, then the
brightness (1 to 5), the game (0 Party, 1 v3) and a note (a start, with the reset reason).

Testing notes: a board log that sends `S` every 2 s keeps the board out of the slow state (any serial byte holds it off
for 3 s), so listen without sending; serial `Z` (light sleep on USB power) can drop the USB port until the next restart.

Checked on the board: the standby reached (0x0D reads FC), the wake by key A at 13:13:44 with the sound chip's registers
back as before but for 0x45, the touch chip awake again and the toy's sound normal to the owner's ear; with 0x45 put back (the build flashed 13:15) the wake at 13:27:19 read all 70 registers as before the standby; the
log's first line written and printed.

**The first run on the cell (15 November, 14:31 to 16:21, 77% to 70%).** The light sleep works: with the toy off the chip was
asleep 97 to 99% of each 5 minutes, and the toy still switched itself on (33 s, twice in the hour). The drain while off was
77% to 74% in 65 minutes (3938 to 3905 mV), about 3% an hour; about 7 minutes of play took 74% to 72%. There is no figure
from before these changes to compare with (the Tamagotchi app's note is about 2% an hour with its screen off), so what they
save is still not known, and the gauge moves in whole per cents: an hour is a coarse reading.

**Where the power goes while the board sleeps (16 November).** A night on the cell settled the figure: 93% to 67% in 8.8 hours
with the toy off, 2.9% an hour, asleep 296 to 297 of every 300 seconds, no restart. That is only a quarter of what playing costs,
where a board truly asleep should be far below it. The power chip measures no current, so `src/app/survey.cpp` measures steps in
the cell's voltage instead (serial `i`, `r`, `Y`, `y`, `u`; the header has the method). Its scale is the charger: 200 mA of
charge current moves the cell by 50.4 mV, 0.25 mV per mA. Results, each good to about 1 mA:

| Measured | At the cell |
|---|---|
| the whole board at rest, awake at 80 MHz (the step as the USB cable is pulled, charger off) | 47 to 48 mA |
| light sleep instead of awake at 80 MHz | saves 18 to 20 mA |
| so asleep | about 27 mA (2.9% an hour of a cell of about 930 mAh) |
| sound chip running instead of standby | 12 mA |
| touch chip awake instead of asleep | 4 mA |
| panel on and black instead of asleep | 4 mA |
| 240 MHz idle instead of 80 MHz idle / one core busy at 240 MHz | 7 mA / 13 mA |
| microphone chip as `boardMicOff` leaves it instead of its driver's full stop | 0.9 mA (+-0.6) |
| motion sensor with its "sensor disable" bit set | 2.5 mA MORE: left as found |
| **the memory card taken out** (the owner, on the panel's cue) | **22 to 26 mA less** |

So the card is nearly all of it: it has no power switch on this board (the schematic: the slot hangs on the always-on 3.3 V
supply) and this card idles at over 20 mA. The SD library ends an access by raising the select line and nothing else; ten idle
bytes clocked afterwards (`pixFlashCardRest`) changed nothing measurable (the test on USB power, with the USB supply's own
voltage as the gauge: 2.3 mV per mA through this cable, the card test +1.6 mV, +-0.7). Not tried: another card, and the card's
native SD mode in place of SPI. Two things the survey taught the hard way: a light sleep with USB power present stops this
chip's USB port until the app restarts (the first run did, the cable having gone back in early: the survey now ends its cell
tests the moment USB power is back), and the charger must be switched on again whatever happens (it is, also at every start).

**Another card (16 November, evening).** The owner moved everything to an 8 GB card (`tools/cardcopy.py`, next paragraph: 3,377
files, 157.8 MB, 40 minutes to the PC, 50 onto the card, the toy held still throughout) and the survey's cable and card steps were
run again, same method and scale:

| Step | 128 GB card (morning) | 8 GB card |
|---|---|---|
| cable pulled, the board at rest and awake at 80 MHz | -12.2 and -11.8 mV: 47 to 48 mA | -4.6 mV: about 18 mA |
| card taken out | +6.4 mV largest step, +5.5 mV end against start: 22 to 26 mA | +1.8 mV largest step, -0.9 mV end against start: nothing clear above the drift, at most about 7 mA |
| card put back (not yet started by the app) | -5.0 / -10.7 mV | -4.0 / -6.3 mV |

So this card rests where the other never did, and a card just put in draws a lot until the app has started it. The figures do not add
up to the milliamp (18 mA awake less the 18 to 20 mA the light sleep saved in the morning leaves nothing), so what the board draws
asleep now is for a night on the cell to say, against the 2.9% an hour of the old card.

**The night on the 8 GB card (16 to 17 November).** Off the charger at 18:10 at 100%, back on at 12:20 at 88%: 18.1 hours. Asleep
with the toy off from 18:12 to 07:42, 13.5 hours: 100% to 92%, 0.59% an hour, against 2.9% with the 128 GB card; the settled part
from 22:17 to 07:42 (the gauge falls faster just below full) 95% to 92%, 0.32% an hour, the cell 4.1 mV an hour. With the cell
of about 930 mAh that is 3 to 5.5 mA for the whole board asleep, where it was about 27 mA. Asleep 94% of the time: the share
fell to 253 to 270 of 300 s between 00:07 and 02:50 and rose again by itself (the same kind of dip as the morning before, cause
not looked at). Two software restarts while the owner used it in the morning (07:53, 09:59), of the kind the menu makes.

**The whole card over USB (16 November).** The owner has no card reader, so the move to another card goes through the board:
`tools/cardcopy.py` (`pull`, `check`, `push`, `move`, `resume`, `list`) talks to the Pix app, which got serial `l` (every file and
folder, in the card's order), `O/path` (a file to the PC, as the Smart app's), `o/path` (only its size and checksum as the card
gives it back), a general `F/path,bytes` (any file the card does not have yet; `F/folder/,0` makes a folder; nothing on the card is
ever written over except a camera picture), `H` (holds the toy still after writing back everything it changed, so the files are of
one moment; `H` again or 15 minutes without a serial byte lets it go on, and the time is paid back as time off is), `E` and `m`
(let go of the card, start the one in the slot: the card can be changed with the board running while the toy is held), `D/path`
(removes only the board's own logs and `/cardcopy_*` test files) and `Q` (restart, only when the app is stopped). All of them need
the toy off; `l`, `O`, `o`, `F`, `m` and `D` also work when the app has stopped for want of the game's image, which is what a new
card looks like. The tool listens for a `[pix]` line before it sends anything (the stopped and the held app say so every 5 s).
Measured on an empty 8 GB card: 110 KB/s writing, 220 KB/s to the PC, 1.2 MB/s for a checksum. One lesson: a refusal that says
"... is on the card already" contains "ready"; the tools now wait for `[sdput] ready` in full (`boardlink.py` too), since file bytes
sent after a refusal are read as commands.

**The key pins and the light sleep (the restart whenever key C was held, found the same day).** After that run a key held
longer than 0.3 s restarted the board, and went on restarting it at every start while it was held ("Interrupt wdt timeout
on CPU1", in `gpio_isr_loop`). The chain: `gpio_wakeup_enable(pin, low level)` before a sleep also writes "low level" into
the pin's interrupt type and `gpio_wakeup_disable` leaves it there (serial `V` shows it: type 4 after the disarm); a restart
of the program (the menu's version switch, a crash) does not reset the pin registers; Arduino's `pinMode` keeps the type it
finds and enables the pin's interrupt when it is not "none"; the touch pin's interrupt service then has an interrupt with no
handler that never ends while the key is down. Fixed in two places: `boardBegin` (TamaBoard) clears both key pins' type and
enable at every start, before anything attaches a pin interrupt, and says so when it found something; `powerRest` calls
`boardKeysNoInterrupt()` after every sleep. Serial `v` prints the pins' settings (all 0 is right). Checked on the board with
`V` (type 4 after the disarm, 0 after the clean-up); the clean-up at a start has not been seen finding anything, since a
flash resets the pins. The Tamagotchi and Smart apps armed the same pins: both were built with the clean-up (at start, and
after each sleep in their `power.cpp`) and flashed the same day at 16:57; neither had been run since when this was written.

## Game selection inside each app (15 November)

The board holds three programs (the Tamagotchi app, the Smart app, the Pix app) and one runs at a time. The "Switch
Tamagotchi" list used to exist only in the Tamagotchi app, so "Game selection" in the Pix or Smart menu saved the game and
restarted the chip into that app to show it: about 3 s of black panel, where iD L's list is there at once (the owner's two
videos). Now each of the two shows the list itself, on its menu's canvas over its own dimmed picture:

- `firmware/libraries/TamaBoard/src/board_games.{h,cpp}`: `boardGamesList` names the same games in the same order as the
  Tamagotchi app's list (the ROM in the chip's flash, the ROMs in / and /roms of the card told apart by their reset vector,
  then "smart" and "pix" where installed). Its table of vectors and titles is a copy of that app's `ROM_PROFILES`
  (`firmware/tama/src/app/romcard.cpp`): a row added there is added here. `boardGamesStart` sets what the chip starts next.
- `firmware/pix/src/app/menu.cpp` and `firmware/smart/src/app/menu.cpp`: the list's rows, colours, "playing" mark, position
  and footer are the Tamagotchi app's (`menus.cpp`). C goes back to the menu; the app's own entry closes the menu; any other
  entry blanks the panel, saves this game and restarts straight into the chosen one (no second list, and Pix to Smart no
  longer passes through the Tamagotchi app). A ROM other than the one the Tamagotchi app played last starts with its
  reset-button press, as when that app switches games itself.
- The Smart app keeps the table in PSRAM while the list is open: its internal RAM had no 1.4 KB left (the link failed by
  1,272 bytes with it as a static).

Pix serial `G` prints the list (13 games read from the card in about 190 ms on the owner's board, the same 13 in the same
order as the Tamagotchi app's list in the owner's video). The Tamagotchi app is unchanged; its start-up list (the `pickgame`
flag) is still what the Smart app's serial `X` uses.

**No taps in the menus.** The Tamagotchi app's menu code has taps on its rows, but they are compiled out
(`TOUCH_FEATURE = false` in its `app.h`): none of its menus take a touch. Taps were added to the Pix and Smart menus the
same evening on a misreading of that code and taken out again within the hour at the owner's word ("the others don't let
you select a device with tap ... it's not needed at all"). The menus of all three apps are worked with the keys only. (The
removed version is kept in `backups/taps_removed/`.) Read from the Smart app's code while doing this, not seen on the
board: a touch on the panel while the Smart's menu is open is still handed to its game as a tap once the menu closes.

## Credits

The memory-map names for the SNC73xx family (program RAM, flash cache window, mask ROM, mailbox RAM) were cross-checked against
[capybara](https://github.com/infinition/capybara), an emulator of the newer SNC73410 in the Tamagotchi Paradise (GPL-3.0), and against
GMMan's notes on the SNC7330 boot ROM. No code was taken from either.
