#include "tamago.h"

#include <SD.h>
#include <board_games.h>
#include <board_loading.h>
#include <dirent.h>
#include <esp_heap_caps.h>
#include <math.h>

#include "../tamago/tamago_core.h"
#include "app.h"
#include "audio.h"
#include "battery_meter.h"
#include "buttons.h"
#include "cardsave.h"
#include "core_exports.h"
#include "display.h"
#include "power.h"
#include "game.h"
#include "layout.h"
#include "menus.h"
#include "romcard.h"
#include "ui.h"

constexpr uint32_t KEY_HOLD_MS = 120;         // a tap is held at least this long: the toy wakes on the key and then reads it
constexpr uint64_t RUN_MAX_US = 100000;       // never run more than this much toy time in one pass (after a menu the clock restarts)
constexpr uint64_t CATCH_UP_MAX_US = 2000000;  // time the toy fell behind (the screen coming on, a picture saved) is run in the next passes, up to this
constexpr uint32_t SAVE_EVERY_MS = 60000;
constexpr uint32_t FIGURE_WINDOW = 8192;      // the figure is read through a window of this size: the game fetches a few bytes at a time
constexpr int FIGURE_CD_PINS = 1;             // the two "cart detect" pins of a normal figure (see docs/notes/tamago.md)
constexpr uint32_t ROM_BYTES_TAMAGO = TG_ROM_SIZE;   // 640 KB
constexpr uint32_t ROM_BYTES_FRIENDS = 0xC0000;      // 768 KB
constexpr int PICTURE_TOP = (LCD_PX - TAMAGO_H * 8) / 2;  // the 48 x 31 picture is drawn 8x, centred in the square

static TamaGo *core = nullptr;
static uint8_t *windowCopy = nullptr;  // internal RAM for the bank window (see tamagoStart)
static uint8_t *romImage = nullptr;
static uint32_t romBytes = ROM_BYTES_TAMAGO;
static TgModel romModel = TG_MODEL_TAMAGO;
static uint64_t soundStartUs = 0;
static bool resyncWanted = true;
static bool testMode = false;            // the factory test is running: the game's own state waits in its .sav
static uint32_t forcedKeysUntil = 0;     // keys held for the toy regardless of the buttons (A+B+C at the test mode's power-on)
static uint8_t forcedKeys = 0;

// ---- colours: a pale green LCD ----------------------------------------------------------------------------------------------------

static uint16_t rgb(int r, int g, int b) {
  return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}
uint16_t tamagoColour(int shade) {
  static const uint16_t PALETTE[4] = {rgb(206, 218, 176), rgb(148, 164, 128), rgb(84, 100, 82), rgb(26, 32, 28)};
  return PALETTE[shade & 3];
}

