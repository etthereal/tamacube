#include "e0c6.h"

#include <SD.h>
#include <esp_heap_caps.h>
#include <math.h>

#include "../e0c6/e0c6_glue.h"
#include "app.h"
#include "battery_meter.h"
#include "boardtime.h"
#include "buttons.h"
#include "core_exports.h"
#include "display.h"
#include "power.h"
#include "game.h"
#include "layout.h"
#include "menus.h"
#include "tamago.h"
#include "ui.h"

constexpr uint32_t KEY_HOLD_MS = 80;      // a tap is held at least this long: the game reads its keys on a timer, the P1 every 27 ms
constexpr uint64_t RUN_MAX_US = 100000;   // never catch up more than this after a menu or a card write
constexpr uint64_t RUN_SLICE_US = 8000;   // wall time spent in the core per pass
constexpr uint32_t CHUNK_TICKS = 164;     // ~5 ms of toy time between two looks at the clock
constexpr uint32_t SAVE_EVERY_MS = 60000;
constexpr size_t ROM_WORDS = 8192;

static uint16_t *program = nullptr;
static bool ready = false;
static uint64_t soundStartUs = 0;
static bool resyncWanted = true;

// ---- ROM ----------------------------------------------------------------------------------------------------------------------------

bool e0c6LooksLikeRom(File &f, size_t size) {
  if (size != 12288 && size != 16384)
    return false;
  uint8_t buffer[512];
  f.seek(0);
  for (size_t done = 0; done < size;) {
    const size_t got = f.read(buffer, sizeof buffer);
    if (!got)
      return false;
    for (size_t i = 0; i + 1 < got; i += 2) {
      if (buffer[i] & 0xF0)  // a 12-bit word stored big-endian in 16 bits
        return false;
    }
    done += got;
  }
  return true;
}

bool e0c6RomLoad(File &f, size_t size) {
  if (!program)
    program = (uint16_t *)heap_caps_malloc(ROM_WORDS * 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);  // read for every instruction
  if (!program)
    return false;
  memset(program, 0, ROM_WORDS * 2);
  f.seek(0);
  uint8_t buffer[512];
  size_t done = 0;
  while (done < size) {
    const size_t got = f.read(buffer, min<size_t>(size - done, sizeof buffer));
    if (!got)
      return false;
    for (size_t i = 0; i + 1 < got; i += 2)
      program[(done + i) / 2] = (uint16_t)(((buffer[i] << 8) | buffer[i + 1]) & 0xFFF);
    done += got;
  }
  return true;
}

// ---- sound: the buzzer's frequency and on / off arrive as they are written, the tone path wants events on the wall clock ---------------

static inline double wallSeconds() {
  return (esp_timer_get_time() - soundStartUs) / 1e6;
}

static void pushTone(double t, float hz, uint8_t on) {
  auto *ev = &E->tone_ev[E->tone_ev_w % TONE_EV_N];
  ev->cyc = 0;
  ev->t = t;
  ev->freq = hz;
  ev->duty = 0.5f;
  ev->on = on;
  E->tone_ev_w++;
}

static void onSound(uint32_t freqDhz, int enable) {
  static bool toneOn = false;
  static float toneHz = 0;
  const float hz = freqDhz / 10.0f;
  if (enable) {
    if (hz < 60.0f || hz > 12000.0f)
      return;
    if (!toneOn || fabsf(hz - toneHz) > 1.0f) {
      pushTone(wallSeconds(), hz, 1);
      toneOn = true;
      toneHz = hz;
    }
  } else if (toneOn) {
    pushTone(wallSeconds(), toneHz, 0);
    toneOn = false;
  }
}

// ---- saved game ---------------------------------------------------------------------------------------------------------------------

static void savePath(char *out, size_t size) {
  strlcpy(out, game.path, size);
  const size_t length = strlen(out);
  if (length > 4 && !strcasecmp(out + length - 4, ".bin"))
    out[length - 4] = 0;
  strlcat(out, ".sav", size);
}

