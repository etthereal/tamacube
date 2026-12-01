// Tamagotchi Smart on the Waveshare ESP32-S3-Touch-AMOLED-2.16.
//
// The GeneralPlus u'nSP firmware dump (/smart.bin on the microSD card or packed in flash, 16 MB) runs on a u'nSP emulator (src/core): an
// ahead-of-time translated version of the firmware's hot code plus a fast interpreter for the rest, with the ROM read
// through a page cache (src/app/romcache). The four quarters of the picture are the Smart's four touch zones; keys A and B are its
// bottom-left and bottom-right zones, C its one button. Hold C alone for 2 s: menu (resume / volume / switch to the Tamagotchi app /
// power off), as in the Tamagotchi app. When the game sleeps so does the board (src/app/power). Serial: see src/app/console.h.
#include <Arduino.h>
#include <Preferences.h>
#include <TamaBoard.h>
#include <esp_attr.h>
#include <soc/assist_debug_reg.h>
#include <soc/system_reg.h>

#include "hal/usb_serial_jtag_ll.h"

#include "src/app/console.h"
#include "src/app/input.h"
#include "src/app/menu.h"
#include "src/app/pacer.h"
#include "src/app/power.h"
#include "src/app/profiler.h"
#include "src/app/resume.h"
#include "src/app/romcache.h"
#include "src/app/screen.h"
#include "src/app/sound.h"
#include "src/core/smart_if.h"

SET_LOOP_TASK_STACK_SIZE(8 * 1024);  // about 2.6 KB is used; internal RAM is what limits how much of the game is translated

Preferences prefs;  // NVS namespace "tama" (shared with the Tamagotchi app): touch calibration, the clock chip's time

constexpr double CHIP_HZ = 240e6;  // the chip's clock in the emulator's cycle costs: the firmware's 1 ms delay loop and the toy's 0.47 s dark gap
                                   // between menus both say about 180-260 MHz; at 48 its 1,000,000-count pause lasted 1.5 s (the timers are set in real time)
constexpr uint32_t SMART_FLASH_WORDS = 0x800000;
constexpr uint32_t SAVE_QUIET_MS = 3000, SAVE_MIN_GAP_MS = 1000;
constexpr uint32_t CLOCK_SAVE_INTERVAL_MS = 30000;
constexpr uint64_t STATS_INTERVAL_US = 5000000;

static RomStatus romStatus = RomStatus::NoCard;
// What the board knows of earlier runs, for serial 'S' and the boot report. In PSRAM: internal RAM is full (the translated code).
constexpr size_t LAST_RUN_BYTES = 120, LAST_HANG_BYTES = 200, LAST_CHIP_RESTART_BYTES = 160;
char *powerLastRun, *powerLastHang, *powerLastChipRestart;

static char *psramText(size_t bytes, const char *text) {
  char *p = (char *)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
  if (p)
    strlcpy(p, text, bytes);
  return p;
}

// What the board was doing, every 30 s: after an unexpected power-off this is the last anyone knows of it.
struct PowerRecord {
  uint32_t uptimeS;
  uint16_t millivolts, gameState;
  int8_t percent;
  uint8_t usb;
  uint32_t asleepS, napS;
};

static void recallPowerRecord() {
  PowerRecord r;
  if (powerLastRun && prefs.getBytes("smpwr", &r, sizeof r) == sizeof r)
    snprintf(powerLastRun, LAST_RUN_BYTES, "up %u s (game asleep %u, napping %u), battery %d%% %u mV, usb %u, game state %04x", (unsigned)r.uptimeS, (unsigned)r.asleepS, (unsigned)r.napS, r.percent, r.millivolts, r.usb, r.gameState);
}

static void savePowerRecord(uint32_t ms) {
  const BatteryStatus b = pmuReadBattery();
  const PowerRecord r = {ms / 1000, b.millivolts, (uint16_t)(sm_peek(0x494) & 0xffff), b.percent, b.vbus, powerAsleepSeconds(), powerNapSeconds()};
  prefs.putBytes("smpwr", &r, sizeof r);
}
static volatile bool saveRequested = false, saving = false;