// ---- the ten icons: five above the picture, five below ------------------------------------------------------------------------------
// On the toy they are printed on the LCD glass (the ROM only switches them on and off), so the art is not in the ROM. Which icon does what was
// found by selecting each one and looking at the screen it opens (docs/notes/tamago.md, friends.md).
// The Tama-Go and the Friends have a set each: the 20 x 20 icon art of the Paramix Tama-Go / Friends emulator (Paramix-Studio/t7/src/app/icons.h,
// icons_friends.h), put in the middle of a 24 x 24 square and drawn 2x.
static const char *const GO_ICON_ART[TAMAGO_ICONS][24] = {
    {  // 0 status: a gauge dial
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        "........########........",
        "......##........##......",
        ".....#............#.....",
        "....#...#......#...#....",
        "....#....#....#....#....",
        "...#..#..........#..#...",
        "...#...#.#......#...#...",
        "...#.....#..........#...",
        "...#.#....#.......#.#...",
        "...#..#...#......#..#...",
        "....#......##......#....",
        "....#.....#..#.....#....",
        ".....#...#....#...#.....",
        "......#..#....#..#......",
        "......#..######..#......",
        ".......###....###.......",
        "........................",
        "........................",
        "........................",
    },
    {  // 1 meal: a chef
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        "........##.##.##........",
        ".......#..#..#..#.......",
        ".......#........#.......",
        "........##......#.......",
        ".........#....##........",
        ".........#....#.........",
        ".........######.........",
        "........#......#........",
        ".......#..#..#..#.......",
        "......#...#..#...#......",
        "......#...#..#...#......",
        "......#..........#......",
        "......#..#....#..#......",
        ".......#..####..#.......",
        "........#......#........",
        ".........######.........",
        "........................",
        "........................",
        "........................",
    },
    {  // 2 toilet
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        "...............###......",
        "..............##..#.....",
        "..............#...#.....",
        ".............##...#.....",
        ".............#...##.....",
        ".......#######...#......",
        "......##......#..#......",
        ".....##..###...##.......",
        ".....#..#..#....#.......",
        ".....###..#....##.......",
        ".....#.#.#....#.#.......",
        ".....#..######..#.......",
        "......#........#........",
        ".......#......#.........",
        "......#........#........",
        ".....############.......",
        "........................",
        "........................",
        "........................",
    },
    {  // 3 play: a door with a knob
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        ".........######.........",
        "........##....##........",
        ".......##......##.......",
        ".......#..####..#.......",
        ".......#.##..##.#.......",
        ".......#.#....#.#.......",
        ".......#.#....#.#.......",
        "......####....#.#.......",
        "......####....#.#.......",
        "......####....#.#.......",
        ".......#.#....#.#.......",
        ".......#.#....#.#.......",
        ".......#.#....#.#.......",
        ".......#..####..#.......",
        ".......#........#.......",
        "........########........",
        "........................",
        "........................",
        "........................",
    },
    {  // 4 discipline: a figure with sparkles
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        ".....#...##...##........",
        "......#.####.####.......",
        "....#...#########.......",
        ".....#.#.........#......",
        ".......#.........#......",
        "....##.#.........#......",
        ".......#.........#......",
        "........#.......#.......",
        ".........#.....#........",
        ".........#......#.......",
        "........#........#......",
        "........#...#...##......",
        ".......#...#....#.......",
        ".......#...#....#.......",
        "......############......",
        "......############......",
        "........................",
        "........................",
        "........................",
    },
    {  // 5 call: a face with a speech bubble
        "........................",
        "........................",
        "........................",
        "........................",
        "...............####.....",
        ".............##....##...",
        ".............#......#...",
        ".............#......#...",
        ".............#.....##...",
        "..............#.###.....",
        "..............##........",
        "........#####...........",
        ".......#.....#..........",
        "......#.......#.........",
        ".....#...#.#...#........",
        ".....#...#.#...#........",
        ".....#.........#........",
        ".....#..#...#..#........",
        "......#..###..#.........",
        ".......#.....#..........",
        "........#####...........",
        "........................",
        "........................",
        "........................",
    },
    {  // 6 medicine: a bag with a cross
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        "..........####..........",
        ".........#....#.........",
        "........#......#........",
        "........#......#........",
        ".......##########.......",
        "......#..........#......",
        ".....#.....##.....#.....",
        ".....#.....##.....#.....",
        ".....#.....##.....#.....",
        ".....#..########..#.....",
        ".....#..########..#.....",
        ".....#.....##.....#.....",
        ".....#.....##.....#.....",
        ".....#.....##.....#.....",
        ".....#............#.....",
        "......############......",
        "........................",
        "........................",
        "........................",
    },
    {  // 7 heart sending waves
        "........................",
        "........................",
        "........................",
        "........................",
        "..................#.....",
        "...................#....",
        ".................#..#...",
        "..................#..#..",
        "................#..#....",
        ".................#......",
        "........##....##........",
        ".......####..####.......",
        "......############......",
        "......############......",
        "......############......",
        "......############......",
        ".......##########.......",
        "........########........",
        ".........######.........",
        "..........####..........",
        "...........##...........",
        "........................",
        "........................",
        "........................",
    },
    {  // 8 notebook: an open book
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        ".....###........###.....",
        "....#...##....##...#....",
        "....#.....#..#.....#....",
        "....#......##......#....",
        "....#.##........##.#....",
        "....#...##....##...#....",
        "....#..............#....",
        "....#.##........##.#....",
        "....#...##.....#...#....",
        "....#..............#....",
        "....#.##........##.#....",
        "....#.........##...#....",
        "....#..............#....",
        "....#.###......###.#....",
        ".....#...##..##...#.....",
        "...........##...........",
        "........................",
        "........................",
        "........................",
    },
    {  // 9 friends: a face linked to another
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        "........###.............",
        "......##...##...........",
        "......#.....#...........",
        ".....#..#.#..#..........",
        ".....#.......#..........",
        ".....#.#...#.#.###......",
        ".....#..###...#...##....",
        "......#............#....",
        "......##...#..#.....#...",
        "........###.#.#####.#...",
        "............#..#.#..#...",
        ".............#.....#....",
        ".............##...##....",
        "...............###......",
        "........................",
        "........................",
        "........................",
        "........................",
    },
};
static const char *const FRIENDS_ICON_ART[TAMAGO_ICONS][24] = {
    {  // 0 status: a scale
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        ".........######.........",
        "......###......###......",
        ".....#............#.....",
        ".....#.#..#..#..#.#.....",
        ".....#..#......#..#.....",
        ".....#............#.....",
        ".....#.....##.....#.....",
        "......#...####...#......",
        "......#..######..#......",
        ".......##########.......",
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
    },
    {  // 1 meal: fork and spoon
        "........................",
        "........................",
        "........................",
        ".....#.#.#.....###......",
        "....#.#.#.#...#...#.....",
        "....#.#.#.#..#.....#....",
        "....#.#.#.#..#.....#....",
        "....#.....#..#.....#....",
        "....#.....#..#.....#....",
        ".....#...#....#...#.....",
        "......#.#......#.#......",
        "......#.#......#.#......",
        ".....#...#....#...#.....",
        ".....#...#....#...#.....",
        ".....#...#....#...#.....",
        ".....#...#....#...#.....",
        ".....#...#....#...#.....",
        ".....#...#....#...#.....",
        ".....#...#....#...#.....",
        "......###......###......",
        "........................",
        "........................",
        "........................",
        "........................",
    },
    {  // 2 toilet
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        "...............###......",
        "..............##..#.....",
        "..............#...#.....",
        ".............##...#.....",
        ".............#...##.....",
        ".......#######...#......",
        "......##......#..#......",
        ".....##..###...##.......",
        ".....#..#..#....#.......",
        ".....###..#....##.......",
        ".....#.#.#....#.#.......",
        ".....#..######..#.......",
        "......#........#........",
        ".......#......#.........",
        "......#........#........",
        ".....############.......",
        "........................",
        "........................",
        "........................",
    },
    {  // 3 play: an open door
        "........................",
        "........................",
        "........................",
        "........................",
        "......###########.......",
        "......###.......#.......",
        "......#..#......#.......",
        "......#...#.....#.......",
        "......#....#....#.......",
        "......#.....#...#.......",
        "......#.....#...#.......",
        "......#.....#...#.......",
        "......#...#.#...#.......",
        "......#...###...#.......",
        "......#...#.#...#.......",
        "......#.....#...#.......",
        ".......#....#####.......",
        "........#...#...........",
        ".........#..#...........",
        "..........#.#...........",
        "...........##...........",
        "........................",
        "........................",
        "........................",
    },
    {  // 4 heart sending waves
        "........................",
        "........................",
        "..................#.....",
        "...................#....",
        ".................#..#...",
        "..................#..#..",
        "................#..#....",
        ".................#......",
        "......###.....###.......",
        ".....##..#...#####......",
        "....##.####.#######.....",
        "....#.#############.....",
        "....###############.....",
        "....###############.....",
        ".....#############......",
        "......###########.......",
        ".......#########........",
        "........#######.........",
        ".........#####..........",
        "..........###...........",
        "...........#............",
        "........................",
        "........................",
        "........................",
    },
    {  // 5 mail: an envelope with a heart
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        ".....##############.....",
        "....##............##....",
        "....#.#..........#.#....",
        "....#..#..#..#..#..#....",
        "....#....######....#....",
        "....#....######....#....",
        "....#....######....#....",
        "....#..#..####..#..#....",
        "....#.#....##....#.#....",
        "....##............##....",
        ".....##############.....",
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
    },
    {  // 6 collection: a treasure chest
        "........................",
        "........................",
        "........................",
        "........................",
        ".....#..................",
        "....###.................",
        ".....#..##########......",
        ".......#...#....#.#.....",
        "......#...#....#..#.....",
        "......#...#....#.##.....",
        "......###########.#.....",
        "......#...#....#..#.....",
        "......#...#....#..#.....",
        "......#...#....#..#.....",
        "......#...#....#.#......",
        "......#...#....##.......",
        "......##########........",
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
    },
    {  // 7 friends / memory: an open book
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        ".....###........###.....",
        "....#...##....##...#....",
        "....#.....#..#.....#....",
        "....#......##......#....",
        "....#.##........##.#....",
        "....#...##....##...#....",
        "....#..............#....",
        "....#.##........##.#....",
        "....#...##.....#...#....",
        "....#..............#....",
        "....#.##........##.#....",
        "....#.........##...#....",
        "....#..............#....",
        "....#.###......###.#....",
        ".....#...##..##...#.....",
        "...........##...........",
        "........................",
        "........................",
        "........................",
    },
    {  // 8 medicine: a bag with a cross
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        "..........####..........",
        ".........#....#.........",
        "........#......#........",
        "........#......#........",
        ".......##########.......",
        "......#..........#......",
        ".....#.....##.....#.....",
        ".....#.....##.....#.....",
        ".....#.....##.....#.....",
        ".....#..########..#.....",
        ".....#..########..#.....",
        ".....#.....##.....#.....",
        ".....#.....##.....#.....",
        ".....#.....##.....#.....",
        ".....#............#.....",
        "......############......",
        "........................",
        "........................",
        "........................",
    },
    {  // 9 attention call: two faces
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        "........................",
        "........###.............",
        "......##...##...........",
        "......#.....#...........",
        ".....#..#.#..#..........",
        ".....#.......#..........",
        ".....#.#...#.#.###......",
        ".....#..###...#...##....",
        "......#............#....",
        "......##...#..#.....#...",
        "........###.#.#####.#...",
        "............#..#.#..#...",
        ".............#.....#....",
        ".............##...##....",
        "...............###......",
        "........................",
        "........................",
        "........................",
        "........................",
    },
};