void e0c6Save() {
  if (!ready)
    return;
  const uint32_t size = e0c6g_state_size();
  uint8_t *blob = (uint8_t *)malloc(size);
  if (!blob)
    return;
  e0c6g_state_save(blob);
  char path[64];
  savePath(path, sizeof path);
  SD.remove(path);
  File f = SD.open(path, FILE_WRITE);
  if (f) {
    const size_t written = f.write(blob, size);
    f.close();
    Serial.printf("[e0c6] saved %s (%s)\n", path, written == size ? "ok" : "WRITE FAILED");
  } else {
    Serial.printf("[e0c6] can't write %s\n", path);
  }
  free(blob);
}

void e0c6WipeSave() {
  char path[64];
  savePath(path, sizeof path);
  Serial.printf("[e0c6] %s %s\n", SD.remove(path) ? "deleted" : "no saved game:", path);
}

static bool loadSave() {
  char path[64];
  savePath(path, sizeof path);
  File f = SD.open(path, FILE_READ);
  if (!f)
    return false;
  const uint32_t size = e0c6g_state_size();
  bool ok = false;
  if ((uint32_t)f.size() == size) {
    uint8_t *blob = (uint8_t *)malloc(size);
    if (blob) {
      ok = f.read(blob, size) == size && e0c6g_state_load(blob, size);
      free(blob);
    }
  }
  f.close();
  Serial.printf("[e0c6] %s %s\n", ok ? "resumed from" : "ignored (not for this build):", path);
  return ok;
}

// ---- picture and icons --------------------------------------------------------------------------------------------------------------

void e0c6Picture(uint8_t *shades) {
  const uint8_t *lcd = ready ? e0c6g_lcd() : nullptr;
  for (int i = 0; i < E0C6_W * E0C6_H; i++)
    shades[i] = lcd && lcd[i] ? 3 : 0;
}

void e0c6Icons(uint8_t *shades) {
  const uint8_t *icons = ready ? e0c6g_icons() : nullptr;
  for (int i = 0; i < E0C6_ICONS; i++)
    shades[i] = icons && icons[i] ? 3 : 0;
}

// The icons are printed on the LCD glass, not in the ROM. The P1's order: food, light, play, medicine / toilet, status, discipline, attention.
// The Tama-Go's art covers all of them but the light bulb.
static const char *const LIGHT_ART[E0C6_ICON_ART] = {
    "........................", "........................", "........................", "........................",
    "........................", "........########........", "......##........##......", ".....#............#.....",
    "....#..............#....", "....#..............#....", "....#..............#....", "....#..............#....",
    ".....#............#.....", "......#..........#......", ".......##......##.......", ".........#....#.........",
    "........##########......", ".........########.......", "..........######........", "........................",
    "........................", "........................", "........................", "........................",
};

