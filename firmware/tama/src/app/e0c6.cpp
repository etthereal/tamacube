#include "e0c6.h"

#include <SD.h>
#include <TamaBoard.h>
#include <esp_heap_caps.h>
#include <math.h>

#include "../e0c6/e0c6_glue.h"
#include "app.h"
#include "audio.h"
#include "battery_meter.h"
#include "boardtime.h"
#include "buttons.h"
#include "cardsave.h"
#include "romcard.h"
#include "core_exports.h"
#include "display.h"
#include "e0c6_icons.h"
#include "power.h"
#include "game.h"
#include "layout.h"
#include "lifecycle.h"
#include "menus.h"
#include "setup_wizard.h"
#include "tamago.h"
#include "ui.h"

// A tap is held at least e0c6g_min_tap_ms(): the game reads its keys on a timer, the P1 every 27 ms (80 ms), Tamaotch needs 180 ms.
constexpr uint64_t CATCH_UP_MAX_US = 2000000;  // time the toy fell behind (the screen coming on, a card save) is run in the next passes, up to this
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
  // Not supported, by their first two words (the owner, 26 November): the Digital Monster V1-V3 (0x587, 0xB71), which go to the
  // Digicube, and Yasashii (0x55F, 0x863), which needs eight keys. Keep this list the same as board_games.cpp's.
  uint8_t head[4] = {0};
  f.seek(0);
  if (f.read(head, 4) == 4 && ((head[0] == 0x05 && head[1] == 0x87 && head[2] == 0x0B && head[3] == 0x71) ||
                               (head[0] == 0x05 && head[1] == 0x5F && head[2] == 0x08 && head[3] == 0x63)))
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

// ---- sound: the buzzer's frequency and on / off arrive as they are written, the tone path wants timed events -------------------------

static inline double wallSeconds() {
  return (esp_timer_get_time() - soundStartUs) / 1e6;
}

// The toy's own clock for its sounds, as for the Tama-Go (tamago.cpp): the ticks it has run, set against the board's clock when the game
// (re)starts and moved on by the time it lost. A note used to be stamped with the board's clock at the moment the core happened to run
// it, and the core runs what it owes in one go: after a pause (the screen coming on for a call, a card save) the notes of the missed
// stretch all got nearly the same time, and what went past 100 ms was dropped under the note sounding then. PC model of this loop, the
// P1's call with the screen dark: its first beep (53 ms) played for 196 ms and the 56 ms silence after it for 3 (27 November). Stamped
// in the toy's time the notes keep their lengths; the sound plays 400 ms behind while the screen is dark, which covers such a pause.
static double toyOffset = 0;
static inline double toySeconds() {
  return toyOffset + (double)e0c6g_ticks() / E0C6_TICK_HZ;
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
      pushTone(toySeconds(), hz, 1);
      toneOn = true;
      toneHz = hz;
    }
  } else if (toneOn) {
    pushTone(toySeconds(), toneHz, 0);
    toneOn = false;
  }
}

// ---- saved game: two slots beside the ROM, the newer one kept until the next save is whole (cardsave.cpp) ----------------------------

void e0c6Save() {
  if (!ready)
    return;
  if (!cardReadyForSave())  // the card does not answer (romcard.cpp): the game goes on in memory, the frame shows the card mark
    return;
  const uint32_t size = e0c6g_state_size();
  uint8_t *blob = (uint8_t *)malloc(size);
  if (!blob)
    return;
  e0c6g_state_save(blob);
  const int slot = cardSaveWrite(game.path, blob, size);
  char path[80];
  cardSavePath(game.path, slot < 0 ? 0 : slot, path, sizeof path);
  if (slot >= 0) {
    Serial.printf("[e0c6] saved %s (ok)\n", path);
    cardSaveDone();
  } else {
    Serial.printf("[e0c6] can't write the save: the one before it is kept\n");
    cardSaveFailed("the saved game");
  }
  free(blob);
}

bool e0c6HasEnglish() {
  return ready && e0c6g_has_english();
}