void tamagoIcons(uint8_t *shades) {
  if (core)
    tg_icons(core, shades);
  else
    memset(shades, 0, TAMAGO_ICONS);
}

uint32_t tamagoIconRow(int icon, int row) {
  static uint32_t masks[2][TAMAGO_ICONS][TAMAGO_ICON_ART];
  static bool built = false;
  if (!built) {
    for (int k = 0; k < TAMAGO_ICONS; k++)
      for (int y = 0; y < TAMAGO_ICON_ART; y++)
        for (int x = 0; x < TAMAGO_ICON_ART; x++) {
          if (GO_ICON_ART[k][y][x] == '#')
            masks[0][k][y] |= 1u << (TAMAGO_ICON_ART - 1 - x);
          if (FRIENDS_ICON_ART[k][y][x] == '#')
            masks[1][k][y] |= 1u << (TAMAGO_ICON_ART - 1 - x);
        }
    built = true;
  }
  return masks[romModel == TG_MODEL_FRIENDS][icon][row];
}

// ---- ROM ----------------------------------------------------------------------------------------------------------------------------

// 1 = Tama-Go (640 KB, reset $CC00, NMI $D26B at 3FFA), 2 = Tamagotchi Friends (768 KB, reset $CC00, NMI $D224 at FFFA), 0 = neither.
static int romKind(File &f, size_t size) {
  uint8_t vectors[6] = {0};
  if (size == ROM_BYTES_TAMAGO) {
    f.seek(0x3FFA);
    f.read(vectors, 6);
    return (vectors[2] == 0x00 && vectors[3] == 0xCC && vectors[0] == 0x6B && vectors[1] == 0xD2) ? 1 : 0;
  }
  if (size == ROM_BYTES_FRIENDS) {
    f.seek(0xFFFA);
    f.read(vectors, 6);
    return (vectors[2] == 0x00 && vectors[3] == 0xCC && vectors[0] == 0x24 && vectors[1] == 0xD2) ? 2 : 0;
  }
  return 0;
}

bool tamagoLooksLikeRom(File &f, size_t size) {
  return romKind(f, size) != 0;
}

bool tamagoIsFriendsRom(File &f, size_t size) {
  return romKind(f, size) == 2;
}

bool tamagoHasFigures() {
  return romModel == TG_MODEL_TAMAGO;
}

bool tamagoRomLoad(File &f, size_t size) {
  romModel = romKind(f, size) == 2 ? TG_MODEL_FRIENDS : TG_MODEL_TAMAGO;
  romBytes = (uint32_t)size;
  if (!romImage)
    romImage = (uint8_t *)heap_caps_malloc(TG_ROM_MAX, MALLOC_CAP_SPIRAM);
  if (!romImage)
    return false;
  f.seek(0);
  size_t done = 0;
  while (done < size) {
    const size_t got = f.read(romImage + done, min<size_t>(size - done, 16384));
    if (!got)
      return false;
    done += got;
    boardLoadingProgress(gfx, 20 + (int)(done * 75 / size));  // the loading screen's bar (romcard.cpp put it up): 20 to 95 %
  }
  return true;
}

// ---- sound: the game plays a square wave by writing +A / -A to the sound register once per timer-0 interrupt ---------------------