// The Digital Monster's glass has icons of its own: status, food, training, battle / clean, light, medical, call. Drawn from the Digimon
// face of BrickEmuPy (github.com/azya52/BrickEmuPy, assets/DigimonV1J.svg, CC0 1.0) at this size.
static const char *const DIGIMON_ART[E0C6_ICONS][E0C6_ICON_ART] = {
    {"........................", "........................", "........................", "............#...........",
     "......############......", "....#######...######....", "..#####.....#.....####..", ".###........#......####.",
     ".##....##...#...#....##.", "###.#..##...#..##..#.##.", ".#..##..#.#.#..#..##.##.", ".##.##...##.#.....##.##.",
     ".##..#...##......##..##.", ".##......###.........##.", "..##.....###........##..", "..##.....###........##..",
     "..###....###.......##...", "...##..............##...", "...###.##########.##....", "....######...#######....",
     ".................#......", "........................", "........................", "........................"},
    {"........................", "........................", "........................", "........................",
     "...####...###...........", "..##.##..#####..........", "..##.##..######.........", "..##.##..##########.....",
     ".###..##.##########.....", ".#...###############....", ".###############.##.....", ".####..############.....",
     "......#############.##..", ".....##################.", "....################..#.", ".....#############...##.",
     ".....##############.###.", ".........#######.##.##..", "..........######.##.##..", "...........####..####...",
     "........................", "........................", "........................", "........................"},
    {"....##..................", "....###.........##......", "....###........#####....", "...####.......######....",
     "..#######.....######....", ".########.....######....", ".########......####.....", ".#######.#..............",
     ".######.#############...", ".######.#############...", ".######..##...#######...", ".#######......######....",
     ".#########....######....", ".#########....######....", ".#########.....#####....", ".#########.....#####....",
     ".#########....#######...", ".#########....###.###...", ".#########...###..###...", ".#########..###....###..",
     ".########....###...###..", "..#######....###...###..", "...#####......###...###.", "........................"},
    {".................#......", ".......###.....####.....", "......#####...######....", ".....######...######....",
     ".....######....#####....", "......#####....####.....", ".......###..............", ".....##...#....######...",
     "....####.############...", "....####.############...", "....####.##...######....", "...######......#####....",
     "...#######.....#####....", "...###########.#####....", "...#####.#####.#####....", "...######.....#######...",
     "...######.....###.###...", "....#####....###..###...", "...######....###..####..", "...######....###...###..",
     "..####.###....##...###..", "..###..###....###..###..", ".####..###....###...###.", "..#.....#......#.....#.."},
    {"........................", ".........#..............", ".........##.............", ".........###............",
     ".........#####..........", "........########........", "......###########.......", "......###########.......",
     ".......#########........", ".........#####..........", ".....##.........###.....", "....################....",
     "....################....", "....################....", ".....##############.....", "..#....##########.......",
     ".####..............####.", ".#######........#######.", ".######################.", ".######################.",
     "..####################..", "....#################...", "......#############.....", "........................"},
    {"........................", "..........###...........", ".....#....###....##.....", "....###....#.....###....",
     ".....##..........##.....", ".........#######.....#..", ".##....##########...##..", ".###..############.###..",
     ".....#############......", ".....#######...###......", ".....###.....#..##......", ".#...###.###.##.##......",
     ".###.###.#.#.##.##..####", ".#...###.##..##.##...###", ".....###.######.##......", "......###.####.###......",
     "....#..##..###.##..#....", "..###...##.....#...###..", "...##..............###..", "........########........",
     ".........###............", "........########........", ".........#######........", "........................"},
    {"........................", ".......##.....###.......", "......####...#####......", ".....######.#######.....",
     "....####.######..###....", "...####...####....###...", "..###.....###......###..", ".###.....###........###.",
     ".####...###........####.", "..####.###........####..", "...######........####...", "....####........####....",
     "....###........#####....", "...###........#######...", "..###........####..###..", ".###........####....###.",
     ".###.......####.....###.", ".####.....####.....###..", "..####...#####....###...", "...####.#######..###....",
     ".....######..######.....", "......####....####......", ".......##......##.......", "........................"},
    {"........................", "........................", "........................", "........................",
     "........................", "...........#............", "...........##...........", "...........###..........",
     "...........##########...", ".##..##....###########..", "..######...############.", "....#####..############.",
     ".....#.......##########.", "...............########.", ".................######.", "....#####....##########.",
     "....###....############.", "...####.....##########..", "..####.......#######....", "........................",
     "........................", "........................", "........................", "........................"},
};

uint32_t e0c6IconRow(int icon, int row) {
  static const int8_t GO_ICON[E0C6_ICONS] = {1, -1, 3, 6, 2, 0, 4, 5};  // -1: the light bulb above
  static uint32_t lightMask[E0C6_ICON_ART], digimonMask[E0C6_ICONS][E0C6_ICON_ART];
  static bool built = false;
  if (!built) {
    for (int y = 0; y < E0C6_ICON_ART; y++)
      for (int x = 0; x < E0C6_ICON_ART; x++) {
        if (LIGHT_ART[y][x] == '#')
          lightMask[y] |= 1u << (E0C6_ICON_ART - 1 - x);
        for (int i = 0; i < E0C6_ICONS; i++)
          if (DIGIMON_ART[i][y][x] == '#')
            digimonMask[i][y] |= 1u << (E0C6_ICON_ART - 1 - x);
      }
    built = true;
  }
  if (ready && e0c6g_is_digimon())
    return digimonMask[icon][row];
  return GO_ICON[icon] < 0 ? lightMask[row] : tamagoIconRow(GO_ICON[icon], row);
}

