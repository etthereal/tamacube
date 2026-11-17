#include "meets.h"

#include <esp_heap_caps.h>

#include "../meets/meets_core.h"
#include "audio.h"
#include "battery_meter.h"
#include "buttons.h"
#include "core_exports.h"
#include "display.h"
#include "game.h"
#include "menus.h"
#include "romcard.h"

// The firmware's sound tick (ch2) runs every 8.75 ms on the real toy but is expired every 8 ticks here; a note it holds
// for 4 of them is 35 ms (measured from a video of the unit), so notes are replayed 8.75/8 longer. The notes of one
// burst keep their spacing, and a new burst never overlaps the previous one.
constexpr double SOUND_STRETCH = 1.094;
constexpr uint32_t INSTRUCTIONS_PER_MS = 22000;  // what the real CPU runs per ms (from the real unit's redraw times)
constexpr uint32_t TICK_COUNTER_ADDRESS = 0xF8013200u;
constexpr int KEY_HOLD_TICKS = 45;  // a tap is held at least this many ticks: the firmware's press event needs about 40
constexpr uint32_t TICK_US = 1000;
constexpr uint64_t RESYNC_LAG_US = 300000;  // far behind (a menu, a long SD write): drop the lag instead of racing it
constexpr uint64_t SLICE_US = 8000;
constexpr uint32_t SAVE_QUIET_MS = 2000;  // saves are written once the game has been quiet this long
constexpr uint32_t STATS_INTERVAL_MS = 5000;
constexpr double SOUND_LATE_SECONDS = 0.03;   // the audio task plays 40 ms behind the clock: an event older than this has been missed
constexpr double SOUND_AHEAD_SECONDS = 0.04;  // a burst starts this far ahead: after a key press the game's redraw holds its ticks back for about 70 ms, and a
                                              // note's end arriving after its time left the note sounding, a drone under the select chime
constexpr uint32_t NEW_BURST_TICKS = 240;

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

static void onFlush(MeetsCore *c, void *) {
  if (!c->fw)
    return;
  const uint32_t pointer = meets_rd32(c, c->fw->fbptr);  // the firmware's pointer to its picture buffer (128 x 128 RGB565)
  if (pointer < 0xF8000000u || pointer > 0xF8038000u)
    return;
  const uint16_t *frame = (const uint16_t *)(c->sram + (pointer - 0xF8000000u));
  for (int y = 0; y < 128; y++)
    memcpy(&E->lcd.gram[y][0], frame + y * 128, 256);
}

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
static void onTone(MeetsCore *c, void *, int on, double hz, uint32_t ticks) {
  static uint32_t lastTick = 0, burstBase = 0;
  static double burstOutput = 0, lastOutput = 0;

  if (audioToneLogging) {
    Serial.printf("[meets-tone] %s %.1f Hz len %u ticks (tick %d)\n",
                  on == 2 ? "chg"
                  : on    ? "ON "
                          : "off",
                  hz, (unsigned)ticks, c->tick_n);
  }
  const uint32_t tick = (uint32_t)c->tick_n;
  const double now = wallSeconds(), start = now + SOUND_AHEAD_SECONDS;
  if (on == 1 && (lastTick == 0 || tick - lastTick > NEW_BURST_TICKS)) {  // a new burst starts now, after the previous one
    burstBase = tick;
    burstOutput = start > lastOutput + 0.002 ? start : lastOutput + 0.002;
  }
  double t = burstOutput + (tick - burstBase) * SOUND_STRETCH / 1000.0;
  if (t < now - SOUND_LATE_SECONDS) {  // the game was held up (a menu, a long SD write): carry on from now
    burstBase = tick;
    burstOutput = start;
    t = start;
  }
  if (t < lastOutput)
    t = lastOutput;
  pushToneEvent(t, (float)hz, on ? 1 : 0);
  lastTick = tick;
  lastOutput = t;
}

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
  for (int g = 0; g < MEETS_NGRAN; g++)
    core->rom[g] = E->ovl[g];  // the loaded granules (erased ones share the 0xFF page)
  core->ch2_div = 8;
  core->ipt = INSTRUCTIONS_PER_MS;
  core->hle = 1;
  core->idle_passes = 1;
  core->on_flush = onFlush;
  core->on_tone = onTone;
  meets_reset(core);
  if (!core->fw_supported) {  // another firmware build: the shortcuts are off, and nothing will display right
    Serial.println("[meets] this Meets firmware build is not one of the known versions (see core/meets_fw.c): hold C for the menu to pick another game");
    displayMessage("This Meets firmware version", "is not known to the emulator.");
    delay(4000);
  }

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