static inline double wallSeconds() {
  return (esp_timer_get_time() - soundStartUs) / 1e6;
}

// The toy's own clock for its sounds: its CPU cycles, set against the board's clock when the game (re)starts and moved on by the time
// it lost. A note used to be stamped with the board's clock at the moment the core happened to run it, so a pause of the core (the
// screen coming on for a call took 0.8 s) held a note on and squeezed the next ones together (COM6, 26 November). Stamped in the toy's
// time they keep their lengths; the sound plays 400 ms behind while the screen is dark, which covers such a pause.
static double toyOffset = 0;
static inline double toySeconds(const TamaGo *c) {
  return toyOffset + (double)c->cycles / TG_CLOCK_HZ;
}

static void publishTone(double t, float hz, uint8_t on) {
  auto *ev = &E->tone_ev[E->tone_ev_w % TONE_EV_N];
  ev->cyc = 0;
  ev->t = t;
  ev->freq = hz;
  ev->duty = 0.5f;
  ev->on = on;
  E->tone_ev_w++;
}

// The notes wait SOUND_LOOKAHEAD of toy time before the sound task gets them, so a note can be judged by what follows it: pressing B on a
// game in the GAME menu starts the confirm beep (554 Hz) and 26 ms later the game's start-up tune cuts it off. On the real toy that 16 ms
// low blip is not heard under the tune; on the board it was a beep at the same moment as the tune (the user, 26 November). Dropped: a note
// shorter than 20 ms whose next note (pitch glitches of a few ms aside) starts within 15 ms and lasts 21 ms or more. Key beeps (notes of
// 17 to 19 ms one after another) and melodies keep every note. The sound follows that much further behind (tamagoLoop, E->emu_secs).
constexpr double SOUND_LOOKAHEAD = 0.060;
struct PendingTone {
  double t;
  float hz;
  uint8_t on;
};
static PendingTone pendingTones[48];
static int pendingCount = 0;

static void pushTone(double t, float hz, uint8_t on) {
  if (pendingCount == (int)(sizeof pendingTones / sizeof pendingTones[0])) {  // full (should not happen): the oldest goes as it is
    publishTone(pendingTones[0].t, pendingTones[0].hz, pendingTones[0].on);
    memmove(pendingTones, pendingTones + 1, (pendingCount - 1) * sizeof pendingTones[0]);
    pendingCount--;
  }
  pendingTones[pendingCount++] = {t, hz, on};
}

// Is the note starting at pendingTones[i] one nobody would hear? `now`: the toy's time, for a note still sounding.
static bool inaudibleNote(int i, double now) {
  const double end = i + 1 < pendingCount ? pendingTones[i + 1].t : now;
  if (i + 1 >= pendingCount)
    return false;  // still sounding: not short
  if (end - pendingTones[i].t < 0.004)
    return true;  // a pitch glitch: the game sets the next pitch a moment before the note
  if (end - pendingTones[i].t >= 0.020)
    return false;
  for (int k = i + 1; k < pendingCount; k++) {
    if (!pendingTones[k].on)
      continue;
    const double kEnd = k + 1 < pendingCount ? pendingTones[k + 1].t : now;
    if (kEnd - pendingTones[k].t < 0.004)
      continue;
    return pendingTones[k].t - end < 0.015 && kEnd - pendingTones[k].t >= 0.021;
  }
  return false;
}

// Passes on every note that has waited long enough (all of them with `all`).
static void flushTones(double now, bool all) {
  int n = 0;
  while (n < pendingCount && (all || now - pendingTones[n].t >= SOUND_LOOKAHEAD)) {
    const PendingTone &p = pendingTones[n];
    if (!(p.on && inaudibleNote(n, now)))
      publishTone(p.t, p.hz, p.on);
    n++;
  }
  if (n) {
    memmove(pendingTones, pendingTones + n, (pendingCount - n) * sizeof pendingTones[0]);
    pendingCount -= n;
  }
}

// A note ends when the game stops flipping the wave, not only when it writes 0: between the notes of a melody it just stops (the timer-0
// interrupt no longer writes), leaving the last level on the register, and every note rang on until the next one began. The real toy
// is silent there: its melodies go beep, gap, beep (the user's video of a real Tama-Go beside the board, 26 November). T7Emu does the
// same from the game's own sound state ("notes rang on after their envelope", Paramix-Studio/t7/README.md).
static bool toneOn = false;
static float toneHz = 0;
static uint64_t lastSoundWrite = 0;  // CPU cycle of the game's last write to the sound register
static uint32_t lastSoundPeriod = 0;

static void endToneIfQuiet(uint64_t nowCycles) {
  if (!toneOn)
    return;
  const uint64_t quiet = max<uint64_t>(3ull * lastSoundPeriod, TG_CLOCK_HZ / 500);  // three flips missed, at least 2 ms
  if (nowCycles - lastSoundWrite > quiet) {
    pushTone(toyOffset + (double)(lastSoundWrite + lastSoundPeriod) / TG_CLOCK_HZ, toneHz, 0);  // silent from the flip that did not come
    toneOn = false;
  }
}

static void onSound(TamaGo *c, uint8_t value) {
  endToneIfQuiet(c->cycles);
  const uint32_t period = 0x10000u - c->t0pre;  // CPU cycles between two interrupts: the wave flips every one
  lastSoundWrite = c->cycles;
  lastSoundPeriod = period;
  if (value) {
    const float hz = period ? (float)TG_CLOCK_HZ / (2.0f * (float)period) : 0.0f;
    if (hz < 60.0f || hz > 12000.0f)
      return;
    if (!toneOn || fabsf(hz - toneHz) > toneHz * 0.02f) {
      pushTone(toySeconds(c), hz, 1);
      toneOn = true;
      toneHz = hz;
    }
  } else if (toneOn) {
    pushTone(toySeconds(c), toneHz, 0);
    toneOn = false;
  }
}

// ---- figures ------------------------------------------------------------------------------------------------------------------------