void e0c6DrawDimmed(uint16_t *canvas) {
  uint8_t shades[E0C6_W * E0C6_H];
  e0c6Picture(shades);
  uint16_t dim[4];
  for (int s = 0; s < 4; s++)
    dim[s] = uiBlend(tamagoColour(s), 0, 10);
  for (int y = 0; y < LCD_PX; y++) {
    uint16_t *row = canvas + (size_t)(LCD_Y0 + y) * UI_W + LCD_X0;
    const int py = y - E0C6_PICTURE_TOP;
    for (int x = 0; x < LCD_PX; x++)
      row[x] = (py >= 0 && py < E0C6_PICTURE_H) ? dim[shades[(py / E0C6_SCALE) * E0C6_W + x / E0C6_SCALE]] : dim[0];
  }
}

void e0c6CopyPicture(uint16_t *image) {
  uint8_t shades[E0C6_W * E0C6_H];
  e0c6Picture(shades);
  for (int y = 0; y < 128; y++) {
    for (int x = 0; x < 128; x++) {
      const int py = y - 32;  // 32 x 16 dots at 4x: 128 x 64, in the middle
      image[y * 128 + x] = tamagoColour((py >= 0 && py < 64) ? shades[(py / 4) * E0C6_W + x / 4] : 0);
    }
  }
  uint8_t icons[E0C6_ICONS];
  e0c6Icons(icons);
  for (int i = 0; i < E0C6_ICONS; i++) {
    const uint16_t c = icons[i] ? tamagoColour(icons[i]) : uiBlend(tamagoColour(0), tamagoColour(1), 4);
    const int x0 = 22 + (i % E0C6_ICONS_PER_ROW) * 26, y0 = i < E0C6_ICONS_PER_ROW ? 10 : 128 - 22;
    for (int y = 0; y < E0C6_ICON_ART / 2; y++) {
      const uint32_t bits = e0c6IconRow(i, y * 2) | e0c6IconRow(i, y * 2 + 1);
      for (int x = 0; x < E0C6_ICON_ART / 2; x++)
        if (bits & (3u << (E0C6_ICON_ART - 2 - x * 2)))
          image[(y0 + y) * 128 + x0 + x] = c;
    }
  }
}

// ---- start and loop -----------------------------------------------------------------------------------------------------------------

// The clock-setting screen starts from the board time (see clockSync below).
constexpr uint64_t PREFILL_AFTER_US = 600000;  // the game's start-up code has run by then (it was written at 0.3 s on the PC without being undone)
static bool prefillActive = false;   // nothing has set the game up yet and no key was pressed
static bool prefillWritten = false;  // a key press only ends the prefill once it has written the time at least once
static int prefillMinute = -1;
static uint64_t startedUs = 0;

void e0c6Start() {
  if (!program)
    fatalScreen("no memory for the game");
  e0c6g_init(program, onSound);
  ready = true;
  const bool resumed = loadSave();
  e0c6g_sound_on();  // on by default (the owner, 20 November): the game's own mute can still be set while it runs
  soundStartUs = esp_timer_get_time() - 1000000;
  startedUs = esp_timer_get_time();
  prefillActive = true;
  prefillWritten = false;
  prefillMinute = -1;
  // A saved game's RAM is in place now: its clock goes to the board time here, behind the loading screen, instead of once the game had
  // been seen running (it showed the old time first, then jumped; the owner, 20 November). A new game waits for its start-up code
  // (PREFILL_AFTER_US) as before.
  BoardTime t;
  int h, m, s;
  if (resumed && boardTimeFollowed() && e0c6g_clock_known() && e0c6g_clock_get(&h, &m, &s) && boardRtcRead(&t)) {
    e0c6g_clock_set(t.hour, t.minute, t.second);
    prefillWritten = true;  // the setting-screen prefill counts this as its first write
    prefillMinute = t.minute;
    Serial.printf("[e0c6] game clock %02d:%02d:%02d set to the board time %02d:%02d:%02d at start\n", h, m, s, t.hour, t.minute, t.second);
  }
  Lcd *lcd = &E->lcd;  // the panel code looks at these
  lcd->sleep_out = true;
  lcd->disp_on = true;
  lcd->inverted = false;
  lcd->madctl = 0;
  E->stay_awake = true;
  Serial.printf("[e0c6] core ready (%s)\n", resumed ? "saved game" : "new game");
}