bool e0c6English() {
  return gameLoadSetting("eng", 0) != 2;
}

void e0c6SetEnglish(bool english) {
  gameSaveSetting("eng", english ? 1 : 2);
  e0c6g_set_english(english);
  Serial.printf("[settings] language: %s\n", english ? "English" : "Japanese");
}

// Settings > Processor speed ("cpu", per game: 8 = fast menus; anything else is the toy's own). These toys work a key press out at
// about 4,500 instructions a second and take up to two thirds of a second over a menu step (the owner on the Angel, 2 December:
// "there's a considerable delay, for example, when pressing A to cycle through pie and candy"): that is the toy's own pace, so
// anything faster is a choice. The whole game faster was tried on a board and taken out the same day: 2 x and 4 x ("The game is
// unplayable on the angel at 2x, 4x speed"), then 1.5 x beside fast menus ("remove the 1.5x option for the menu, its not needed").
// The numbers those left in a game's settings (2, 4, 15) read as the toy's own. What fast menus does: e0c6g_set_fast_menus.
// The Angel only (the owner, 2 December: "it only needs to be on angel"): the first build with it gave every first-generation game
// the row, and an 8 that one of the others kept from then reads as the toy's own too.
bool e0c6HasFastMenus() {
  return e0c6g_icon_set() == E0C6_ICONSET_ANGEL;
}

bool e0c6FastMenus() {
  return e0c6HasFastMenus() && gameLoadSetting("cpu", 1) == 8;
}

void e0c6SetFastMenus(bool on) {
  gameSaveSetting("cpu", on ? 8 : 1);
  e0c6g_set_fast_menus(on);
  Serial.printf("[settings] processor speed: %s\n", on ? "fast menus" : "normal (the toy's)");
}

void e0c6WipeSave() {
  Serial.printf("[e0c6] %s %s\n", cardSaveWipe(game.path) ? "deleted the saved game of" : "no saved game:", game.path);
}

