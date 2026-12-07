#include "../flavor.h"
#if TAMA_HAS_MEETS   /* the whole file: see flavor.h */
#include "meets.h"

#include <Preferences.h>
#include <esp_heap_caps.h>
#include <xtensa_perfmon_access.h>
#include <xtensa/xt_perf_consts.h>

#include "../meets/meets_core.h"
#include "../meets/meets_clockkeep.h"
#include "../meets/meets_keys.h"
#include "../meets/meets_sound.h"
#include "audio.h"
#include "battery_meter.h"
#include "boardtime.h"
#include "buttons.h"
#include "core_exports.h"
#include "display.h"
#include "game.h"
#include "meets_ble.h"
#include "menus.h"
#include "power.h"
#include "romcard.h"

// The firmware's sound tick (ch2) is expired every 8 ticks, and a note is played for as long as the game counts it: a real
// toy plays its tunes at 1.01 ms a tick (a video of 1 December 2026; until then notes were replayed 8.75/8 longer, after the
// length of one note in an earlier video). The notes of one burst keep their spacing, and a new burst never overlaps the
// previous one. meets/meets_sound.h places them and has the history of the stretch and of its limits.
constexpr uint32_t INSTRUCTIONS_PER_MS = 22000;  // what the real CPU runs per ms (from the real unit's redraw times)
constexpr uint32_t TICK_COUNTER_ADDRESS = 0xF8013200u;
constexpr uint32_t TICK_US = 1000;
constexpr uint64_t RESYNC_LAG_US = 300000;  // far behind (a menu, a long SD write): drop the lag instead of racing it
constexpr uint64_t SLICE_US = 8000;
constexpr uint32_t SAVE_QUIET_MS = 2000;  // saves are written once the game has been quiet this long
constexpr uint32_t STATS_INTERVAL_MS = 5000;
constexpr double SOUND_AHEAD_SECONDS = 0.04;  // a burst starts this far ahead: after a key press the game's redraw holds its ticks back for about 70 ms, and a
                                              // note's end arriving after its time left the note sounding, a drone under the select chime
constexpr double SOUND_CHIP_WAKE_SECONDS = 0.1;  // a burst that finds the sound chip in standby (app/power.cpp) starts this much later

static MeetsCore *core = nullptr;
static uint64_t soundStartUs = 0;  // wall time the audio clock counts from
static bool resyncWanted = true;

// The audio clock: wall seconds since the Meets started. The emulation may run behind real time; the sound must not.
static inline double wallSeconds() {
  return (esp_timer_get_time() - soundStartUs) / 1e6;
}

void meetsCopyPicture(uint16_t *image128) {
  for (int y = 0; y < 128; y++)
    memcpy(image128 + y * 128, &E->lcd.gram[y][0], 256);
}

// Waking is a cold start: the firmware boots again and clears its screen before it draws the Tamagotchi. Until its first real picture
// (or for HOLD_PICTURE_MS at most) the panel keeps the picture from before the sleep instead of going dark in between.
constexpr uint32_t HOLD_PICTURE_MS = 4000;
static bool holdPicture = false;
static uint32_t holdSinceMs = 0;

static bool frameIsBlank(const uint16_t *frame) {
  for (int i = 1; i < 128 * 128; i++)
    if (frame[i] != frame[0])
      return false;
  return true;
}

static uint32_t picturesSent = 0;  // pictures the firmware has sent to its LCD (the key buffer asks whether one came since a press)

// The toy's backlight: channel 1 of its timer block as a PWM (C0020020 control, bit 13 = running; C0020028 the reload, 0xCBEB in every
// build; C002002C the compare). Lit from the reload up to the compare: 0xCBEA is off. The CONTRAST setting is a bar of seven: 0xE5F4
// (half the period) is its default, the fourth bar; B goes up to 0xEB29, 0xF05F, 0xF594 (60, 70, 80 %), A down to 0xE0BF, 0xDB89,
// 0xD654 (40, 30, 20 %). Returns 0 (off) to 255 (the brightest step, 80 %), as the Epson games' BRIGHTNESS is followed (emulation.cpp).
// Until 28 November half the period counted as the brightest: only the steps below the default had been tried on the PC (25 November),
// so the three bars above it changed nothing ("There's 7 bar, only the first 4 from the left show changes").
static int backlightLevel() {
  const uint32_t control = core->tmr[0x20 >> 2], reload = core->tmr[0x28 >> 2] & 0xFFFF, compare = core->tmr[0x2C >> 2] & 0xFFFF;
  if (!(control & 0x2000) || compare <= reload + 1)
    return 0;
  const uint32_t lit = (compare - reload) * 1000u / (0x10000u - reload);  // per mille of the period
  return constrain((int)((lit * 255u + 400u) / 800u), 1, 255);
}

// Settings > Screen "Always on" (2026-11-28; until then the Meets showed the row and ignored it). The toy puts itself to sleep about 31 s after the
// last key: its timer interrupt counts the seconds in a byte and sleeps above 30 (meets_fw.c find_idle_timer). While its backlight is lit the count
// is kept under 20, so the screen stays on and the toy goes on living on it; a wake-up from its alarm (backlight off) is left to go back to sleep.
// The two 2018 Japanese builds count another way: there the setting does nothing yet.
static void keepAwakeIfAlwaysOn(bool lit) {
  if (gameSettings.screenMode != SCREEN_ALWAYS_ON || !lit || !core->fw)
    return;
  const uint32_t at = core->fw->idle_secs;
  static bool told = false;
  if (!told && core->fw->sram_scanned) {
    told = true;
    if (at)
      Serial.printf("[meets] screen always on: keeping the toy's %u s timeout from running out (counter %08x)\n", (unsigned)core->fw->idle_limit + 1, (unsigned)at);
    else
      Serial.println("[meets] screen always on: this build's screen timeout was not found, the toy sleeps as usual");
  }
  if (!at)
    return;
  uint8_t *seconds = core->sram + (at - MEETS_SRAM_BASE);
  if (*seconds > 20)
    *seconds = 0;
}

static void onFlush(MeetsCore *c, void *) {
  const uint32_t pointer = meets_picture_addr(c);  // where the LCD transfer reads its 128 x 128 RGB565 picture from
  if (!pointer)
    return;
  picturesSent++;
  const uint16_t *frame = (const uint16_t *)(c->sram + (pointer - 0xF8000000u));
  if (holdPicture) {
    if (millis() - holdSinceMs < HOLD_PICTURE_MS && frameIsBlank(frame))
      return;
    holdPicture = false;
    Serial.printf("[meets] first picture %lu ms after waking\n", (unsigned long)(millis() - holdSinceMs));
  }
  for (int y = 0; y < 128; y++)
    memcpy(&E->lcd.gram[y][0], frame + y * 128, 256);
}