static char figurePath[FIGURE_PATH_MAX] = "";
static File figureFile;
static bool figureOpen = false;
static uint8_t *figureWindow = nullptr;
static uint32_t figureWindowBase = 0, figureWindowLen = 0;

static const char *figureKey() {
  static char key[16];
  snprintf(key, sizeof key, "tgf%08x", (unsigned)game.hash);
  return key;
}

// The core asks for bytes of the figure's ROM. They come from the file through a window.
static void figureRead(void *, uint32_t offset, uint8_t *buffer, uint32_t count) {
  while (count) {
    if (!figureWindowLen || offset < figureWindowBase || offset >= figureWindowBase + figureWindowLen) {
      if (!figureOpen || !figureWindow) {
        memset(buffer, 0xFF, count);
        return;
      }
      figureWindowBase = offset & ~(FIGURE_WINDOW - 1);
      figureFile.seek(figureWindowBase);
      figureWindowLen = (uint32_t)figureFile.read(figureWindow, FIGURE_WINDOW);
      if (!figureWindowLen || offset >= figureWindowBase + figureWindowLen) {
        figureWindowLen = 0;
        memset(buffer, 0xFF, count);
        return;
      }
    }
    const uint32_t piece = min<uint32_t>(count, figureWindowBase + figureWindowLen - offset);
    memcpy(buffer, figureWindow + (offset - figureWindowBase), piece);
    buffer += piece;
    offset += piece;
    count -= piece;
  }
}

static void closeFigure() {
  if (figureOpen)
    figureFile.close();
  figureOpen = false;
  figureWindowLen = 0;
}

// A figure's ROM starts "xx AA 55" (see the figure files).
static bool looksLikeFigure(File &f) {
  uint8_t head[3];
  f.seek(0);
  return f.size() >= 0x40 && f.read(head, 3) == 3 && head[1] == 0xAA && head[2] == 0x55;
}

bool tamagoInsertFigure(const char *path) {
  if (!core)
    return false;
  File f = SD.open(path, FILE_READ);
  if (!f || f.isDirectory() || !looksLikeFigure(f)) {
    if (f)
      f.close();
    return false;
  }
  if (!figureWindow)
    figureWindow = (uint8_t *)heap_caps_malloc(FIGURE_WINDOW, MALLOC_CAP_SPIRAM);
  if (!figureWindow) {
    f.close();
    return false;
  }
  closeFigure();
  figureFile = f;
  figureOpen = true;
  figureWindowLen = 0;
  strlcpy(figurePath, path, sizeof figurePath);
  prefs.putString(figureKey(), figurePath);
  tg_insert_figure(core, figureRead, nullptr, (uint32_t)figureFile.size(), FIGURE_CD_PINS);
  Serial.printf("[tamago] figure on the stage: %s (%u bytes)\n", path, (unsigned)figureFile.size());
  return true;
}

void tamagoRemoveFigure() {
  if (core)
    tg_remove_figure(core);
  closeFigure();
  figurePath[0] = 0;
  prefs.putString(figureKey(), "");
  Serial.println("[tamago] stage is empty");
}

const char *tamagoFigurePath() {
  return figurePath;
}

static void figureDisplayName(const char *file, char *out, size_t size) {
  char name[48];
  romLabelOf(file, name, sizeof name);
  const char *p = name;
  if (*p == '(') {  // "(03)_Tama-Go_Mametchi": the number in front is the figure's place in the set
    const char *close = strchr(p, ')');
    if (close && close[1] == '_')
      p = close + 2;
  }
  if (!strncasecmp(p, "Tama-Go_", 8))
    p += 8;
  strlcpy(out, p, size);
  for (char *c = out; *c; c++) {
    if (*c == '_')
      *c = ' ';
  }
}

static int figureCount, figureFilesSeen;
static FigureEntry *figureOut;
static int figureMax;
static void (*figureProgress)(int seen, int found);

// The folder is read by name (readdir) and only .bin files are opened: SD's openNextFile opens every file it lists, and the card's
// top folder alone holds dozens of games and saves.
static void scanFigureDir(const char *dir, int depth) {
  char full[FIGURE_PATH_MAX + 8];
  snprintf(full, sizeof full, "%s%s", BOARD_SD_MOUNT, strcmp(dir, "/") ? dir : "");
  DIR *d = opendir(full);
  if (!d)
    return;
  char path[FIGURE_PATH_MAX + 64];
  for (const struct dirent *e = readdir(d); e && figureCount < figureMax; e = readdir(d)) {
    const char *name = e->d_name;
    const size_t length = strlen(name);
    if (name[0] == '.')
      continue;
    snprintf(path, sizeof path, "%s/%s", strcmp(dir, "/") ? dir : "", name);
    if (figureProgress)
      figureProgress(++figureFilesSeen, figureCount);
    if (e->d_type == DT_DIR) {
      if (depth > 0 && strlen(path) + 1 < FIGURE_PATH_MAX - 12)
        scanFigureDir(path, depth - 1);
      continue;
    }
    if (length <= 4 || strcasecmp(name + length - 4, ".bin") || strlen(path) >= (size_t)FIGURE_PATH_MAX)
      continue;
    File f = SD.open(path, FILE_READ);
    if (f && f.size() != ROM_BYTES_TAMAGO && f.size() != ROM_BYTES_FRIENDS && looksLikeFigure(f)) {
      FigureEntry &entry = figureOut[figureCount++];
      figureDisplayName(path, entry.name, sizeof entry.name);
      strlcpy(entry.path, path, sizeof entry.path);
      const uint32_t kb = (uint32_t)(f.size() / 1024);
      if (kb >= 1024)
        snprintf(entry.tag, sizeof entry.tag, "%u MB", (unsigned)((kb + 512) / 1024));
      else
        snprintf(entry.tag, sizeof entry.tag, "%u KB", (unsigned)kb);
    }
    if (f)
      f.close();
  }
  closedir(d);
}

