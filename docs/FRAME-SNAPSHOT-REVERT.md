# Smart: drawing from a frame snapshot (9 November 2026), and how to undo it

## What it fixes

On taps, black lines sometimes showed on the Smart's picture for about a second.

The board draws the picture on core 0 on its own 50 ms timer, while the game runs on core 1. At the start of each frame the game rewrites its sprites, and then their palettes. Much of the home room's backdrop is made of sprites. A picture drawn between those two writes got sprites in an all-black palette.

On the board a render overlaps that moment for only a row or two, so it showed as a thin line. Only bands that change are redrawn, so the line stayed until its band changed again.

This was reproduced on the PC core: at frame 361 of the test run, sprite 7 (64×64) is set while its palette (0x140–0x143) is still zero. The test script is `midframe.py`.

## What changed

- **The renderer** reads the picture registers (0x7000–0x71ff), the palette and the sprite list through pointers. Normally these are the live ones. Files: `firmware/smart/src/core/smart_ppu.h`, `tools/smart/pc_core/smart_ppu.h`.
- **The core** has three new calls (in `firmware/smart/src/core/smart_lib.h` and `smart_if.h`, `tools/smart/pc_core/smart_lib.c`):
  - `sm_frame_snap_request()` asks for a copy.
  - The game's core then takes it at the next frame interrupt (`snap_take`, about 7 KB in PSRAM).
  - `sm_frame_snap_ready()` says it is there.
  - `sm_picture565_snap()` draws from it.

  The camera's read-back still draws live, on the game's core.
- **The display task** (`firmware/smart/src/app/screen.cpp`, `makePicture`) asks for a copy and waits for it, reading input meanwhile. If none comes within 40 ms, for example while the game is stopped or restarting, it draws live as before.
- **The console** (`firmware/smart/src/app/console.cpp`):
  - `J0` draws live (the old way) until the next restart.
  - `J1` switches the copy back on.
  - `S` shows `frame copy 1/0`, the last wait, and how often no copy came in time ("missed").
  - The `J` setting is not saved; the copy is on at every start.

## How to undo it

**Quick, for testing, with no rebuild:** send `J0` over serial. It lasts until the next restart.

**For good:** copy the saved originals back, then rebuild and flash app1. The saved copies are in `backups/before_snapshot_fix_2026-11-09/` in the project:

| Saved copy | Goes back to |
| --- | --- |
| `firmware_core\smart_ppu.h`, `smart_lib.h`, `smart_if.h` | `firmware/smart/src/core/` |
| `firmware_app\screen.cpp`, `screen.h`, `console.cpp` | `firmware/smart/src/app/` |
| `pc_core\smart_ppu.h`, `smart_lib.c` | `tools/smart/pc_core/` |

These are the files exactly as they were before this change. Any later edits to them would be lost by copying them back.

To undo by hand instead:
- In `screen.cpp`, call `sm_picture565(picture)` again in place of `makePicture()`. That alone restores the old behaviour.
- The rest is unused when nothing calls it.