// The game runs in the loop task. If that stops for this long the board restarts rather than sit there frozen with the screen on,
// and the next run reports where the task was stuck (this record survives a restart, not a power-off).
constexpr uint32_t LOOP_STUCK_MS = 30000;
constexpr uint32_t HANG_MAGIC = 0x48414e47;
constexpr int HANG_SAMPLES = 8;
struct HangRecord {
  uint32_t magic, uptimeS, framesMoving, pc[HANG_SAMPLES];
};
RTC_NOINIT_ATTR static HangRecord hang;
static volatile uint32_t loopBeatMs = 0;

static void restartIfLoopStuck() {
  static uint32_t lastFrames = 0, framesSeenMs = 0;
  const uint32_t ms = millis(), frames = screenStats().frames;
  if (frames != lastFrames) {
    lastFrames = frames;
    framesSeenMs = ms;
  }
  if (!loopBeatMs || screenMenuOpen() || consoleBusy() || (int32_t)(ms - loopBeatMs) < (int32_t)LOOP_STUCK_MS)  // signed: the loop may have beaten since ms was read
    return;
  REG_SET_BIT(SYSTEM_CPU_PERI_CLK_EN_REG, SYSTEM_CLK_EN_ASSIST_DEBUG);  // the chip's debug block can read the other core's program counter
  REG_CLR_BIT(SYSTEM_CPU_PERI_RST_EN_REG, SYSTEM_RST_EN_ASSIST_DEBUG);
  REG_WRITE(ASSIST_DEBUG_CORE_1_RCD_PDEBUGENABLE_REG, ASSIST_DEBUG_CORE_1_RCD_PDEBUGENABLE);
  REG_WRITE(ASSIST_DEBUG_CORE_1_RCD_RECORDING_REG, ASSIST_DEBUG_CORE_1_RCD_RECORDING);
  for (int i = 0; i < HANG_SAMPLES; i++) {
    delay(3);
    hang.pc[i] = REG_READ(ASSIST_DEBUG_CORE_1_RCD_PDEBUGPC_REG);
  }
  hang.uptimeS = ms / 1000;
  hang.framesMoving = ms - framesSeenMs < 1000;
  hang.magic = HANG_MAGIC;
  esp_restart();
}

// Kept in NVS from the next boot on: USB may not be connected when it happens.
static void recallHang() {
  if (hang.magic == HANG_MAGIC)
    prefs.putBytes("smhang2", &hang, sizeof hang);
  hang.magic = 0;
  HangRecord h;
  if (!powerLastHang || prefs.getBytes("smhang2", &h, sizeof h) != sizeof h)
    return;
  int used = snprintf(powerLastHang, LAST_HANG_BYTES, "restarted itself after %u s; picture task %u; core 1 at", (unsigned)h.uptimeS, (unsigned)h.framesMoving);
  for (int i = 0; i < HANG_SAMPLES; i++)
    used += snprintf(powerLastHang + used, LAST_HANG_BYTES - used, " %08x", (unsigned)h.pc[i]);
}

// The game restarting its own chip looks like the board switching off and the game starting again. Each one is printed, and
// the last is kept in NVS (shown by serial 'S' and at boot): USB may not be connected when it happens.
struct ChipRestartRecord {
  uint32_t uptimeS, count, why[6];
};

static void recallChipRestart() {
  ChipRestartRecord r;
  if (powerLastChipRestart && prefs.getBytes("smchip", &r, sizeof r) == sizeof r)
    snprintf(powerLastChipRestart, LAST_CHIP_RESTART_BYTES,
             "after %u s up (restart %u of that run); sp %04x, stack %04x %04x %04x %04x, game state %04x", (unsigned)r.uptimeS,
             (unsigned)r.count, (unsigned)r.why[0], (unsigned)r.why[1], (unsigned)r.why[2], (unsigned)r.why[3], (unsigned)r.why[4],
             (unsigned)r.why[5]);
}