int tamagoListFigures(FigureEntry *out, int max, void (*progress)(int seen, int found)) {
  figureCount = figureFilesSeen = 0;
  figureOut = out;
  figureMax = max;
  figureProgress = progress;
  scanFigureDir("/figures", 2);
  scanFigureDir("/roms/figures", 2);
  scanFigureDir("/roms", 0);
  scanFigureDir("/", 0);
  for (int i = 1; i < figureCount; i++) {  // sorted by name
    FigureEntry key = out[i];
    int j = i - 1;
    while (j >= 0 && strcasecmp(out[j].name, key.name) > 0) {
      out[j + 1] = out[j];
      j--;
    }
    out[j + 1] = key;
  }
  return figureCount;
}

// ---- saved game: two slots beside the ROM, the newer one kept until the next save is whole (cardsave.cpp) ----------------------------

void tamagoSave() {
  if (!core || testMode)  // in the test mode the .sav keeps the game as it was when the test started
    return;
  const uint32_t size = tg_state_size();
  uint8_t *blob = (uint8_t *)heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
  if (!blob)
    return;
  tg_state_save(core, blob);
  const int slot = cardSaveWrite(game.path, blob, size);
  char path[80];
  cardSavePath(game.path, slot < 0 ? 0 : slot, path, sizeof path);
  if (slot >= 0) {
    core->eeprom_dirty = 0;
    Serial.printf("[tamago] saved %s (ok)\n", path);
  } else {
    Serial.printf("[tamago] can't write the save: the one before it is kept\n");
  }
  free(blob);
}

void tamagoWipeSave() {
  Serial.printf("[tamago] %s %s\n", cardSaveWipe(game.path) ? "deleted the saved game of" : "no saved game:", game.path);
}

static bool loadSave() {
  return cardSaveLoad(game.path, tg_state_size(), [](const uint8_t *state, uint32_t size) { return tg_state_load(core, state, size) != 0; });
}

bool tamagoPersistStep() {
  return false;
}

// ---- the factory test mode: A+B+C held while the toy powers on. LCD patterns, grey levels, the figure slot ("CASSETTE"), the version,
// the EEPROM ("OK") and the infrared link. It does not write the EEPROM (checked on the PC), and the game comes back from its .sav. ----

bool tamagoInTestMode() {
  return testMode;
}

void tamagoEnterTestMode() {
  if (!core || testMode)
    return;
  tamagoSave();
  testMode = true;
  tg_reset(core);
  forcedKeys = TG_KEY_A | TG_KEY_B | TG_KEY_C;
  forcedKeysUntil = millis() + 2500;
  resyncWanted = true;
  Serial.println("[tamago] test mode: power-on with A+B+C held (the game is saved and waits)");
}

void tamagoLeaveTestMode() {
  if (!core || !testMode)
    return;
  testMode = false;
  forcedKeysUntil = 0;
  if (!loadSave())
    tg_reset(core);  // no save to go back to: a normal power-on
  resyncWanted = true;
  Serial.println("[tamago] test mode left, the game is back");
}

// ---- start and loop -----------------------------------------------------------------------------------------------------------------