// ---- the game's clock follows the board's RTC ----------------------------------------------------------------------------------------
// Only for ROMs whose clock fields are known (e0c6_glue.c), and only while "Manually select time" is off (boardTimeFollowed()).
// A game that has not been set up keeps its clock still, and its clock-setting screen starts from whatever those fields hold. So from the first
// moments of a game, until a key is pressed or the game is seen counting, the board time is written into the fields (again every minute), and
// the setting screen opens showing the real time. After that the clock is only touched once the game has been seen counting (its seconds-tens
// nibble changed lately): it is compared with the RTC every 5 s and rewritten when it is more than a few seconds off (after a restore, after a
// menu, after the owner changed the time).
static void clockSync(bool force) {
  static int watch = -1;
  static uint64_t changedUs = 0, checkedUs = 0, prefillCheckedUs = 0;
  if (!e0c6g_clock_known())
    return;
  const uint64_t now = esp_timer_get_time();
  int windowS = 30;
  const int pulse = e0c6g_clock_pulse(&windowS);
  if (watch >= 0 && pulse != watch)
    changedUs = now;
  watch = pulse;
  const bool counting = changedUs && now - changedUs <= (uint64_t)windowS * 1000000;
  if (counting)
    prefillActive = false;
  if (!boardTimeFollowed())
    return;
  BoardTime t;
  if (prefillActive) {
    if (now - startedUs < PREFILL_AFTER_US || (now - prefillCheckedUs < 500000 && !force))
      return;
    prefillCheckedUs = now;
    if (!boardRtcRead(&t))
      return;
    if (!prefillWritten || t.minute != prefillMinute || force) {
      e0c6g_clock_set(t.hour, t.minute, t.second);
      prefillWritten = true;
      prefillMinute = t.minute;
      Serial.printf("[e0c6] clock-setting screen starts at the board time %02d:%02d\n", t.hour, t.minute);
    }
    return;
  }
  if (now - checkedUs < 5000000 && !force)
    return;
  checkedUs = now;
  if (!counting)
    return;  // not counting: still on the setup screens, or stopped
  if (!boardRtcRead(&t))
    return;
  int h, m, s;
  const int exact = e0c6g_clock_get(&h, &m, &s);
  if (!exact)
    return;  // nonsense in RAM (a screen is using the fields): try again later
  int diff = (int)(t.hour * 3600 + t.minute * 60 + t.second) - (h * 3600 + m * 60 + s);
  diff = ((diff % 86400) + 86400 + 43200) % 86400 - 43200;
  if (abs(diff) <= (exact == 1 ? 3 : 14))
    return;
  e0c6g_clock_set(t.hour, t.minute, t.second);
  Serial.printf("[e0c6] game clock %02d:%02d:%02d set to the board time %02d:%02d:%02d\n", h, m, s, t.hour, t.minute, t.second);
}

// Every 5 s: how much toy time ran per wall second (1.00 = real speed) and how much of the wall time the core took.
static uint64_t statRenderUs = 0, statLostUs = 0;
static void speedStats(uint64_t runUs, uint64_t ticksRun) {
  static uint64_t windowStart = 0, ticks = 0, core = 0;
  const uint64_t now = esp_timer_get_time();
  if (!windowStart)
    windowStart = now;
  ticks += ticksRun;
  core += runUs;
  const uint64_t span = now - windowStart;
  if (span < 5000000)
    return;
  Serial.printf("[e0c6] speed %.2f  core %.1f%%  render %.1f%%  lost %.0f ms  %u MHz\n", (double)ticks / E0C6_TICK_HZ / (span / 1e6), 100.0 * core / span,
                100.0 * statRenderUs / span, statLostUs / 1000.0, (unsigned)getCpuFrequencyMhz());
  windowStart = now;
  ticks = core = statRenderUs = statLostUs = 0;
}