static void noteChipRestart() {
  static uint32_t seen = 0;
  ChipRestartRecord r;
  r.count = sm_chip_restarts(r.why);
  if (r.count == seen)
    return;
  seen = r.count;
  r.uptimeS = millis() / 1000;
  Serial.printf("[smart] the game restarted its chip (%u this run); sp %04x, stack %04x %04x %04x %04x, game state %04x\n",
                (unsigned)r.count, (unsigned)r.why[0], (unsigned)r.why[1], (unsigned)r.why[2], (unsigned)r.why[3], (unsigned)r.why[4],
                (unsigned)r.why[5]);
  prefs.putBytes("smchip", &r, sizeof r);
}

// Saving the game's changed flash pages to the card takes tens of milliseconds: do it on core 0 so the emulation never waits.
static void saveTask(void *) {
  for (;;) {
    if (saveRequested) {
      saving = true;
      saveRequested = false;
      romCacheSaveAll();
      saving = false;
    }
    restartIfLoopStuck();
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

extern "C" void *sm_alloc(size_t n) {
  return heap_caps_calloc(1, n, MALLOC_CAP_SPIRAM);
}

static void clocksRestore();  // below


// Diagnostics: internal RAM after each start-up step, to see what takes it (diagnostics only, frees nothing).
static uint32_t memBefore;
static void memMark(const char *step) {
  const uint32_t now = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  Serial.printf("[mem] %-14s took %6d, internal free %u\n", step, (int)(memBefore - now), (unsigned)now);
  memBefore = now;
}

// A stop screen (no card, no /smart.bin, a card that stopped answering) used to have no way out: the keys were not read any more, and
// after a power cycle the board starts this app again (found reading the code, 23 November). Holding C alone, as for the menu, now
// opens the Tamagotchi app's game list, the one "Game selection" shows. Nothing is saved on the way (switchToTamagotchiApp(false)): no
// game is running, its clocks may never have been loaded, and the card may be why it stopped.
bool smartGameRunning() {
  return romStatus == RomStatus::Ready && !romCacheFailed();
}
static void stoppedHint() {
  gfx->setTextSize(2);
  gfx->setCursor(20, 260);
  gfx->print("Hold C: game list");
}
static void stoppedCheckLeave() {
  static uint32_t heldSince = 0;
  const RawKeys keys = inputKeys();
  if (!keys.c || keys.a || keys.b) {
    heldSince = 0;
    return;
  }
  if (!heldSince) {
    heldSince = millis() | 1;
    return;
  }
  if (millis() - heldSince <= INPUT_MENU_HOLD_MS)
    return;
  heldSince = 0;
  switchToTamagotchiApp(false);  // does not return unless that app is missing
  stoppedHint();
}

void setup() {
  const uint32_t memAtStart = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  // The chip's one USB PHY belongs to the serial / JTAG port: "Load files via USB" lends it to the Tamagotchi app's USB drive, and whose
  // it is survives a restart of the program. That app gives it back before it restarts into this one; this is for a restart that did
  // not come that way (a crash while the drive ran). Harmless when it is already there.
  usb_serial_jtag_ll_phy_enable_external(false);
  Serial.setRxBufferSize(4096);
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);
  delay(300);
  Serial.println("[smart] boot");
  Serial.printf("[mem] at start: internal free %u\n", (unsigned)memAtStart);
  memBefore = memAtStart;
  memMark("serial");

  if (!screenBegin())
    Serial.println("[smart] no memory for the display buffers");
  boardLoadingShow(gfx, "Smart");  // TamaBoard's loading screen until the game runs (the switch to here was black for seconds)
  boardLoadingProgress(gfx, 20);
  memMark("screen");
  boardBegin();
  memMark("board");
  prefs.begin("tama", false);
  inputBegin();
  menuBegin();
  memMark("prefs+input");
  powerLastRun = psramText(LAST_RUN_BYTES, "no record");
  powerLastHang = psramText(LAST_HANG_BYTES, "none");
  powerLastChipRestart = psramText(LAST_CHIP_RESTART_BYTES, "none");
  recallPowerRecord();
  recallHang();
  recallChipRestart();
  consolePrintPower();
  const bool touchOk = touchBegin();
  Serial.printf("[smart] touch %s\n", touchOk ? "ok" : "missing");
  memMark("touch");

  boardLoadingProgress(gfx, 35);
  romStatus = romCacheBegin();
  memMark("card+cache");
  if (romStatus != RomStatus::NoCard && romStatus != RomStatus::FileMissing) {
    boardLoadingProgress(gfx, 70);
  } else {
    boardLoadingForget();  // the loading screen off for the message
    gfx->fillScreen(RGB565_BLACK);
    screenMessage(romStatus == RomStatus::NoCard ? "No microSD card" : "/smart.bin missing");
    stoppedHint();
    return;
  }
  sm_set_flash_words(SMART_FLASH_WORDS);
  sm_boot(CHIP_HZ);
  memMark("emulator");
  resumeLoad();  // back from the Tamagotchi app or a power off: the game goes on where it was
  sm_set_audio_rate(SOUND_RATE);
  double clock = prefs.getDouble("smclk", 0.0);  // the clock chip keeps its time across restarts (not the time spent off)
  if (!prefs.getBool("smclk2", false)) {
    // Saved before the clock chip's rate was fixed (2026-11-09): the core then counted half as many seconds for the same reading. Doubled
    // once, the game reads the same time as before, now going at the right speed.
    clock *= 2;
    prefs.putDouble("smclk", clock);
    prefs.putBool("smclk2", true);
  }
  if (clock > 0)
    sm_chip_set_counter(clock);
  clocksRestore();


  soundBegin();
  memMark("sound");
  boardLoadingForget();  // the loading screen off: from here the renderer owns the panel
  gfx->fillScreen(RGB565_BLACK);
  screenStartTask();
  memMark("screen task");
  romCacheSetRendererTask(screenTask());
  xTaskCreatePinnedToCore(saveTask, "save", 6144, NULL, 1, NULL, 0);
  memMark("save task");
  Serial.printf("[smart] running; internal free %u, PSRAM free %u\n",
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

// Holding C alone for 2 s opens the menu, as in the Tamagotchi app (firmware/tama/src/app/menus.cpp, menuCheckHold); the
// Smart's game does not see the keys while it is open.
static void checkMenuHold() {
  static uint32_t heldSince = 0;
  static bool waitRelease = false;  // the menu closed while C was held (a held C closes it): holding on must not reopen it
  const RawKeys keys = inputKeys();
  if (waitRelease && !keys.c)
    waitRelease = false;
  if (waitRelease || screenMenuOpen() || !keys.c || keys.a || keys.b) {
    heldSince = 0;
    return;
  }
  if (!heldSince)
    heldSince = millis();
  else if (millis() - heldSince > INPUT_MENU_HOLD_MS) {
    heldSince = 0;
    menuRun();
    waitRelease = true;
  }
}

// The game's two clocks go on across restarts (not counting the time the board spends off or in the other app): the clock chip's
// counter, and the I2C real-time clock the game takes its date from, with its registers (a real one keeps them on its battery).
void clocksSave() {
  uint16_t chipRegs[256];
  sm_chip_regs(chipRegs);
  prefs.putBytes("smchipr", chipRegs, sizeof chipRegs);  // its registers: the game sets the default date unless its marker is there
  prefs.putDouble("smclk", sm_chip_counter());
  prefs.putDouble("smrtc", sm_rtc_counter());
  uint8_t regs[256];
  sm_rtc_regs(regs);
  prefs.putBytes("smrtcr", regs, sizeof regs);
}

static void clocksRestore() {
  uint16_t chipRegs[256];
  if (prefs.getBytes("smchipr", chipRegs, sizeof chipRegs) == sizeof chipRegs)
    sm_chip_set_regs(chipRegs);
  const double date = prefs.getDouble("smrtc", -1.0);
  uint8_t regs[256];
  if (date < 0 || prefs.getBytes("smrtcr", regs, sizeof regs) != sizeof regs)
    return;  // never saved (the firmware before this): the game sets it as before
  sm_rtc_set_regs(regs);
  sm_rtc_set_counter(date);
}

// Changed pages are saved once the game has been quiet for a few seconds; the clock chip's time every 30 s.
static void saveWhenDue(uint32_t ms) {
  static uint32_t lastSave = 0, lastClock = 0, dirtySince = 0;
  if (ms - lastClock > CLOCK_SAVE_INTERVAL_MS) {
    lastClock = ms;
    clocksSave();
    savePowerRecord(ms);
  }
  if (!romCacheDirty()) {
    dirtySince = 0;
    return;
  }
  if (!dirtySince)
    dirtySince = ms;
  else if (ms - dirtySince > SAVE_QUIET_MS && ms - lastSave > SAVE_MIN_GAP_MS) {
    saveRequested = true;
    lastSave = ms;
  }
}

static void printStats(uint64_t nowUs) {
  static uint64_t statWallUs = 0, statCycles = 0, statInstr = 0, trCalls = 0;
  static uint32_t statLoads = 0, statLoadMs = 0;
  if (!statWallUs)
    statWallUs = nowUs;
  if (nowUs - statWallUs < STATS_INTERVAL_US)
    return;
  const double wall = (nowUs - statWallUs) / 1e6, emu = (sm_cycles() - statCycles) / CHIP_HZ,
               instr = (double)(sm_instr() - statInstr);
  const RomCacheStats cache = romCacheStats();
  const ScreenStats screen = screenStats();
  Serial.printf(
      "[smart] speed factor %.2f; emu %.2f s per wall %.2f s = %.2fx real time  %.2f Minstr/s  state %04x  pages %d "
      "loads +%u (%u ms) frames %u drawn %u (picture %u us, render %u us)\n",
      pacerSpeedFactor(), emu, wall, emu / wall, instr / wall / 1e6, sm_peek(0x494) & 0xffff, cache.pages,
      (unsigned)(cache.loads - statLoads), (unsigned)(cache.loadMs - statLoadMs), (unsigned)screen.frames,
      (unsigned)screen.drawn, (unsigned)screen.pictureUs, (unsigned)screen.renderUs);
  uint64_t translated[5], idle[2];
  sm_idle_stats(idle);
  const int entries = sm_tr_info(translated);
  uint32_t profile[3];
  sm_prof(profile);
  Serial.printf(
      "[smart] input %02x; idle skips %u (%u Mcyc); tr entries %d calls +%u; board cycles run %u events %u spu %u (per "
      "5 s, x1000)\n",
      inputMask(), (unsigned)idle[0], (unsigned)(idle[1] / 1000000), entries, (unsigned)(translated[0] - trCalls),
      profile[0] / 1000, profile[1] / 1000, profile[2] / 1000);
  Serial.printf("[smart] internal free %u, largest block %u\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
  trCalls = translated[0];
  statWallUs = nowUs;
  statCycles = sm_cycles();
  statInstr = sm_instr();
  statLoads = cache.loads;
  statLoadMs = cache.loadMs;
}

void loop() {
  if (romStatus != RomStatus::Ready) {
    while (Serial.available())
      consoleHandleLine(false);
    stoppedCheckLeave();
    delay(10);
    return;
  }
  if (romCacheFailed()) {  // stopped, not running pages that could not be read; saved pages on the card stay as they were
    static bool shown = false;
    if (!shown) {
      shown = true;
      screenSetMenuOpen(true);  // the renderer stops drawing over the message
      delay(60);
      screenMessage("SD card error: restart");
      stoppedHint();
    }
    while (Serial.available())
      consoleHandleLine(false);
    stoppedCheckLeave();
    delay(50);
    return;
  }
  loopBeatMs = millis();
  sm_input(screenMenuOpen() ? 0 : inputMask());
  checkMenuHold();
  pacerStep(screenMenuOpen());
  noteChipRestart();
  powerStep(saving || saveRequested);
  saveWhenDue(millis());
  printStats(esp_timer_get_time());
  profilerPoll();
  consoleTracePoll();
  soundCapturePoll();
  while (Serial.available())
    consoleHandleLine(true);
}