bool meetsPersistStep() {
  if (!romIsOpen())
    return false;
  for (int g = 0; g < MEETS_NGRAN; g++) {
    if (!core->rom[g] || !core->rom_dirty[g])
      continue;
    const int page = __builtin_ctz(core->rom_dirty[g]);
    romWritePage(((size_t)g << MEETS_GRAN_SHIFT) + (size_t)page * 4096, core->rom[g] + (size_t)page * 4096);
    core->rom_dirty[g] &= (uint16_t)~(1u << page);
    return true;
  }
  return false;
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
constexpr uint32_t TICK_WORK_US = 600;           // of each millisecond: the screen and the rest of the loop need the others
constexpr uint32_t MIN_TICK_INSTRUCTIONS = 1000;  // the interrupt handler takes about 460: it must always finish, or the next tick is lost
constexpr uint64_t BEHIND_US = 2000;             // this late: only the interrupt handler until it has caught up
constexpr uint32_t ARM_MODE_IRQ = 0x12;
constexpr int IRQ_FINISH_STEPS = 3000;

// Runs the ticks that are due, one millisecond of the toy each.
static void runDueTicks(uint64_t *nextTickUs) {
  static float usPerInstruction = 0.6f;
  static uint32_t keyHeldUntil[3] = {0, 0, 0};
  const uint64_t sliceEnd = esp_timer_get_time() + SLICE_US;
  uint64_t t;
  while ((t = esp_timer_get_time()) >= *nextTickUs && t < sliceEnd) {
    const uint8_t keys = buttonsForGame();
    for (int i = 0; i < 3; i++) {
      if (keys & (1 << i))
        keyHeldUntil[i] = (uint32_t)core->tick_n + KEY_HOLD_TICKS;
    }
    uint8_t pins = 0;
    for (int i = 0; i < 3; i++) {
      if ((uint32_t)core->tick_n < keyHeldUntil[i])
        pins |= (uint8_t)(0x20 << i);
    }
    core->keys = pins;

    const uint64_t r0 = esp_timer_get_time();
    // The toy's CPU is slow: what the native renderer drew instantly is paid for in ticks first.
    const uint32_t budget = meets_budget(core);
    uint64_t executed = 0;
    if (budget < 200) {
      meets_tick_busy(core);
    } else {
      const uint32_t fits = t > *nextTickUs + BEHIND_US ? MIN_TICK_INSTRUCTIONS
                                                        : max(MIN_TICK_INSTRUCTIONS, (uint32_t)(TICK_WORK_US / usPerInstruction));
      const uint32_t allowed = min(budget, fits);
      executed = meets_run(core, allowed);
      if (executed >= allowed) {
        noteHotSpot(core->r[15]);
        stats.fullTicks++;
      }
      // The instructions ran out inside the interrupt handler: it finishes first, or the next tick would find interrupts masked and be lost.
      for (int k = 0; k < IRQ_FINISH_STEPS && (core->cpsr & 0x1F) == ARM_MODE_IRQ; k++) {
        core->stop = 0;
        meets_run(core, 1);
      }
      meets_tick(core);
      usPerInstruction += ((float)(esp_timer_get_time() - r0) / max<uint64_t>(executed, 1) - usPerInstruction) * 0.05f;
    }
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
    meetsPersistStep();
  }
}

static void printStats(uint32_t ms) {
  static uint32_t lastMs = 0;
  if (ms - lastMs <= STATS_INTERVAL_MS)
    return;
  Serial.printf(
      "[meets] %.0f ticks/s, %.2f Minstr/s, cpu %.0f%%, run %.2f us/instr (%.0f us/tick), pc=%08x cpsr=%08x tick var "
      "%u\n",
      stats.ticks / 5.0, stats.instructions / 5e6, 100.0 * stats.wallUs / 5e6,
      stats.instructions ? (double)stats.runUs / stats.instructions : 0.0,
      stats.runs ? (double)stats.runUs / stats.runs : 0.0, (unsigned)core->r[15], (unsigned)core->cpsr,
      (unsigned)meets_rd32(core, TICK_COUNTER_ADDRESS));
  static uint32_t lostSeen = 0;
  Serial.printf("[meets] ticks out of instructions %u, lost ticks +%u, owed %u", (unsigned)stats.fullTicks,
                (unsigned)(core->lost_ticks[0] + core->lost_ticks[1] - lostSeen), (unsigned)core->debt);
  lostSeen = core->lost_ticks[0] + core->lost_ticks[1];
  Serial.printf(", native %d calls %u %u %u waits %u", core->native, (unsigned)core->native_calls[0], (unsigned)core->native_calls[1], (unsigned)core->native_calls[2], (unsigned)core->wait_stops);
  core->wait_stops = 0;
  Serial.printf(" flash %d calls %u %u bytes %u ok %u bad %u", core->flash_mode, (unsigned)core->flash_calls[0], (unsigned)core->flash_calls[1], (unsigned)core->flash_bytes, (unsigned)core->flash_ok, (unsigned)core->flash_bad);
  memset(core->flash_calls, 0, sizeof core->flash_calls);
  core->flash_bytes = 0;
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
  if (now - lastRenderUs > 33000) {
    lastRenderUs = now;
    renderLcd(false);
  }
  const uint32_t ms = millis();
  saveWhenQuiet(ms);
  printStats(ms);
  if (nextTickUs > esp_timer_get_time() + 2000)
    delay(1);  // ahead of the clock: let the other tasks (and the CPU) rest
}

// ---- serial commands that only make sense for the Meets ----------------------------------------------------------------

// Speed test: tight loops running from SRAM (Thumb, then ARM).
static void speedTest() {
  static MeetsCore saved;
  memcpy(&saved, core, sizeof saved);
  const uint32_t savedWords[2] = {meets_rd32(core, 0xF8000100u), meets_rd32(core, 0xF8000104u)};
  for (int arm = 0; arm < 2; arm++) {
    if (arm) {
      meets_wr32(core, 0xF8000100u, 0xE2800001u);
      meets_wr32(core, 0xF8000104u, 0xEAFFFFFDu);
      core->cpsr = 0x400000D3u;
    } else {
      meets_wr32(core, 0xF8000100u, 0xE7FD3001u);
      core->cpsr = 0x400000F3u;
    }
    core->r[15] = 0xF8000100u;
    core->r[0] = 0;
    core->hle = 0;
    core->idle_passes = 0;
    const uint64_t t0 = esp_timer_get_time();
    meets_run(core, 300000);
    const uint64_t dt = esp_timer_get_time() - t0;
    Serial.printf("[meets] %s loop from SRAM: %.3f us/instr (%.2f Minstr/s)\n", arm ? "ARM" : "Thumb", dt / 300000.0,
                  300000.0 / dt);
  }
  meets_wr32(core, 0xF8000100u, savedWords[0]);
  meets_wr32(core, 0xF8000104u, savedWords[1]);
  memcpy(core, &saved, sizeof saved);
  core->hle = 1;
  core->idle_passes = 1;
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
    case 'G':  // dump the last 256 KB of the flash image (the save area): "[dump]#" then 4 x 64 KB raw
      Serial.print("[dump]#");
      for (int g = 124; g < 128; g++) {
        const uint8_t *q = core->rom[g];
        for (int o = 0; o < 65536; o += 64) {
          while (Serial.availableForWrite() < 64)
            delay(1);
          Serial.write(q + o, 64);
        }
      }
      return true;
    default:
      return false;
  }
}