void e0c6Loop() {
  static uint64_t lastUs = 0, lastKeyPollUs = 0, lastRenderUs = 0, remainder = 0;
  static uint32_t keyHeldUntil[3] = {0, 0, 0};
  static int64_t ticksOwed = 0;  // negative after an instruction ran past the due time: the next pass runs that much less
  static uint8_t keysDown = 0;
  static uint32_t lastSaveMs = 0;

  const uint64_t now = esp_timer_get_time();
  if (resyncWanted || !lastUs) {
    lastUs = now;
    ticksOwed = 0;
    remainder = 0;
    resyncWanted = false;
  }
  uint64_t due = now - lastUs;
  if (due > RUN_MAX_US) {
    statLostUs += due - RUN_MAX_US;
    due = RUN_MAX_US;  // far behind (a menu, a long card write): the Tamagotchi simply lost that time
  }
  lastUs = now;
  const uint64_t scaled = due * E0C6_TICK_HZ + remainder;
  ticksOwed += (int64_t)(scaled / 1000000);
  remainder = scaled % 1000000;
  const int64_t maxOwed = (int64_t)(RUN_MAX_US * E0C6_TICK_HZ / 1000000);
  if (ticksOwed > maxOwed)
    ticksOwed = maxOwed;

  const uint32_t ms = millis();
  const bool dark = displayMonoScreenTick();  // before the keys: a key that wakes the screen is not the game's
  const uint8_t tapped = buttonsForGame();  // held now, or tapped since the last pass
  if (tapped && prefillWritten)
    prefillActive = false;  // the player has started: the fields are theirs from here
  // A key is down while it is held, and a quick tap at least KEY_HOLD_MS from when it went down. The minimum used to restart on
  // every pass while the key was held, so each key was let go 120 ms late; these games act when a key is let go (20 November).
  uint8_t held = 0;
  for (int i = 0; i < 3; i++) {
    if ((tapped & (1 << i)) && !(keysDown & (1 << i)) && (int32_t)(keyHeldUntil[i] - ms) <= 0)
      keyHeldUntil[i] = ms + KEY_HOLD_MS;  // a new press
    if ((tapped & (1 << i)) || (int32_t)(keyHeldUntil[i] - ms) > 0)
      held |= (uint8_t)(1 << i);
  }
  for (int i = 0; i < 3; i++) {
    if ((held ^ keysDown) & (1 << i))
      e0c6g_key(i, (held >> i) & 1);  // A left, B middle, C right
  }
  keysDown = held;

  const uint64_t runStartUs = esp_timer_get_time();
  uint64_t ticksRun = 0;
  while (ticksOwed > 0 && !e0c6g_crashed()) {
    const uint32_t ran = e0c6g_run((uint32_t)min<int64_t>(ticksOwed, CHUNK_TICKS));
    ticksRun += ran;
    ticksOwed -= ran;
    if ((uint64_t)esp_timer_get_time() - runStartUs > RUN_SLICE_US)
      break;
  }
  E->emu_secs = wallSeconds();  // the audio task follows this clock
  speedStats(esp_timer_get_time() - runStartUs, ticksRun);

  if (now - lastKeyPollUs > 12000) {
    batteryMeterTick();
    lastKeyPollUs = now;
    uint8_t pressed;
    buttonsPoll(&pressed);
  }
  if (menuCheckHold())
    resyncWanted = true;
  clockSync(boardTimeResyncTake());
  if (now - lastRenderUs > 33000) {
    lastRenderUs = now;
    const uint64_t renderStartUs = esp_timer_get_time();
    renderLcd(false);
    statRenderUs += esp_timer_get_time() - renderStartUs;
  }
  if (e0c6g_crashed()) {
    static bool told = false;
    if (!told) {
      told = true;
      Serial.printf("[e0c6] unknown op-code at %04x: the game stopped\n", (unsigned)e0c6g_crash_pc());
    }
  }
  if (ms - lastSaveMs > SAVE_EVERY_MS) {
    lastSaveMs = ms;
    e0c6Save();
  }
  powerMonoStep(dark, ticksOwed <= 0);  // rests (delay(1)); with the screen dark, a slower clock and on battery light sleep
}