// The connection chime (Download, App, Visit) used to be played two octaves up here by hand (22 November): the core worked its notes out
// as 262 / 330 / 392 Hz. They are the menu sound's C-E-G, played while the toy runs at its fast clock: the core now follows that clock
// for the pitch (meets_core.c TONE_HZ) and they arrive as 1047 / 1319 / 1568 Hz, like every other note of those scenes.

static void pushToneEvent(double t, float hz, uint8_t on) {
  auto *ev = &E->tone_ev[E->tone_ev_w % TONE_EV_N];
  ev->cyc = 0;
  ev->t = t;
  ev->freq = hz;
  ev->duty = 0.5f;
  ev->on = on;
  E->tone_ev_w++;
}

// The buzzer started a note, changed its pitch or stopped: it goes to the audio task now, placed by the ticks since the burst began. Notes used to be
// queued only when they ended: by then a long note's start had passed, and it played late, leaving a hole that sounded like a skipped note.
static MeetsSound soundPlace;

static void onTone(MeetsCore *c, void *, int on, double hz, uint32_t ticks) {
  if (audioToneLogging) {
    Serial.printf("[meets-tone] %s %.1f Hz len %u ticks (tick %d)\n",
                  on == 2 ? "chg"
                  : on    ? "ON "
                          : "off",
                  hz, (unsigned)ticks, c->tick_n);
  }
  // (the sound chip in standby, as through the toy's own wake-ups: it is set up again once this note is queued, about 50 ms with the
  // amplifier, so the burst starts that much later rather than without the start of its first note)
  const double lead = SOUND_AHEAD_SECONDS + (powerSoundChipDown() ? SOUND_CHIP_WAKE_SECONDS : 0.0);
  pushToneEvent(meets_sound_place(&soundPlace, (uint32_t)c->tick_n, on, wallSeconds(), lead), (float)hz, on ? 1 : 0);
}

// ---- the clock chip, kept while this app is not running (meets/meets_clockkeep.h has the why and the rules) ----------------------------
// One record per game in NVS ("meetsclk", key c<hash of the game's path>): the chip's registers, its count and the board time it was read
// at. Stored when it changes (not more often than CHIP_STORE_GAP_MS), with the chip as it is (count and registers) every CHIP_REGS_MS and
// when the game is left (meetsSaveClock): whether the toy was asleep or awake then decides how its firmware starts next time.
constexpr uint32_t CHIP_STORE_GAP_MS = 5000, CHIP_REGS_MS = 5 * 60 * 1000;
static MeetsChipKeep chipKeep;
static Preferences chipStore;
static bool chipStoreOpen = false;

// The seconds the kept record counts by. They were the board's clock, so the time a game was away (another game played, the board
// off) was made up at its next start. The owner, 24 November: "while a game is not running, its time should stand still", for every
// game, and nobody sets the board's clock any more. So the count goes on from the record's own at the start (chipGiveBack) by this
// chip's timer: only while the game runs. Never 0 (meets_clockkeep.h takes 0 as "no clock").
static uint32_t epochAtStart = 1000000;  // a game without a record: any start will do
static uint32_t realEpoch(bool = false) {
  const uint32_t epoch = epochAtStart + (uint32_t)(esp_timer_get_time() / 1000000);
  return epoch ? epoch : 1;
}
static void chipStoreRecord() {
  if (!chipStoreOpen || !chipKeep.have)
    return;
  char key[12];
  snprintf(key, sizeof key, "c%08lx", (unsigned long)game.hash);
  chipStore.putBytes(key, &chipKeep.rec, sizeof chipKeep.rec);
  chipKeep.dirty = 0;
}
// At the start, before the firmware's first instruction: the chip as it was left, moved on by the real time since.
static void chipGiveBack() {
  chipStoreOpen = chipStore.begin("meetsclk", false);
  static MeetsChipRecord rec;  // (273 bytes: not on the stack)
  char key[12];
  snprintf(key, sizeof key, "c%08lx", (unsigned long)game.hash);
  const bool got = chipStoreOpen && chipStore.getBytesLength(key) == sizeof rec && chipStore.getBytes(key, &rec, sizeof rec) == sizeof rec;
  if (got && rec.magic == MEETS_CHIP_MAGIC)  // on from the record's own count: the time this game was not running adds nothing
    epochAtStart = rec.epoch - (uint32_t)(esp_timer_get_time() / 1000000);
  const uint32_t epoch = got && rec.magic == MEETS_CHIP_MAGIC ? rec.epoch : realEpoch(true);
  if (meets_chip_restore(&chipKeep, core, got ? &rec : nullptr, epoch, (uint32_t)core->tick_n))
    Serial.printf("[meets] clock chip kept: given back as it was left (the time away is not counted), chip count %lu\n", (unsigned long)core->ext_time);
  else
    Serial.printf("[meets] clock chip: nothing kept (%s)\n", got ? "its record could not be used" : "first start of this game");
}
// A record was given back and the firmware may still be setting its own clock (a cold start's default, then CONTINUE): the board's clock
// is not applied meanwhile (it would move the chip by the placeholder's error).
static bool chipBusy() {
  return chipKeep.have && (chipKeep.cold || (uint32_t)core->tick_n - chipKeep.start_tick < MEETS_CHIP_COLD_TICKS);
}
// About once a second, and at once when the firmware has set the chip.
static void chipKeepStep(uint32_t ms) {
  static uint32_t lastMs = 0, regsMs = 0, storedMs = 0;
  if (core->ext_sets == chipKeep.sets_seen && ms - lastMs < 1000)
    return;
  lastMs = ms;
  const uint8_t coldBefore = chipKeep.cold;
  const uint32_t putBefore = chipKeep.put_back, takenBefore = chipKeep.taken;
  const int32_t moved = meets_chip_keep(&chipKeep, core, realEpoch(), meets_time_screen_open(core), (uint32_t)core->tick_n);
  const unsigned h = core->rtc_sec / 3600, m = core->rtc_sec / 60 % 60, s = core->rtc_sec % 60;
  if (chipKeep.put_back != putBefore)
    Serial.printf("[meets] clock: the kept time put back after the game's own (%+ld s): %02u:%02u:%02u\n", (long)moved, h, m, s);
  else if (moved)
    Serial.printf("[meets] clock: %ld s the game did not count made up: %02u:%02u:%02u\n", (long)moved, h, m, s);
  else if (chipKeep.taken != takenBefore)
    Serial.printf("[meets] clock: the game set its time (%02u:%02u:%02u): kept from now on\n", h, m, s);
  else if (chipKeep.cold && !coldBefore)
    Serial.println("[meets] clock: the game started from cold: its own default until CONTINUE");
  if (ms - regsMs > CHIP_REGS_MS) {  // the record moves up to the chip as it is now: a restart without meetsSaveClock (power cut, crash) loses no more
    regsMs = ms;
    meets_chip_rebase(&chipKeep, core, realEpoch());
  }
  if (chipKeep.dirty && ms - storedMs > CHIP_STORE_GAP_MS) {
    storedMs = ms;
    chipStoreRecord();
  }
}
// The game is left (another game, a flash, power off): the record takes the chip as it is now, its count included. It took only the
// registers (29 November: the count and the time it was read at stayed those of the last time the clock was set, so each restart put the
// game's clock back there: a board flashed on the 29th started at 3 pm on the 28th). Time the core did not count is made up first.
void meetsSaveClock() {
  if (!core)
    return;
  meets_chip_keep(&chipKeep, core, realEpoch(), meets_time_screen_open(core), (uint32_t)core->tick_n);
  meets_chip_rebase(&chipKeep, core, realEpoch());
  chipStoreRecord();
  Serial.printf("[meets] clock saved: chip count %lu, game time %02u:%02u:%02u\n", (unsigned long)core->ext_time, (unsigned)(core->rtc_sec / 3600),
                (unsigned)(core->rtc_sec / 60 % 60), (unsigned)(core->rtc_sec % 60));
}