void tamagoStart() {
  core = (TamaGo *)heap_caps_calloc(1, sizeof(TamaGo), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);  // touched on every instruction
  if (!core || !romImage)
    fatalScreen("no memory for the game");
  tg_init(core, romImage);
  tg_set_model(core, romModel, romImage, romBytes);
  // The fixed 16 KB (main loop, interrupt handlers, vectors) and the 32 KB bank window are read for every instruction: internal RAM, not PSRAM.
  static uint8_t *fixedCopy = (uint8_t *)heap_caps_malloc(0x4000, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (fixedCopy) {
    memcpy(fixedCopy, tg_fixed_source(core), 0x4000);
    tg_set_fixed_copy(core, fixedCopy);
  }
  if (!windowCopy)
    windowCopy = (uint8_t *)heap_caps_malloc(0x8000, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  tg_set_window_buffer(core, windowCopy);
  core->on_sound = onSound;
  const bool resumed = loadSave();
  soundStartUs = esp_timer_get_time() - 1000000;

  String remembered = romModel == TG_MODEL_TAMAGO ? prefs.getString(figureKey(), "") : String("");   // only the Tama-Go has figures
  if (remembered.length() && !tamagoInsertFigure(remembered.c_str())) {
    Serial.printf("[tamago] the figure %s is not on the card any more\n", remembered.c_str());
    prefs.putString(figureKey(), "");
  } else if (!remembered.length() && resumed) {
    tg_remove_figure(core);  // the saved state may remember a figure that is not on the stage
  }

  Lcd *lcd = &E->lcd;  // the panel code looks at these
  lcd->sleep_out = true;
  lcd->disp_on = true;
  lcd->inverted = false;
  lcd->madctl = 0;
  E->stay_awake = true;
  Serial.printf("[tamago] core ready (%s), reset vector %04x\n", resumed ? "saved game" : "new game", (unsigned)core->pc);
}

void tamagoPicture(uint8_t *shades) {
  if (core)
    tg_render(core, shades);
  else
    memset(shades, 0, TAMAGO_W * TAMAGO_H);
}

void tamagoDrawDimmed(uint16_t *canvas) {
  uint8_t shades[TAMAGO_W * TAMAGO_H];
  tamagoPicture(shades);
  uint16_t dim[4];
  for (int s = 0; s < 4; s++)
    dim[s] = uiBlend(tamagoColour(s), 0, 10);
  for (int y = 0; y < LCD_PX; y++) {
    uint16_t *row = canvas + (size_t)(LCD_Y0 + y) * UI_W + LCD_X0;
    const int py = y - PICTURE_TOP;
    for (int x = 0; x < LCD_PX; x++)
      row[x] = (py >= 0 && py < TAMAGO_H * 8) ? dim[shades[(py / 8) * TAMAGO_W + x / 8]] : dim[0];
  }
}

void tamagoCopyPicture(uint16_t *image) {
  uint8_t shades[TAMAGO_W * TAMAGO_H];
  tamagoPicture(shades);
  const int top = (128 - TAMAGO_H * 128 / TAMAGO_W) / 2, height = TAMAGO_H * 128 / TAMAGO_W;
  for (int y = 0; y < 128; y++) {
    for (int x = 0; x < 128; x++) {
      const int py = y - top;
      image[y * 128 + x] = (py >= 0 && py < height) ? tamagoColour(shades[(py * TAMAGO_H / height) * TAMAGO_W + x * TAMAGO_W / 128]) : tamagoColour(0);
    }
  }
  uint8_t icons[TAMAGO_ICONS];  // the icon rows at half size (every other pixel of the art), above and below the picture
  tamagoIcons(icons);
  for (int i = 0; i < TAMAGO_ICONS; i++) {
    const uint16_t c = icons[i] ? tamagoColour(icons[i]) : uiBlend(tamagoColour(0), tamagoColour(1), 4);
    const int x0 = 14 + (i % TAMAGO_ICONS_PER_ROW) * 22, y0 = i < TAMAGO_ICONS_PER_ROW ? 7 : 128 - 15;
    for (int y = 0; y < TAMAGO_ICON_ART / 2; y++) {
      const uint32_t bits = tamagoIconRow(i, y * 2) | tamagoIconRow(i, y * 2 + 1);
      for (int x = 0; x < TAMAGO_ICON_ART / 2; x++)
        if (bits & (3u << (TAMAGO_ICON_ART - 2 - x * 2)))
          image[(y0 + y) * 128 + x0 + x] = c;
    }
  }
}

void tamagoBenchmark() {
  if (!core)
    return;
  TamaGo *copy = (TamaGo *)heap_caps_malloc(sizeof(TamaGo), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!copy) {
    Serial.println("[tamago] no memory for the speed test");
    return;
  }
  for (int pass = 0; pass < 2; pass++) {  // a power-on, then the same toy time continued from the running game
    *copy = *core;
    tg_set_window_buffer(copy, windowCopy);  // the copy shares the window buffer: empty it for each of them
    copy->on_sound = nullptr;
    copy->log = nullptr;
    if (pass == 0)
      tg_reset(copy);
    copy->bank_switches = 0;
    const uint64_t instr0 = copy->instr, cycles0 = copy->cycles, t0 = esp_timer_get_time();
    uint64_t asleep = 0;
    for (int i = 0; i < 300; i++) {  // 3 s of toy time in 10 ms steps
      const uint64_t before = copy->cycles;
      tg_run(copy, TG_CLOCK_HZ / 100);
      if (copy->sleeping)
        asleep += copy->cycles - before;
    }
    const double wall = (esp_timer_get_time() - t0) / 1e6, toy = (copy->cycles - cycles0) / (double)TG_CLOCK_HZ;
    const uint64_t instr = copy->instr - instr0;
    Serial.printf("[tamago] speed test (%s): %.2f s of toy time in %.2f s = %.2fx real, %llu instructions, %.2f us each, asleep %.0f%%, %u bank switches, %u MHz\n",
                  pass == 0 ? "power-on" : "the game", toy, wall, toy / wall, (unsigned long long)instr, instr ? wall * 1e6 / instr : 0.0,
                  100.0 * asleep / (copy->cycles - cycles0), (unsigned)copy->bank_switches, (unsigned)getCpuFrequencyMhz());
  }
  free(copy);
  tg_set_window_buffer(core, windowCopy);
  resyncWanted = true;
}

// Every 5 s: how much toy time ran per wall second (1.00 = real speed) and where the wall time went.
static uint64_t statRenderUs = 0, statLostUs = 0;
static void speedStats(uint64_t runStartUs, uint64_t cyclesRun, uint64_t instrRun) {
  static uint64_t windowStart = 0, cycles = 0, runUs = 0, instr = 0, busyUs = 0, busyInstr = 0, busyCycles = 0;
  const uint64_t now = esp_timer_get_time();
  if (!windowStart)
    windowStart = now;
  cycles += cyclesRun;
  runUs += now - runStartUs;
  instr += instrRun;
  if (instrRun > 2000) {  // a pass where the toy was awake: the core's own speed
    busyUs += now - runStartUs;
    busyInstr += instrRun;
    busyCycles += cyclesRun;
  }
  const uint64_t span = now - windowStart;
  if (span < 5000000)
    return;
  Serial.printf("[tamago] speed %.2f  core %.0f%%  render %.0f%%  lost %.0f ms  %.2f M instr/s  awake: %.2f M instr/s = %.2fx real  %u MHz\n",
                (double)cycles / TG_CLOCK_HZ / (span / 1e6), 100.0 * runUs / span, 100.0 * statRenderUs / span, statLostUs / 1000.0,
                instr / (span / 1e6) / 1e6, busyUs ? busyInstr / (double)busyUs : 0.0,
                busyUs ? (double)busyCycles / TG_CLOCK_HZ / (busyUs / 1e6) : 0.0, (unsigned)getCpuFrequencyMhz());
  windowStart = now;
  cycles = runUs = instr = busyUs = busyInstr = busyCycles = statRenderUs = statLostUs = 0;
}

// ---- the packet link: the "Tamaemu Multiplayer" page passes the game's infrared packets between this toy and a pretend one -------------
// Y1 / Y0 turn it on / off. While it is on, a packet the game sends is printed as "[tglink] tx <64 hex>", "[tglink] polling 1/0" says whether
// the game is on its connection screen (asking its receiver), and Z<64 hex> hands the game a packet from the other side (only when it is asking).
static bool linkWasPolling = false;

void tamagoLinkSet(bool on) {
  if (!core)
    return;
  tg_link_enable(core, on);
  linkWasPolling = false;
  Serial.printf("[tglink] %s\n", core->link_on ? "on" : on ? "not for this game" : "off");
}

void tamagoLinkGive(const char *hex) {
  uint8_t bytes[64];
  const size_t n = strlen(hex) / 2;
  if (!core || !core->link_on || n < 1 || n > sizeof bytes) {
    Serial.println("[tglink] rx refused");
    return;
  }
  for (size_t i = 0; i < n; i++) {
    char two[3] = {hex[i * 2], hex[i * 2 + 1], 0};
    bytes[i] = (uint8_t)strtoul(two, nullptr, 16);
  }
  if (!tg_link_polling(core, TG_CLOCK_HZ * 3 / 2)) {
    Serial.println("[tglink] rx dropped (the game is not on its connection screen)");
    return;
  }
  if (core->model == TG_MODEL_FRIENDS) {   // the Friends takes its link a byte at a time
    for (size_t i = 0; i < n; i++)
      tg_link_give_byte(core, bytes[i]);
  } else if (n == 32) {
    tg_link_give(core, bytes);
  } else {
    Serial.println("[tglink] rx refused (a Tama-Go packet is 32 bytes)");
    return;
  }
  Serial.println("[tglink] rx ok");
}

static void linkPump() {
  if (!core->link_on)
    return;
  char line[160] = "[tglink] tx ";
  if (core->model == TG_MODEL_FRIENDS) {   // up to 32 bytes the game sent since the last pass
    int n = 0, b;
    while (n < 32 && (b = tg_link_take_byte(core)) >= 0)
      sprintf(line + 12 + n++ * 2, "%02x", b);
    if (n)
      Serial.println(line);
  } else {
    uint8_t pkt[32];
    if (tg_link_take(core, pkt)) {
      for (int i = 0; i < 32; i++)
        sprintf(line + 12 + i * 2, "%02x", pkt[i]);
      Serial.println(line);
    }
  }
  const bool polling = tg_link_polling(core, TG_CLOCK_HZ * 3 / 2);
  if (polling != linkWasPolling) {
    linkWasPolling = polling;
    Serial.printf("[tglink] polling %d\n", polling ? 1 : 0);
  }
}

void tamagoLoop() {
  static uint64_t lastUs = 0, lastKeyPollUs = 0, lastRenderUs = 0;
  static uint32_t keyHeldUntil[3] = {0, 0, 0};
  static uint32_t lastSaveMs = 0;

  const uint64_t now = esp_timer_get_time();
  static uint64_t behindUs = 0;  // toy time still to run from earlier passes
  if (resyncWanted || !lastUs) {
    if (core && lastUs)
      flushTones(toySeconds(core), true);  // what was waiting goes out before the toy's clock starts again
    lastUs = now;
    behindUs = 0;
    resyncWanted = false;
    toyOffset = wallSeconds() - (double)core->cycles / TG_CLOCK_HZ;  // the toy's clock starts again from now
  }
  uint64_t due = now - lastUs + behindUs;
  if (due > CATCH_UP_MAX_US) {  // far behind (a long card write): the toy simply loses that time
    statLostUs += due - CATCH_UP_MAX_US;
    toyOffset += (due - CATCH_UP_MAX_US) / 1e6;  // its clock stays with the board's
    due = CATCH_UP_MAX_US;
  }
  // A short fall behind is run in the next passes instead of dropped: dropped, it stretched the note playing then (the first of a call,
  // 275 ms longer) and the toy's clock fell back a little each time.
  behindUs = due > RUN_MAX_US ? due - RUN_MAX_US : 0;
  if (due > RUN_MAX_US)
    due = RUN_MAX_US;
  lastUs = now;

  const uint32_t ms = millis();
  const bool dark = displayMonoScreenTick();  // before the keys: a key that wakes the screen is not the game's
  const uint8_t tapped = buttonsForGame();
  uint8_t held = 0;
  for (int i = 0; i < 3; i++) {
    if (tapped & (1 << i))
      keyHeldUntil[i] = ms + KEY_HOLD_MS;
    if ((int32_t)(keyHeldUntil[i] - ms) > 0)
      held |= (uint8_t)(1 << i);
  }
  if (forcedKeysUntil && (int32_t)(forcedKeysUntil - ms) > 0)
    held |= forcedKeys;
  else
    forcedKeysUntil = 0;
  tg_set_keys(core, held);
  const uint64_t cyclesBefore = core->cycles, instrBefore = core->instr, runStartUs = esp_timer_get_time();
  tg_run(core, (uint32_t)(due * (TG_CLOCK_HZ / 1000000u)));
  endToneIfQuiet(core->cycles);  // a note whose wave stopped in this pass and nothing written since
  flushTones(toySeconds(core), false);
  const bool keptUp = esp_timer_get_time() - runStartUs <= due && !behindUs;  // the core ran at least as fast as real time, nothing left to catch up
  linkPump();
  E->emu_secs = toySeconds(core) - SOUND_LOOKAHEAD;  // the audio task follows this clock: the toy's, as its notes are stamped, behind by what they wait
  speedStats(runStartUs, core->cycles - cyclesBefore, core->instr - instrBefore);

  if (now - lastKeyPollUs > 12000) {
    batteryMeterTick();
    lastKeyPollUs = now;
    uint8_t pressed;
    buttonsPoll(&pressed);
  }
  if (menuCheckHold())
    resyncWanted = true;
  if (now - lastRenderUs > 33000) {
    lastRenderUs = now;
    const uint64_t renderStartUs = esp_timer_get_time();
    renderLcd(false);
    statRenderUs += esp_timer_get_time() - renderStartUs;
  }
  if (core->crashed) {
    static bool told = false;
    if (!told) {
      told = true;
      Serial.printf("[tamago] unknown opcode %02x at %04x: the toy stopped\n", core->crash_op, core->crash_pc);
    }
  }
  if (ms - lastSaveMs > SAVE_EVERY_MS) {
    lastSaveMs = ms;
    tamagoSave();
  }
  powerMonoStep(dark, keptUp);  // rests (delay(1)); with the screen dark, a slower clock and on battery light sleep
}