static bool loadSave() {
  return cardSaveLoad(game.path, e0c6g_state_size(), [](const uint8_t *state, uint32_t size) { return e0c6g_state_load(state, size) != 0; });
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

// The icons are printed on the LCD glass, not in the ROM, and every toy has its own: the P1 has food, light, play, medicine / toilet,
// status, discipline, attention, the Angel starts with the status meter, Genjintchi has a balance, a bone, a snake ... Each known toy's
// own are in e0c6_icons.h (the P1 and P2, the Angel, the Morino, Genjintchi, Umino, Tamaotch): 48 x 48 with soft
// edges, the size they have on the panel, made from BrickEmuPy's drawings of the glass (Tamaotch's from the icon pictures in its guide).
// Until 26 November they were 24 x 24 dots drawn double, and every toy showed the P1's order in the Tama-Go's art: right
// in meaning for the P1 and P2 only. A toy the list does not know gets the P1's set.
const uint8_t *e0c6IconRow(int icon, int row) {
  static int set = -1;
  if (set < 0 && ready) {
    const int own = e0c6g_icon_set();
    set = own >= 0 && own < E0C6_ICONSET_COUNT ? own : (int)E0C6_ICONSET_P1;
  }
  return E0C6_ICON_SETS[set < 0 ? (int)E0C6_ICONSET_P1 : set][icon][row];
}

void e0c6DrawDimmed(uint16_t *canvas) {
  uint8_t shades[E0C6_W * E0C6_H];
  e0c6Picture(shades);
  uint16_t dim[4];
  for (int s = 0; s < 4; s++)
    dim[s] = uiBlend(tamagoColour(s), 0, 10);
  for (int y = 0; y < LCD_PX; y++) {
    if (LCD_Y0 + y < uiClipTop() || LCD_Y0 + y >= uiClipBottom())
      continue;  // (only the rows being drawn: ui.h)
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
    for (int y = 0; y < E0C6_ICON_ART / 4; y++) {  // a quarter of the size: 12 x 12
      for (int x = 0; x < E0C6_ICON_ART / 4; x++)
        if (iconArtQuarter(e0c6IconRow, i, x, y) >= 12)  // a quarter of the block or more is ink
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
  // English or Japanese ("eng": 0 = not asked yet, 1 = English, 2 = Japanese). Not asked yet shows English until the question on
  // the first pass (e0c6Loop) has been answered.
  if (e0c6g_has_english())
    e0c6g_set_english(gameLoadSetting("eng", 0) != 2);
  e0c6g_set_fast_menus(e0c6FastMenus());  // before the save is loaded: the core keeps it across that
  const bool resumed = loadSave();
  e0c6g_sound_on();  // on by default (the owner, 20 November): the game's own mute can still be set while it runs
  soundStartUs = esp_timer_get_time() - 1000000;
  resyncWanted = true;  // the first pass sets the toy's clock (toyOffset) against this one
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

// ---- the knock sensor: a finger on the touch screen -------------------------------------------------------------------------------
// The Angel, Morino, Genjintchi, Umino and Tamaotch are tapped on the case at some moments (the Angel's bat, Tamaotch's rehearsal
// answers ...). The board has no such sensor: its touch screen stands in (the owner, 26 November). A finger anywhere on the lit screen
// is a knock for as long as it is there, and at least KNOCK_MS, which is what Tamaotch needs to count one (two of its looks, 100 ms
// apart). The touch chip is asleep in this app (petting.cpp): for these five games it is awake while the game's screen is lit and
// asleep with it, as for the 4U's store points (storepoint.cpp), so a dark toy in a pocket is not knocked.
static void sensorPoll(bool dark) {
  constexpr uint32_t POLL_MS = 30, CHIP_WAKE_MS = 150, KNOCK_MS = 300;
  if (!e0c6g_has_sensor() || !touchAvailable())
    return;
  static bool chipAwake = false, knocking = false;
  static uint32_t chipReadyAt = 0, lastPoll = 0, knockUntil = 0;
  const uint32_t ms = millis();
  if (dark) {
    if (chipAwake) {
      touchSleep();
      chipAwake = false;
    }
    if (knocking) {
      e0c6g_sensor(0);
      knocking = false;
    }
    return;
  }
  if (!chipAwake) {
    touchWake();  // a reset pulse: it answers CHIP_WAKE_MS later
    chipAwake = true;
    chipReadyAt = ms + CHIP_WAKE_MS;
    return;
  }
  if ((int32_t)(ms - chipReadyAt) < 0 || ms - lastPoll < POLL_MS)
    return;
  lastPoll = ms;
  int x, y;
  const bool finger = touchRead(&x, &y);
  if (finger) {
    if (!knocking)
      knockUntil = ms + KNOCK_MS;
    buttonsNoteActivity();  // the screen stays lit as after a key
  }
  const bool want = finger || (knocking && (int32_t)(knockUntil - ms) > 0);
  if (want == knocking)
    return;
  knocking = want;
  e0c6g_sensor(want);
  if (want)
    Serial.println("[e0c6] finger on the screen: the toy's sensor is knocked");
}

void e0c6Loop() {
  static uint64_t lastUs = 0, lastKeyPollUs = 0, lastRenderUs = 0, remainder = 0;
  static uint32_t keyHeldUntil[3] = {0, 0, 0};
  static int64_t ticksOwed = 0;  // negative after an instruction ran past the due time: the next pass runs that much less
  static uint8_t keysDown = 0;
  static uint32_t lastSaveMs = 0;

  // The first pass of a Japanese game with English words that has never asked: the question, then the game as after a menu (setup has
  // finished by now and the panel is the game's; asked in e0c6Start it would have met the loading screen still drawing).
  static bool englishAsked = false;
  if (!englishAsked) {
    englishAsked = true;
    if (e0c6g_has_english() && gameLoadSetting("eng", 0) == 0) {
      const EnglishAnswer answer = setupAskEnglish();
      if (answer != ENGLISH_NOT_ANSWERED)  // not answered: English for now, nothing kept, asked again next start
        gameSaveSetting("eng", answer == ENGLISH_YES ? 1 : 2);
      e0c6g_set_english(answer != ENGLISH_NO);
      lifecycleResume();
      resyncWanted = true;  // the game stood still while the question was up: no catching up on that time
    }
  }

  const uint64_t now = esp_timer_get_time();
  if (resyncWanted || !lastUs) {
    lastUs = now;
    ticksOwed = 0;
    remainder = 0;
    resyncWanted = false;
    toyOffset = wallSeconds() - (double)e0c6g_ticks() / E0C6_TICK_HZ;  // the toy's clock starts again from now
  }
  const uint64_t due = min<uint64_t>(now - lastUs, 3600000000ull);  // (the cap only keeps the sum below in 64 bits)
  lastUs = now;
  const uint64_t scaled = due * E0C6_TICK_HZ + remainder;
  ticksOwed += (int64_t)(scaled / 1000000);
  remainder = scaled % 1000000;
  // A short fall behind is run in the next passes instead of dropped (it used to be dropped past 100 ms): dropped, it stretched the note
  // sounding then. Far behind (a long card write), the toy simply loses that time and its clock stays with the board's.
  const int64_t maxOwed = (int64_t)(CATCH_UP_MAX_US * E0C6_TICK_HZ / 1000000);
  if (ticksOwed > maxOwed) {
    const int64_t lost = ticksOwed - maxOwed;
    statLostUs += (uint64_t)lost * 1000000 / E0C6_TICK_HZ;
    toyOffset += (double)lost / E0C6_TICK_HZ;
    ticksOwed = maxOwed;
  }

  const uint32_t ms = millis();
  const bool dark = displayMonoScreenTick();  // before the keys: a key that wakes the screen is not the game's
  const uint8_t tapped = buttonsForGame();  // held now, or tapped since the last pass
  if (tapped && prefillWritten)
    prefillActive = false;  // the player has started: the fields are theirs from here
  // A key is down while it is held, and a quick tap at least e0c6g_min_tap_ms() from when it went down. The minimum used to restart on
  // every pass while the key was held, so each key was let go 120 ms late; these games act when a key is let go (20 November).
  uint8_t held = 0;
  for (int i = 0; i < 3; i++) {
    if ((tapped & (1 << i)) && !(keysDown & (1 << i)) && (int32_t)(keyHeldUntil[i] - ms) <= 0)
      keyHeldUntil[i] = ms + (uint32_t)e0c6g_min_tap_ms();  // a new press
    if ((tapped & (1 << i)) || (int32_t)(keyHeldUntil[i] - ms) > 0)
      held |= (uint8_t)(1 << i);
  }
  for (int i = 0; i < 3; i++) {
    if ((held ^ keysDown) & (1 << i))
      e0c6g_key(i, (held >> i) & 1);  // A left, B middle, C right
  }
  keysDown = held;
  sensorPoll(dark);

  const uint64_t runStartUs = esp_timer_get_time();
  uint64_t ticksRun = 0;
  while (ticksOwed > 0 && !e0c6g_crashed()) {
    const uint32_t ran = e0c6g_run((uint32_t)min<int64_t>(ticksOwed, CHUNK_TICKS));
    ticksRun += ran;
    ticksOwed -= ran;
    if ((uint64_t)esp_timer_get_time() - runStartUs > RUN_SLICE_US)
      break;
  }
  E->emu_secs = toySeconds();  // the audio task follows this clock: the toy's, as its notes are stamped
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
  if (cardSaveWaits() ||  // (the card is back after a save that did not reach it: now)
      (ms - lastSaveMs > SAVE_EVERY_MS &&
       (audioQuietMs() >= CARD_WRITE_QUIET_MS || ms - lastSaveMs > SAVE_EVERY_MS + CARD_WRITE_GIVE_UP_MS))) {  // not mid-sound (audio.h)
    lastSaveMs = ms;
    e0c6Save();
  }
  powerMonoStep(dark, ticksOwed <= 0);  // rests (delay(1)); with the screen dark, a slower clock and on battery light sleep
}