// Sets the SoC's clock to `secs` (time of day) and moves the clock chip's count by as much: about every 33 s the game copies the chip's
// time back into the SoC clock, so setting only the SoC clock was undone each time (21 November: a save restored an hour behind was set
// right and put back again all evening, each time with a burst of game work while the screen kept turning on). The chip's alarm moves
// with it, so the next wake-up stays the same distance away. Returns how many seconds the clock moved.
static int setGameClock(uint32_t secs) {
  int diff = (int)secs - (int)core->rtc_sec;
  diff = ((diff % 86400) + 86400 + 43200) % 86400 - 43200;
  core->rtc_sec = secs;
  core->rtc_ms = 0;
  core->ext_time += diff;
  if (core->ext_alarm_set)
    core->ext_alarm += diff;
  meets_chip_rebase(&chipKeep, core, realEpoch());  // the kept record follows (meets_clockkeep.h)
  return diff;
}
// The SoC's clock (time of day in seconds) takes the board time: at the start and when the owner changed the time or the follow switch.
// The date is kept by the game itself (its save), only the time of day is set here.
static void applyBoardTime() {
  if (!core || !boardTimeFollowed() || chipBusy())  // (busy: the kept chip gives the game its time; the 5 s check below sees to the rest)
    return;
  BoardTime t;
  if (!boardRtcRead(&t) || !boardTimeFieldsOk(t))
    return;
  setGameClock((uint32_t)t.hour * 3600 + (uint32_t)t.minute * 60 + t.second);
  Serial.printf("[meets] clock set to the board time %02d:%02d:%02d\n", t.hour, t.minute, t.second);
}
// The time-setting screen of a fresh save opens with 1/1 12:00 AM: the core writes the real time into it (meets_time_prefill). Called every pass.
static void timePrefill(uint64_t nowUs) {
  static uint64_t lastRunUs = 0, lastReadUs = 0;
  static BoardTime t;
  static bool valid = false;
  if (!core)
    return;
  if (!boardTimeFollowed()) {
    core->time_keys = 0;
    core->time_st = 0;
    return;
  }
  if (nowUs - lastRunUs < 30000)
    return;
  lastRunUs = nowUs;
  if (!valid || nowUs - lastReadUs > 1000000) {
    lastReadUs = nowUs;
    valid = boardRtcRead(&t) && boardTimeFieldsOk(t);
  }
  if (!valid)
    return;
  meets_time_prefill(core, t.month, t.day, t.hour, t.minute);

  // The game resets the SoC clock itself while it starts (to 00:00, then to the time it has saved) and a saved game ignores what the first pass
  // wrote: every 5 s the clock is compared with the board time and set again when it is more than 3 s off. Only the time of day: the date is the game's own.
  static uint64_t lastDriftUs = 0;
  if (nowUs - lastDriftUs < 5000000)
    return;
  lastDriftUs = nowUs;
  if (chipBusy())
    return;
  const int boardSecs = (int)((t.hour * 3600u + t.minute * 60u + t.second + (nowUs - lastReadUs) / 1000000) % 86400);
  int diff = boardSecs - (int)core->rtc_sec;
  diff = ((diff % 86400) + 86400 + 43200) % 86400 - 43200;
  if (diff > 3 || diff < -3) {
    setGameClock((uint32_t)boardSecs);
    Serial.printf("[meets] clock was %d s off: set to the board time %02d:%02d:%02d\n", diff, boardSecs / 3600, boardSecs / 60 % 60, boardSecs % 60);
  }
}
static bool boardTimePending = true;  // applied in the first loop pass: the game's settings (follow switch) are loaded after meetsStart()

// When each 4 KB page of the game's flash was last written to the card (persistStep). MEETS_NGRAN * 16 of them, in PSRAM (meetsStart): 8 KB of internal memory the Bluetooth radio needs
static uint32_t *pageSavedMs = nullptr;

void meetsStart() {
  // The CPU state is touched on every instruction: keep it out of PSRAM.
  core = (MeetsCore *)heap_caps_calloc(1, sizeof(MeetsCore), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  uint8_t *sram = (uint8_t *)heap_caps_calloc(1, MEETS_SRAM_SIZE, MALLOC_CAP_SPIRAM);
  if (!core || !sram)
    fatalScreen("no memory for Meets");
  core->sram = sram;
  audioSetClock(wallSeconds);  // not E->emu_secs: the main loop sets that, and a screen redraw holding it up froze the sound mid-note
  core->rom_ff = rom_ff_page;
  soundStartUs = esp_timer_get_time() - 1000000;
  soundPlace = MeetsSound{};  // the audio clock starts again: nothing placed on the old one counts
  int pagedGranules = 0;
  for (int g = 0; g < MEETS_NGRAN; g++) {
    core->rom[g] = E->ovl[g];  // the loaded granules (erased ones share the 0xFF page)
    if (uint8_t **pages = romPagedGranule(g)) {  // of the save area, held page by page (romcard.cpp, meets_core.h)
      core->rom_sub[g] = pages;
      core->rom[g] = nullptr;
      pagedGranules++;
      for (int p = 0; p < 16; p++)
        core->rom_pages_held += pages[p] != nullptr;
    }
  }
  core->rom_paged_from = ROM_PAGED_FROM_GRANULE;  // and what the game writes there from now on takes a page at a time
  romSpareBounds(&core->rom_ro_lo, &core->rom_ro_hi);  // granules read in place from the chip's own flash: copied before a write
  Serial.print("[meets] save area: ");
  Serial.print(pagedGranules);
  Serial.print(" granules held page by page, pages of 4 KB: ");
  Serial.println((unsigned)core->rom_pages_held);
  core->ch2_div = 8;
  core->ipt = INSTRUCTIONS_PER_MS;
  // The firmware runs its CPU four times faster (96 MHz) for the hatching's egg shake, an evolution and while its Bluetooth module is up,
  // and the core follows that: work it only counts (a save's passes, a redraw's time) is over in a quarter of the ticks there. Before, the
  // save inside the hatching and inside an evolution froze the scene and its music for 7 s where the toy takes about 2 ("hatch sound and
  // animation slow", "slow sounds", 25 November). What the toy's flash chip itself takes is not known: 2 s is the CPU's share.
  core->clock_model = 1;
  core->hle = 1;
  core->idle_passes = 1;
  core->on_flush = onFlush;
  core->on_tone = onTone;
  pageSavedMs = (uint32_t *)heap_caps_calloc(MEETS_NGRAN * 16, sizeof(uint32_t), MALLOC_CAP_SPIRAM);
  if (!pageSavedMs)
    fatalScreen("no memory for Meets");
  meetsBleAttach(core);
  const uint32_t scanStartMs = millis();
  meets_reset(core);  // finds the hooks in this build's code (meets_fw.c): no list of known builds
  chipGiveBack();
  const MeetsFw *f = core->fw;
  Serial.printf("[meets] code search %lu ms: idle gates %d/3, time screen %s, DOWNLOAD countdown %s\n", (unsigned long)(millis() - scanStartMs),
                !!f->gate_main + !!f->gate_wait + !!f->gate_tick, f->time_sig[0] ? "found" : "NOT found",
                f->countdown ? "found" : "not in this build");

  Lcd *lcd = &E->lcd;
  lcd->sleep_out = true;
  lcd->disp_on = true;
  lcd->inverted = false;
  lcd->madctl = 0;
  memset(lcd->gram, 0, sizeof lcd->gram);
  E->stay_awake = true;  // the panel is always lit (the firmware has no LCD sleep that is modelled)
  Serial.printf("[meets] core ready: %u KB SRAM, HLE renderer %s, native functions %s\n", (unsigned)(MEETS_SRAM_SIZE / 1024),
                core->hle ? "on" : "off", core->native_found ? "on" : "off (another firmware build)");
}

// The On rewrites its clock record (two pages at 7FE000) every time it wakes, once a minute, and marks ~90 pages written with the
// same bytes as before. Pages whose bytes did not change are not written at all, and the background save writes the same page at most
// every PAGE_REWRITE_MS: a flash sector erased every minute would wear out within months. Saves the owner asks for write everything.
constexpr uint32_t PAGE_REWRITE_MS = 15 * 60 * 1000;

static bool persistStep(bool background) {
  if (!romIsOpen())
    return false;
  const uint32_t ms = millis();
  for (int g = 0; g < MEETS_NGRAN; g++) {
    if (!core->rom_dirty[g])
      continue;
    for (uint16_t bits = core->rom_dirty[g]; bits; bits &= (uint16_t)(bits - 1)) {
      const int page = __builtin_ctz(bits), index = g * 16 + page;
      if (background && pageSavedMs[index] && ms - pageSavedMs[index] < PAGE_REWRITE_MS)
        continue;  // written recently: later
      const size_t offset = ((size_t)g << MEETS_GRAN_SHIFT) + (size_t)page * 4096;
      // (a granule held page by page: its page, or the blank page for one the game has erased)
      const uint8_t *paged = meets_rom_page(core, (uint32_t)offset);
      const uint8_t *data = core->rom[g] ? core->rom[g] + (size_t)page * 4096 : paged ? paged : rom_ff_page;
      if (!cardReadyForSave())
        return false;  // the card does not answer (romcard.cpp): the page stays marked, for when it does
      if (!romPageMatches(offset, data)) {
        if (!romWritePage(offset, data))
          return false;  // it did not arrive: stays marked
        pageSavedMs[index] = ms | 1;
      } else {
        cardSaveDone();  // the card holds this page as it is: it counts as a save that arrived (the card mark goes)
      }
      core->rom_dirty[g] &= (uint16_t)~(1u << page);
      return true;
    }
  }
  return false;
}

bool meetsPersistStep() {
  return persistStep(false);
}

// ---- main loop ----------------------------------------------------------------------------------------------------------------

struct MeetsStats {
  uint64_t ticks, instructions, wallUs, runUs, runs, fullTicks;
};
static MeetsStats stats;

// Where the program counter is when a tick's instructions run out: what a busy game spends its time on (the stats print the top ones).
struct HotSpot {
  uint32_t pc, hits;
};
constexpr int HOT_SPOTS = 64;
static HotSpot hotSpots[HOT_SPOTS];

static void noteHotSpot(uint32_t pc) {
  const uint32_t bucket = pc & ~0xFu;
  HotSpot &h = hotSpots[(bucket >> 4) % HOT_SPOTS];
  if (h.pc == bucket) {
    h.hits++;
  } else if (h.hits <= 1) {
    h = {bucket, 1};
  } else {
    h.hits--;
  }
}

// The toy's CPU runs 22 million instructions a second and this interpreter about 2.4: a tick that took all it wanted took about 10 ms, and the
// game's clock and its sound (which the tick's interrupt drives) slowed to a tenth, with silent gaps. Ticks now keep real time and the main loop
// gets what is left: a busy game draws fewer frames, but its clock and sound stay right.
constexpr uint32_t TICK_WORK_US = 900;           // of each millisecond (600 while the picture was pushed on this core: the push now runs on the other)
constexpr uint32_t MIN_TICK_INSTRUCTIONS = 1000;  // the interrupt handler takes about 460: it must always finish, or the next tick is lost
constexpr uint64_t BEHIND_US = 2000;             // this late: only the interrupt handler until it has caught up
constexpr uint32_t ARM_MODE_IRQ = 0x12;
constexpr int IRQ_FINISH_STEPS = 3000;

static MeetsKeys keyBuffer;

// Runs the ticks that are due, one millisecond of the toy each.
static void runDueTicks(uint64_t *nextTickUs) {
  static float usPerInstruction = 0.6f;
  static bool endedAtGate = false;  // the tick before left the main loop idle at its gate
  const uint64_t sliceEnd = esp_timer_get_time() + SLICE_US;
  uint64_t t;
  while ((t = esp_timer_get_time()) >= *nextTickUs && t < sliceEnd) {
    const uint64_t r0 = esp_timer_get_time();
    // The toy's CPU is slow: what the native renderer drew instantly is paid for in ticks first.
    uint32_t budget = meets_budget(core);
    // The keys go through a small buffer (meets/meets_keys.h): a press lasts at least 45 ticks from when it started (a longer one ends
    // when the key is let go), and one made while the firmware is still redrawing for the press before is given when that is over,
    // instead of being thrown away by the firmware.
    const uint8_t pressed = meets_keys_tick(&keyBuffer, buttonsForGame(), budget < 200, endedAtGate, (uint32_t)core->tick_n);
    // The sound stays close to the keys while they keep coming, and a tune that plays by itself keeps its rests (meets/meets_sound.h).
    static uint8_t pressedBefore = 0;
    if (pressed & ~pressedBefore)
      meets_sound_key(&soundPlace, wallSeconds());
    pressedBefore = pressed;
    // A key press does not wait for a redraw to be paid for: the picture is on the screen already, and the icon menu opened up to
    // 0.3 s late when the press fell into the room animation's redraw.
    if (keyBuffer.skip_wait && core->debt) {
      core->debt = 0;
      budget = meets_budget(core);
    }
    core->keys = (uint8_t)(pressed << 5) | core->time_keys;  // (time_keys: the time-setting screen's virtual B presses, meets_time_prefill)
    uint64_t executed = 0;
    endedAtGate = false;
    const uint32_t wakesBefore = core->wakes, keyReadsBefore = core->key_reads;
    if (budget < 200) {
      meets_tick_busy(core);
    } else {
      const uint32_t fits = t > *nextTickUs + BEHIND_US ? MIN_TICK_INSTRUCTIONS
                                                        : max(MIN_TICK_INSTRUCTIONS, (uint32_t)(TICK_WORK_US / usPerInstruction));
      const uint32_t allowed = min(budget, fits);
      const bool wasAsleep = core->powered_off;
      const uint64_t chargedBefore = core->charged;
      executed = meets_run(core, allowed);
      if (executed >= allowed) {
        noteHotSpot(core->r[15]);
        stats.fullTicks++;
      } else {
        endedAtGate = core->at_gate;
      }
      // The instructions ran out inside the interrupt handler: it finishes first, or the next tick would find interrupts masked and be lost.
      for (int k = 0; k < IRQ_FINISH_STEPS && (core->cpsr & 0x1F) == ARM_MODE_IRQ; k++) {
        core->stop = 0;
        meets_run(core, 1);
      }
      meets_tick(core);
      // Asleep, a tick runs no instructions and its time over 1 drove the estimate up to 10 us or more: the toy then woke with 1000
      // instructions a tick (the least), about half its share, for the first 70 or so ticks of its cold start. Only awake ticks count.
      // Nor does work the core did natively and only counted (a flash write, the passes of a plain loop: no time to speak of): a tick
      // full of it read as 0.02 us an instruction, and the ticks after the LCD clear of a cold start were given three times what fits.
      const uint64_t counted = core->charged - chargedBefore, interpreted = executed > counted ? executed - counted : 0;
      if (!wasAsleep && interpreted >= 100)
        usPerInstruction += ((float)(esp_timer_get_time() - r0) / interpreted - usPerInstruction) * 0.05f;
    }
    // A key that woke the toy stays down for it until its cold start has looked at the keys (meets/meets_keys.h): a quick tap ended
    // before that, and the toy went straight back to sleep.
    if (core->key_reads != keyReadsBefore)
      meets_keys_scanned(&keyBuffer);
    if (core->wakes != wakesBefore)
      meets_keys_woke(&keyBuffer, (uint32_t)core->tick_n);
    // Leaving the icon menu with C, the firmware starts its frame countdown (500 ticks) and only draws the room when that has run out:
    // half a second of nothing on the toy itself. A countdown it starts for a key press and then just waits for is run out at once.
    if (meets_keys_first_frame(&keyBuffer, (uint32_t)core->tick_n, meets_slow_timer(core), picturesSent, endedAtGate))
      meets_slow_timer_expire(core);
    stats.runUs += esp_timer_get_time() - r0;
    stats.runs++;
    stats.instructions += executed;
    stats.ticks++;
    *nextTickUs += TICK_US;
  }
}

static void saveWhenQuiet(uint32_t ms) {
  static uint32_t dirtySum = 0, dirtyAt = 0;
  uint32_t sum = 0;
  for (int g = 0; g < MEETS_NGRAN; g++)
    sum += (uint32_t)core->rom_dirty[g] * (uint32_t)(g + 1);
  if (sum != dirtySum) {
    dirtySum = sum;
    dirtyAt = ms;
  } else if (sum && ms - dirtyAt > SAVE_QUIET_MS) {
    persistStep(true);
  }
}

static void printStats(uint32_t ms) {
  static uint32_t lastMs = 0;
  if (ms - lastMs <= STATS_INTERVAL_MS)
    return;
  Serial.printf(
      "[meets] %.0f ticks/s, %.2f Minstr/s, cpu %.0f%%, run %.2f us/instr (%.0f us/tick), pc=%08x cpsr=%08x tick var "
      "%u, PSRAM free %u, lost flash writes %u, %u MHz\n",
      stats.ticks / 5.0, stats.instructions / 5e6, 100.0 * stats.wallUs / 5e6,
      stats.instructions ? (double)stats.runUs / stats.instructions : 0.0,
      stats.runs ? (double)stats.runUs / stats.runs : 0.0, (unsigned)core->r[15], (unsigned)core->cpsr,
      (unsigned)meets_rd32(core, TICK_COUNTER_ADDRESS), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
      (unsigned)core->oom_n, (unsigned)getCpuFrequencyMhz());
  static uint32_t lostSeen = 0;
  Serial.printf("[meets] ticks out of instructions %u, lost ticks +%u, owed %u, sound behind %d ms at most", (unsigned)stats.fullTicks,
                (unsigned)(core->lost_ticks[0] + core->lost_ticks[1] - lostSeen), (unsigned)core->debt, (int)(soundPlace.worst_lag * 1000.0));
  soundPlace.worst_lag = 0;
  lostSeen = core->lost_ticks[0] + core->lost_ticks[1];
  Serial.printf(", native %d calls %u %u %u waits %u", core->native, (unsigned)core->native_calls[0], (unsigned)core->native_calls[1], (unsigned)core->native_calls[2], (unsigned)core->wait_stops);
  core->wait_stops = 0;
  Serial.printf(" flash %d calls %u %u bytes %u ok %u bad %u", core->flash_mode, (unsigned)core->flash_calls[0], (unsigned)core->flash_calls[1], (unsigned)core->flash_bytes, (unsigned)core->flash_ok, (unsigned)core->flash_bad);
  memset(core->flash_calls, 0, sizeof core->flash_calls);
  core->flash_bytes = 0;
  static uint32_t heldBackSeen = 0;
  if (keyBuffer.held_back != heldBackSeen)
    Serial.printf(", keys held back %u (late %u)", (unsigned)(keyBuffer.held_back - heldBackSeen), (unsigned)keyBuffer.late);
  heldBackSeen = keyBuffer.held_back;
  static uint32_t stillSeen = 0;      // presses in a row that did not wait out the toy's drawing time (a still screen: menus, lists)
  if (keyBuffer.fresh_still != stillSeen)
    Serial.printf(", quick presses at once %u", (unsigned)(keyBuffer.fresh_still - stillSeen));
  stillSeen = keyBuffer.fresh_still;
  static uint32_t framesEarlySeen = 0;
  if (keyBuffer.frames_early != framesEarlySeen)
    Serial.printf(", first frames early %u", (unsigned)(keyBuffer.frames_early - framesEarlySeen));
  framesEarlySeen = keyBuffer.frames_early;
  if (core->native == 2) {
    Serial.printf(" verify ok %u bad %u", (unsigned)core->verify_ok, (unsigned)core->verify_bad);
    if (core->verify_bad)
      Serial.printf(" last kind %u real %08x native %08x from %08x", (unsigned)core->verify_last[0], (unsigned)core->verify_last[1], (unsigned)core->verify_last[2], (unsigned)core->verify_last[3]);
  }
  memset(core->native_calls, 0, sizeof core->native_calls);
  if (stats.fullTicks > 100) {  // busy: where it was
    Serial.print(", hot");
    for (int shown = 0; shown < 6; shown++) {
      int best = -1;
      for (int i = 0; i < HOT_SPOTS; i++) {
        if (hotSpots[i].hits && (best < 0 || hotSpots[i].hits > hotSpots[best].hits))
          best = i;
      }
      if (best < 0)
        break;
      Serial.printf(" %08x:%u", (unsigned)hotSpots[best].pc, (unsigned)hotSpots[best].hits);
      hotSpots[best].hits = 0;
    }
  }
  Serial.println();
  memset(hotSpots, 0, sizeof hotSpots);
  stats = {};
  lastMs = ms;
}

void meetsLoop() {
  static uint64_t lastKeyPollUs = 0, lastRenderUs = 0, nextTickUs = 0;
  uint64_t now = esp_timer_get_time();
  if (resyncWanted || !nextTickUs) {
    nextTickUs = now;
    resyncWanted = false;
  }
  if (now > nextTickUs + RESYNC_LAG_US)
    nextTickUs = now;
  const uint64_t emulationStart = now;
  runDueTicks(&nextTickUs);
  meetsBleTick(millis());  // the game's Bluetooth module (meets_ble.h): what it and the radio have for each other
  static bool scanReported = false;
  if (!scanReported && core->fw->sram_scanned) {  // the second search (SRAM) runs once the firmware has copied its routines there
    scanReported = true;
    const MeetsFw *f = core->fw;
    Serial.printf("[meets] renderer %s, flash writes %s%s\n", f->fill_g ? "found" : "NOT found", f->flash_write ? "found" : "NOT found",
                  core->fw_supported ? "" : ": this build runs without some shortcuts (slower)");
  }
  E->emu_secs = wallSeconds();  // the audio task follows this clock: wall time
  now = esp_timer_get_time();
  stats.wallUs += now - emulationStart;

  if (now - lastKeyPollUs > 12000) {
    batteryMeterTick();
    lastKeyPollUs = now;
    uint8_t pressed;
    if (buttonsPoll(&pressed)) {
      Serial.print("[btn] mask=");
      Serial.println(buttonsHeld());
    }
  }
  if (menuCheckHold())
    resyncWanted = true;
  if (boardTimeResyncTake() || boardTimePending) {
    const bool atStart = boardTimePending;
    boardTimePending = false;
    const uint32_t epoch = realEpoch(true);  // the board's clock may just have been set
    applyBoardTime();
    if (!atStart && !boardTimeFollowed())  // "Manually select time": the game's time stays as it is, the kept record goes by the board's new clock
      meets_chip_rebase(&chipKeep, core, epoch);
  }
  timePrefill(now);
  if (now - lastRenderUs > 33000) {
    lastRenderUs = now;
    // Asleep, the toy's screen is off; a key or its alarm wakes it. The alarm wakes it every few minutes to look after the Tamagotchi with
    // its screen dark (the panel lit up each time): a wake-up nobody asked for (no key, no sound) stays dark (displayUpdateWakePolicy).
    const bool awake = !core->powered_off;
    E->stay_awake = false;  // the "always on" setting does not apply: the toy has no screen of its own to keep on
    static bool wasAwake = true;
    if (wasAwake != awake) {
      wasAwake = awake;
      Serial.printf("[meets] %s (wake-ups so far %u)\n", awake ? "awake" : "asleep: screen off until a key or its alarm",
                    (unsigned)core->wakes);
      powerTestNote(awake ? "meets awake" : "meets asleep");
      if (awake) {
        holdPicture = true;
        holdSinceMs = millis();
      }
    }
    // The panel is lit while the toy lights its own backlight, and as bright as the toy makes it (backlightLevel above). Woken by a key
    // or for something to show (an egg hatching, a call, a poop) the firmware fades it in within 0.2 s; woken by its alarm only to look
    // after the Tamagotchi it never lights it, and it puts it out 80 ms before it cuts its power. Until 25 November the panel went by
    // the power alone and guessed which wake-ups to show from a key or a sound in the last 3 s: a poop was shown from its sound on, a
    // second into the four the toy stays up for ("screen doesn't stay on long enough when poop").
    const int level = awake ? backlightLevel() : 0;
    keepAwakeIfAlwaysOn(level > 0);
    static int levelBefore = -1;
    if ((level > 0) != (levelBefore > 0))
      Serial.println(level > 0 ? "[meets] backlight on" : "[meets] backlight off");
    const int levelWas = levelBefore;
    levelBefore = level;
    if (level > 0) {
      displaySetGameBacklight((uint8_t)level);
      // A step of the CONTRAST setting on a lit screen goes to the panel now. Left to the power code it was written at its next look at
      // the battery, seconds later: four quick presses showed as one jump ("it only sets the highest or the lowest", 25 November). Not
      // while the screen is coming on: that painting is done with the brightness at nothing and ends at the new level by itself.
      if (levelWas > 0 && level != levelWas && !displayPaintHidden())
        gfx->setBrightness(displayBrightnessFull());
    }
    E->lcd.disp_on = level > 0;
    displayShowWhenLit();
    // The picture goes to the panel on the other core (display.cpp) and the toy's ticks carry on meanwhile: a whole picture takes about
    // 23 ms, in which the ticks used to wait and then make up with the least they may run. Nothing else may draw until it is out, so the
    // rest of this pass waits here.
    displayPushStart(false);
    while (displayPushBusy()) {
      const uint64_t t0 = esp_timer_get_time();
      runDueTicks(&nextTickUs);
      E->emu_secs = wallSeconds();
      const uint64_t t1 = esp_timer_get_time();
      stats.wallUs += t1 - t0;
      if (nextTickUs > t1 + 1500)
        delay(1);
      else if (nextTickUs > t1)
        delayMicroseconds((uint32_t)(nextTickUs - t1));
    }
  }
  const uint32_t ms = millis();
  saveWhenQuiet(ms);
  chipKeepStep(ms);
  printStats(ms);
  // Ahead of the clock: rest. The ticks are 1 ms apart, so an awake toy is rarely 2 ms ahead; a sleeping one (cheap ticks, nothing to draw)
  // rests on every pass, at 80 MHz and on battery in light sleep, and the ticks it missed are run on waking. Called on every pass all the
  // same: the clock must go back to 240 MHz the moment the toy wakes.
  powerIdleStep(core->powered_off && !meetsBleBusy(), core->powered_off || nextTickUs > esp_timer_get_time() + 2000);  // (no sleep with the radio on)
}

// ---- serial commands that only make sense for the Meets ----------------------------------------------------------------

// The same small loop twice, once in internal RAM (IRAM, where the interpreter is) and once in flash: is code in IRAM slower? (2026-11-22)
static IRAM_ATTR __attribute__((noinline)) uint32_t loopInIram(const volatile uint32_t *p, int n) {
  uint32_t s = 0;
  for (int i = 0; i < n; i++)
    s += *p ^ (uint32_t)i;
  return s;
}
static __attribute__((noinline)) uint32_t loopInFlash(const volatile uint32_t *p, int n) {
  uint32_t s = 0;
  for (int i = 0; i < n; i++)
    s += *p ^ (uint32_t)i;
  return s;
}

// The chip's own performance counters (2026-11-22): what one emulated instruction costs in machine instructions, and where the cycles
// that are not instructions go. Runs the test loop at `at` (set up by speedTest) once per pair of counters.
struct PerfPair {
  const char *what;
  uint16_t sel0, mask0, sel1, mask1;
};
static void perfLoops(uint32_t at, int arm) {
  static const PerfPair pairs[] = {
      {"machine instructions / cycles", XTPERF_CNT_INSN, XTPERF_MASK_INSN_ALL, XTPERF_CNT_CYCLES, XTPERF_MASK_CYCLES},
      {"data stalls / instruction stalls", XTPERF_CNT_D_STALL, XTPERF_MASK_D_STALL_ALL, XTPERF_CNT_I_STALL, XTPERF_MASK_I_STALL_ALL},
      {"bubbles / exceptions", XTPERF_CNT_BUBBLES, XTPERF_MASK_BUBBLES_ALL, XTPERF_CNT_EXR, XTPERF_MASK_EXR_ALL},
      {"register-dependency holds / jump bubbles", XTPERF_CNT_BUBBLES, XTPERF_MASK_BUBBLES_R_HOLD_REG_DEP, XTPERF_CNT_BUBBLES, XTPERF_MASK_BUBBLES_CTI},
      {"taken branches / jumps (j, jx)", XTPERF_CNT_INSN, XTPERF_MASK_INSN_BRANCH_TAKEN, XTPERF_CNT_INSN, XTPERF_MASK_INSN_J | XTPERF_MASK_INSN_JX},
      {"loads (unit 1) / stores (unit 1)", XTPERF_CNT_D_LOAD_U1, 0x0001, XTPERF_CNT_D_STORE_U1, 0x0001},
      {"bank-conflict stalls / RAM busy stalls", XTPERF_CNT_D_STALL, XTPERF_MASK_D_STALL_BANK_CONFLICT, XTPERF_CNT_D_STALL, XTPERF_MASK_D_STALL_BUSY},
      {"window exceptions / calls", XTPERF_CNT_EXR, XTPERF_MASK_EXR_WINDOW, XTPERF_CNT_INSN, XTPERF_MASK_INSN_CALL | XTPERF_MASK_INSN_CALLX},
  };
  const int N = 100000;
  for (const PerfPair &p : pairs) {
    if (arm) {
      meets_wr32(core, at, 0xE2800001u);
      meets_wr32(core, at + 4, 0xEAFFFFFDu);
      core->cpsr = 0x400000D3u;
    } else {
      meets_wr32(core, at, 0xE7FD3001u);
      core->cpsr = 0x400000F3u;
    }
    core->r[15] = at;
    const esp_err_t e0 = xtensa_perfmon_init(0, p.sel0, p.mask0, 0, -1), e1 = xtensa_perfmon_init(1, p.sel1, p.mask1, 0, -1);
    xtensa_perfmon_reset(0);
    xtensa_perfmon_reset(1);
    xtensa_perfmon_start();
    meets_run(core, N);
    xtensa_perfmon_stop();
    Serial.printf("[perf] %s %s: %.1f / %.1f per emulated instruction%s\n", arm ? "ARM" : "Thumb", p.what, xtensa_perfmon_value(0) / (double)N,
                  xtensa_perfmon_value(1) / (double)N, e0 || e1 ? " (counter set-up failed)" : "");
  }
}

// Speed test: tight loops running from SRAM (Thumb, then ARM).
static void speedTest() {
  const uint8_t wasOff = core->powered_off;
  core->powered_off = 0;  // the toy may be asleep (meets_run runs nothing then): put back at the end
  // The test loop at an SRAM address no hook's slot uses: a hooked address goes through the hook checks on every pass, and the
  // first test (F8000100) did on the Thumb loop's second instruction.
  uint32_t at = 0xF8000100u;
  for (uint32_t k = 0; k < 32; k++) {
    const uint32_t t = 0xF8000100u + 8u * k;
    if (!core->hookmask[MEETS_HOOK_IX(t)] && !core->hookmask[MEETS_HOOK_IX(t + 2)] && !core->hookmask[MEETS_HOOK_IX(t + 4)]) {
      at = t;
      break;
    }
  }
  {
    int hooks = 0;
    for (unsigned i = 0; i < sizeof core->hookmask; i++)
      hooks += core->hookmask[i] != 0;
    Serial.printf("[meets] hook slots set: %d of %u; plain loops done at once: LCD clear %u, fill %u, delay %u, wait %u passes; test loop at %08lx\n", hooks,
                  (unsigned)sizeof core->hookmask, (unsigned)core->loop_passes[0], (unsigned)core->loop_passes[1], (unsigned)core->loop_passes[2],
                  (unsigned)core->loop_passes[3], (unsigned long)at);
  }
  {
    static volatile uint32_t word = 1;
    const uint32_t k0 = esp_cpu_get_cycle_count();
    uint32_t s = loopInIram(&word, 300000);
    const uint32_t k1 = esp_cpu_get_cycle_count();
    s += loopInFlash(&word, 300000);
    const uint32_t k2 = esp_cpu_get_cycle_count();
    Serial.printf("[meets] the same loop: in IRAM %.1f, in flash %.1f cycles/pass%s\n", (k1 - k0) / 300000.0, (k2 - k1) / 300000.0, s == 1 ? " " : "");
  }
  MeetsCore *copy = (MeetsCore *)heap_caps_malloc(sizeof(MeetsCore), MALLOC_CAP_SPIRAM);  // only during the test
  if (!copy) {
    core->powered_off = wasOff;
    return;
  }
  MeetsCore &saved = *copy;
  memcpy(&saved, core, sizeof saved);
  const uint32_t savedWords[2] = {meets_rd32(core, at), meets_rd32(core, at + 4)};
  for (int arm = 0; arm < 2; arm++) {
    if (arm) {
      meets_wr32(core, at, 0xE2800001u);
      meets_wr32(core, at + 4, 0xEAFFFFFDu);
      core->cpsr = 0x400000D3u;
    } else {
      meets_wr32(core, at, 0xE7FD3001u);
      core->cpsr = 0x400000F3u;
    }
    core->r[15] = at;
    core->r[0] = 0;
    core->hle = 0;
    core->idle_passes = 0;
    const uint64_t t0 = esp_timer_get_time();
    const uint32_t k0 = esp_cpu_get_cycle_count();
    meets_run(core, 300000);
    const uint32_t k1 = esp_cpu_get_cycle_count();
    const uint64_t dt = esp_timer_get_time() - t0;
    Serial.printf("[meets] %s loop from SRAM: %.3f us/instr (%.2f Minstr/s), %.0f cycles/instr\n", arm ? "ARM" : "Thumb", dt / 300000.0,
                  300000.0 / dt, (k1 - k0) / 300000.0);
  }
  perfLoops(at, 0);
  perfLoops(at, 1);
  // Where those cycles go (2026-11-22): the step functions alone on the same instruction (no run loop), and a plain loop for the clock.
  {
    const uint32_t k0 = esp_cpu_get_cycle_count();
    meets_bench_step(core, at, 0x3001u, 1, 300000);  // Thumb adds r0, #1
    const uint32_t k1 = esp_cpu_get_cycle_count();
    meets_bench_step(core, at, 0xE2800001u, 0, 300000);  // ARM add r0, r0, #1
    const uint32_t k2 = esp_cpu_get_cycle_count();
    volatile uint32_t spin = 0;
    for (int i = 0; i < 300000; i++)
      spin = spin + 1;
    const uint32_t k3 = esp_cpu_get_cycle_count();
    Serial.printf("[meets] step alone: Thumb %.0f, ARM %.0f cycles/instr; plain C loop %.1f cycles/pass; CPU %lu MHz\n", (k1 - k0) / 300000.0,
                  (k2 - k1) / 300000.0, (k3 - k2) / 300000.0, (unsigned long)getCpuFrequencyMhz());
  }
  // What a memory read costs (2026-11-22, the fast paths changed nothing, so the time is not in the decoding): the same word read 300,000
  // times from the game's SRAM (PSRAM), from a table in flash, and from internal RAM; then reads that walk 64 KB of PSRAM and of flash.
  {
    static const uint32_t flashTable[4096] = {1, 2, 3};  // const: placed in flash (read through the cache like the decoder's jump tables)
    uint32_t *internal = (uint32_t *)heap_caps_malloc(64, MALLOC_CAP_INTERNAL);
    const volatile uint32_t *where[3] = {(const volatile uint32_t *)(core->sram + 0x100), flashTable, internal};
    const char *names[3] = {"PSRAM", "flash", "internal"};
    uint32_t sum = 0;
    for (int w = 0; w < 3; w++) {
      if (!where[w])
        continue;
      const uint32_t k0 = esp_cpu_get_cycle_count();
      for (int i = 0; i < 300000; i++)
        sum += where[w][0];
      const uint32_t k1 = esp_cpu_get_cycle_count();
      Serial.printf("[meets] read the same word from %s: %.1f cycles\n", names[w], (k1 - k0) / 300000.0);
    }
    for (int w = 0; w < 2; w++) {  // a new 32-byte line each time, 64 KB round: as when the cache does not hold it
      const volatile uint8_t *base = w ? (const volatile uint8_t *)flashTable : (const volatile uint8_t *)core->sram;
      const uint32_t span = w ? sizeof flashTable : 65536u;
      const uint32_t k0 = esp_cpu_get_cycle_count();
      for (uint32_t i = 0; i < 30000; i++)
        sum += base[(i * 32u) % span];
      const uint32_t k1 = esp_cpu_get_cycle_count();
      Serial.printf("[meets] read a new line of %s each time: %.1f cycles\n", w ? "flash (16 KB)" : "PSRAM (64 KB)", (k1 - k0) / 30000.0);
    }
    heap_caps_free(internal);
    if (sum == 0x12345678u)
      Serial.println("");
  }
  meets_wr32(core, at, savedWords[0]);
  meets_wr32(core, at + 4, savedWords[1]);
  memcpy(core, &saved, sizeof saved);
  heap_caps_free(copy);
  core->hle = 1;
  core->idle_passes = 1;
  core->powered_off = wasOff;
}

bool meetsConsole(int command) {
  switch (command) {
    case 'M':
      speedTest();
      return true;
    case 'N':  // native functions: on, verify (the real code runs and is compared), off
      if (core->native_found) {
        core->native = core->native == 1 ? 2 : core->native == 2 ? 0 : 1;
        core->verify_ok = core->verify_bad = core->verify_ret = 0;
      }
      Serial.printf("[meets] native functions: %s\n", core->native == 1 ? "on" : core->native == 2 ? "verify" : "off");
      return true;
    case 'E':  // the save routines: on, verify (the real code runs and the flash is compared), off
      if (core->flash_found) {
        core->flash_mode = core->flash_mode == 1 ? 2 : core->flash_mode == 2 ? 0 : 1;
        core->flash_ok = core->flash_bad = core->fv_ret = 0;
      }
      Serial.printf("[meets] native saving: %s\n", core->flash_mode == 1 ? "on" : core->flash_mode == 2 ? "verify" : "off");
      return true;
    case 'S': {  // test: mark a page of the save area as changed (blank); it should be written back in about 2 s
      int outOfMemory = 0;
      uint8_t *page = meets_rom_wptr(core, 0x7FF000u, &outOfMemory);
      if (page) {
        memset(page, 0xFF, 4096);
        Serial.println("[meets] test: page 7ff000 marked changed (blank): it should be saved in about 2 s");
      }
      return true;
    }
    case 'D':  // registers, then SRAM F8001000-F8003000 (where the firmware copies its flash and SPI routines) as "[sram] addr hex"
      for (int i = 0; i < 16; i++)
        Serial.printf("r%d=%08x%s", i, (unsigned)core->r[i], i == 15 ? "\n" : " ");
      Serial.printf("cpsr=%08x\n", (unsigned)core->cpsr);
      for (uint32_t o = 0x1000; o < 0x3000; o += 32) {
        Serial.printf("[sram] %08x ", (unsigned)(0xF8000000u + o));
        for (int i = 0; i < 32; i++)
          Serial.printf("%02x", core->sram[o + i]);
        Serial.println();
      }
      return true;
    case 'G':  // dump the last 256 KB of the flash image (the save area): "[dump]#" then 4 x 64 KB raw
      Serial.print("[dump]#");
      for (int g = 124; g < 128; g++) {
        for (int o = 0; o < 65536; o += 64) {
          const uint8_t *paged = meets_rom_page(core, ((uint32_t)g << MEETS_GRAN_SHIFT) + (uint32_t)o);
          const uint8_t *q = core->rom[g] ? core->rom[g] + o : paged ? paged + (o & 4095) : rom_ff_page;
          while (Serial.availableForWrite() < 64)
            delay(1);
          Serial.write(q, 64);
        }
      }
      return true;
    default:
      return false;
  }
}
#endif  /* TAMA_HAS_MEETS */
