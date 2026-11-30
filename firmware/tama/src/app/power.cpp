#include "power.h"

#include <SD.h>
#include <TamaBoard.h>
#include <esp_sleep.h>

#include "app.h"
#include "audio.h"
#include "battery_meter.h"
#include "bezel.h"
#include "buttons.h"
#include "console.h"
#include "display.h"
#include "emulation.h"
#include "game.h"
#include "lifecycle.h"
#include "link.h"
#include "shake.h"

constexpr uint32_t SLOW_CPU_MHZ = 80, FAST_CPU_MHZ = 240;
constexpr double GO_SLOW_BELOW_LOAD = 0.20, GO_FAST_ABOVE_LOAD = 0.55;  // busy fraction of the last second
constexpr double SLEEP_LOAD_FAST = 0.15, SLEEP_LOAD_SLOW = 0.45;        // "low load" for sleeping, at 240 / 80 MHz
constexpr double FAST_WHEN_BEHIND_S = 0.03;       // at the slow clock, this far behind real time: full speed straight away
constexpr uint32_t KEY_KEEPS_FAST_MS = 4000;      // a key press this recent keeps (or puts) the CPU at full speed
constexpr uint32_t LOW_LOAD_BEFORE_SLEEP_MS = 2000;
constexpr uint32_t NO_SLEEP_AFTER_BOOT_MS = 10000;
constexpr uint32_t NO_SLEEP_AFTER_SERIAL_MS = 3000;
constexpr uint32_t BATTERY_CHECK_MS = 2000;
constexpr uint32_t LIGHT_SLEEP_US = 50000;
constexpr uint32_t FORCED_SLEEP_MS = 40000;
constexpr uint64_t WINDOW_US = 1000000;
constexpr uint64_t REPORT_US = 5000000;
constexpr uint32_t LOG_SAVE_INTERVAL_MS = 600000;  // the on-battery totals (serial u) to NVS: every 10 minutes (was 55 s: a flash write a minute for a report)
constexpr uint32_t DIM_AFTER_MS = 60000;  // on battery, a lit screen nobody has pressed a key for goes dim
constexpr int DIM_PERCENT = 35, DIM_FLOOR = 20;  // of the chosen brightness (never below this panel level, 0-255)
constexpr uint32_t BATTERY_LOG_MS = 600000;      // one battery reading every 10 minutes while on battery
constexpr int BATTERY_LOG_ENTRIES = 144;         // the last 24 hours of them

// Totals while on battery, kept in NVS ("pwrlog").
struct PowerLog {
  uint32_t battSecs, sleeps, sleepMs, napMs, maxLagMs;
};
static PowerLog powerLog;
static uint32_t forceSleepUntilMs = 0;
static uint64_t lightSleepTotalUs = 0;  // all light sleep since boot, for the power test log

// The battery level every BATTERY_LOG_MS while on battery, as a ring (NVS "pwrbat"): how fast it really drains.
struct BatteryHistory {
  uint16_t next, total;
  uint8_t percent[BATTERY_LOG_ENTRIES];
};

void powerAllowSleepOnUsb() {
  forceSleepUntilMs = millis() + FORCED_SLEEP_MS;
  Serial.println("[pwr] light sleep allowed for 40 s even on USB (the USB port may drop while it naps)");
}

static void batteryLogAdd(int percent) {
  BatteryHistory h = {};
  prefs.getBytes("pwrbat", &h, sizeof h);
  if (h.next >= BATTERY_LOG_ENTRIES)
    h.next = 0;
  h.percent[h.next] = (uint8_t)constrain(percent, 0, 100);
  h.next = (h.next + 1) % BATTERY_LOG_ENTRIES;
  if (h.total < BATTERY_LOG_ENTRIES)
    h.total++;
  prefs.putBytes("pwrbat", &h, sizeof h);
}

static void printBatteryHistory() {
  BatteryHistory h = {};
  prefs.getBytes("pwrbat", &h, sizeof h);
  if (h.total == 0 || h.next >= BATTERY_LOG_ENTRIES) {
    Serial.println("[pwrlog] no battery readings yet (one is kept every 10 minutes while on battery)");
    return;
  }
  Serial.printf("[pwrlog] battery %% every 10 min on battery, oldest first (%u readings):", (unsigned)h.total);
  int drops = 0, intervals = 0, previous = -1;
  for (int i = 0; i < h.total; i++) {
    const int p = h.percent[(h.next + BATTERY_LOG_ENTRIES - h.total + i) % BATTERY_LOG_ENTRIES];
    Serial.printf(" %d", p);
    if (previous >= 0 && p <= previous) {  // a rise means it was charged in between: not part of the drain
      drops += previous - p;
      intervals++;
    }
    previous = p;
  }
  Serial.println();
  if (intervals)
    Serial.printf("[pwrlog] drain %.1f %% per hour over %d readings\n", drops * 6.0 / intervals, intervals);
}

void powerPrintLog() {
  PowerLog l = {};
  prefs.getBytes("pwrlog", &l, sizeof l);
  Serial.printf(
      "[pwrlog] on battery %lu s, light sleeps %lu (%lu ms asleep, %lu ms napping), worst emulation lag %lu ms\n",
      (unsigned long)l.battSecs, (unsigned long)l.sleeps, (unsigned long)l.sleepMs, (unsigned long)l.napMs,
      (unsigned long)l.maxLagMs);
  printBatteryHistory();
}

// The speaker amplifier is switched off while napping in light sleep (its input floats when the I2S clock stops: a
// ~33 Hz hum), and the AMOLED driver goes display-off + sleep-in (about 240 ms).
static bool amplifierOff = false;
static bool soundChipDown = false;  // the sound chip in standby (soundChipStep below): the amplifier stays off whoever asks
static void setAmplifier(bool on) {
#ifdef PA  // the breadboard test unit has no amplifier
  digitalWrite(PA, on ? HIGH : LOW);
#else
  (void)on;
#endif
}
static void setSleepHardware(bool sleeping, bool panelOff) {
  static bool panelAsleep = false;
  if (sleeping && !amplifierOff) {
    setAmplifier(false);
    amplifierOff = true;
  } else if (!sleeping && amplifierOff && !soundChipDown) {
    setAmplifier(true);
    amplifierOff = false;
  }
  if (panelOff && !panelAsleep) {
    gfx->displayOff();
    panelAsleep = true;
  } else if (!panelOff && panelAsleep) {  // back on: repaint everything (writes while it slept are lost)
    displayPanelWake();
    panelAsleep = false;
    bezelDirty = true;
    batteryMeterInvalidate();
    renderLcd(true);
  }
}
static void setSleepHardware(bool sleeping) {
  setSleepHardware(sleeping, sleeping);
}

// ---- the sound chip's standby -----------------------------------------------------------------------------------------------------
// The codec left on draws about 12 mA whether it plays or not (measured in the Pix app, which puts it in standby while its toy is off).
// A night on the cell with the screen off took 2.2 % an hour in this app (Spacey, On Wonder Garden: 22 and 23 November) against 0.3 to
// 0.6 in the Pix app, and that part was more than half of it. So while nothing will be heard the chip goes into standby and the
// amplifier off, and both come back when a sound is queued, a key is pressed or the screen is shown. Setting the chip up again takes 5 to
// 10 ms (measured on the board) and the amplifier follows AMP_AFTER_SOUND_CHIP_MS later: the Epson and mono games play 400 ms behind
// their clock while their screen is dark (audio.cpp syncClock), and the Meets queues a burst that finds the chip down a little later
// (app/meets.cpp, powerSoundChipDown), so no note loses its start.
constexpr uint32_t AMP_AFTER_SOUND_CHIP_MS = 30;   // as the Pix app
constexpr uint32_t SOUND_CHIP_REST_MS = 3000;      // dark and silent this long (the games whose program runs on with the screen off)
bool powerSoundChipDown() {
  return soundChipDown;
}
// `rest`: nothing will be heard for now. `wanted`: a sound is due, a key was pressed or the screen is shown (wins over rest); `why` goes
// into the log. Returns true while the amplifier has to stay off: the chip is down, or set up again less than the settling time ago.
static bool soundChipStep(bool rest, bool wanted, const char *why) {
#ifndef TAMA_BOARD_DEVKIT  // (no sound chip there)
  static uint32_t ampAtMs = 0;
  if (!soundChipDown && rest && !wanted) {
    setAmplifier(false);
    amplifierOff = true;
    const bool ok = boardAudioStandby();
    soundChipDown = true;
    Serial.printf("[pwr] sound chip in standby%s\n", ok ? "" : " (a write to it failed)");
  } else if (soundChipDown && wanted) {
    const uint32_t t0 = millis();
    const bool ok = boardAudioResume();
    soundChipDown = false;
    ampAtMs = millis() + AMP_AFTER_SOUND_CHIP_MS;
    Serial.printf("[pwr] sound chip back from standby in %lu ms%s (%s)\n", (unsigned long)(millis() - t0), ok ? "" : ", a write to it FAILED", why);
  }
  const bool held = soundChipDown || (ampAtMs && (int32_t)(millis() - ampAtMs) < 0);
  if (!held)
    ampAtMs = 0;
  return held;
#else
  (void)rest;
  (void)wanted;
  (void)why;
  return false;
#endif
}

void powerWakePanel() {
  setSleepHardware(false);
}

// On battery, a lit screen that nobody has pressed a key for goes dim (an AMOLED draws power in proportion to how bright it is); any
// key, or the screen waking up, brings it back. The brightness is written again each time the screen comes on: the panel loses it
// while it sleeps.
static void updateDimming(bool onBattery, uint32_t ms) {
  static bool dimmed = false, wasLit = false;
  static uint32_t litSince = 0;
  if (displayPaintHidden())  // the screen is being painted out of sight: its brightness is not this function's for the moment
    return;
  const bool lit = panelOn();
  if (lit && !wasLit)
    litSince = ms;
  const uint32_t lastActive = max(buttonsLastActivityMs(), litSince);
  const bool wantDim = onBattery && lit && ms - lastActive > DIM_AFTER_MS;
  const int full = displayBrightnessFull();
  const bool levelChanged = displayBacklightChanged();  // the game moved its own backlight (the Meets / On's CONTRAST, its fade at a wake-up)
  if (lit && (!wasLit || wantDim != dimmed || levelChanged)) {
    gfx->setBrightness((uint8_t)(wantDim ? max(DIM_FLOOR, full * DIM_PERCENT / 100) : full));
    if (wantDim != dimmed)
      Serial.println(wantDim ? "[pwr] no key for a minute on battery: screen dimmed" : "[pwr] screen back to full brightness");
  }
  dimmed = wantDim;
  wasLit = lit;
}

void powerSaveTick() {
  shakeStep(millis());  // shake for a screenshot (shake.cpp): every game loop passes through one of the three power steps
  static uint32_t bootMs = millis(), batteryCheckedAt = 0, lowLoadSince = 0, naps = 0, sleeps = 0, lastLogSave = 0, lastBatteryLog = 0;
  static bool slow = false, onBattery = false;
  static uint64_t totalIdleUs = 0, napUs = 0, sleepUs = 0, reportStart = 0, windowStart = 0, windowIdleStart = 0;

  const uint64_t nowUs = esp_timer_get_time();
  if (!windowStart)
    windowStart = reportStart = nowUs;
  const uint32_t ms = millis();
  const bool linkBusy = linkRadioUp() || E->link != NULL || emulationCallPending();

  // A sound is due: the speaker amplifier must be on NOW. The sleep logic below only runs once the emulator has caught up with real
  // time, and an attention call (the screen waking, a heavy redraw at 80 MHz) keeps it behind for a while: the first notes of the
  // call played into a switched-off amplifier and only the last few were heard.
  // The sound chip rests once the screen has been dark and nothing has sounded for SOUND_CHIP_REST_MS (soundChipStep above).
  static uint32_t silentSince = 0;
  const uint32_t keyMsForSound = buttonsLastActivityMs();
  const bool keyForSound = keyMsForSound && ms - keyMsForSound < KEY_KEEPS_FAST_MS;
  const bool soundWanted = audioBusy() || keyForSound || panelOn();
  if (soundWanted || linkBusy || displayWebSession() || ms - bootMs < NO_SLEEP_AFTER_BOOT_MS)
    silentSince = 0;
  else if (!silentSince)
    silentSince = ms ? ms : 1;
  const bool ampHeld = soundChipStep(silentSince && ms - silentSince > SOUND_CHIP_REST_MS, soundWanted,
                                     audioBusy() ? "a sound is due" : keyForSound ? "key" : "screen shown");
  if (amplifierOff && audioBusy() && !ampHeld) {
    setAmplifier(true);
    amplifierOff = false;
  }
  // Behind real time at the slow clock (a key press, a jingle starting, the screen waking): go to full speed at once instead of when
  // the one-second window ends. A game that falls behind makes the audio hold its note, which sounds like a stuck tone.
  const double behindS = (double)(nowUs - emuT0Us) / 1e6 - E->emu_secs;
  const uint32_t lastKeyMs = buttonsLastActivityMs();
  const bool keyRecent = lastKeyMs && ms - lastKeyMs < KEY_KEEPS_FAST_MS;
  // A sound due is reason enough by itself: asleep, the game's clock runs up to half a second ahead of real time in lumps, so a call
  // that starts with heavy work (a burst of the game's own arithmetic and a whole-scene redraw, one call in fifteen on the Plus
  // Color) ran at the slow clock until that lead was used up, and the long second note of the call came out 825 ms long instead
  // of 246 (2026-11-19).
  if (slow && (behindS > FAST_WHEN_BEHIND_S || keyRecent || audioBusy())) {
    setCpuFrequencyMhz(FAST_CPU_MHZ);
    slow = false;
    windowStart = nowUs;  // the load measured at the slow clock no longer says anything
    windowIdleStart = totalIdleUs;
  }

  if (ms - batteryCheckedAt > BATTERY_CHECK_MS) {  // a battery is fitted and USB power is absent
    batteryCheckedAt = ms;
    const uint8_t status = pmuRead(0x00);
    onBattery = (status & 0x08) && !(status & 0x20);
    updateDimming(onBattery, ms);
    if (onBattery && ms > 60000 && (!lastBatteryLog || ms - lastBatteryLog > BATTERY_LOG_MS)) {
      const BatteryStatus b = pmuReadBattery();
      if (b.present && b.percent >= 0) {
        lastBatteryLog = ms;
        batteryLogAdd(b.percent);
      }
    }
  }

  const bool caughtUp = behindS <= 0.001;
  if (caughtUp && !linkBusy) {
    const bool canSleep =
        lowLoadSince && ms - lowLoadSince > LOW_LOAD_BEFORE_SLEEP_MS && !panelOn() && !displayWebSession() && !audioBusy() && buttonsIdle() &&
        !buttonsInjecting() && ms - bootMs > NO_SLEEP_AFTER_BOOT_MS && (onBattery || ms < forceSleepUntilMs) &&
        ms - consoleLastInputMs() > NO_SLEEP_AFTER_SERIAL_MS && digitalRead(PIN_BTN_A) && digitalRead(PIN_BTN_C);
    setSleepHardware(canSleep || ampHeld, canSleep);
    const uint64_t before = esp_timer_get_time();
    uint64_t after;
    if (canSleep) {
      esp_sleep_enable_timer_wakeup(LIGHT_SLEEP_US);
      gpio_wakeup_enable((gpio_num_t)PIN_BTN_A, GPIO_INTR_LOW_LEVEL);
      gpio_wakeup_enable((gpio_num_t)PIN_BTN_C, GPIO_INTR_LOW_LEVEL);
      esp_sleep_enable_gpio_wakeup();
      esp_light_sleep_start();
      // The low-level wake-up left the buttons' pins with a level interrupt that stays armed once the board is awake: a held button then raises it over and over
      // with no handler to clear it, the GPIO interrupt service spins, and the interrupt watchdog reboots the board (a button press, or hold C, "resets the game").
      // Disarming is not enough: it leaves "low level" in each pin's interrupt type, which a restart of the program turns back on. TamaBoard's
      // boardKeysNoInterrupt has the whole story.
      gpio_wakeup_disable((gpio_num_t)PIN_BTN_A);
      gpio_wakeup_disable((gpio_num_t)PIN_BTN_C);
      boardKeysNoInterrupt();
      esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
      after = esp_timer_get_time();
      sleeps++;
      sleepUs += after - before;
      lightSleepTotalUs += after - before;
    } else {
      delay(1);  // give the CPU back to the idle task
      after = esp_timer_get_time();
      naps++;
      napUs += after - before;
    }
    totalIdleUs += after - before;
  }

  if (nowUs - windowStart >=
      WINDOW_US) {  // once a second: the busy fraction decides the CPU speed and whether sleeping is allowed
    const double busy = 1.0 - (double)(totalIdleUs - windowIdleStart) / (double)(nowUs - windowStart);
    windowIdleStart = totalIdleUs;
    windowStart = nowUs;
    if (!slow && busy < GO_SLOW_BELOW_LOAD && !linkBusy && !audioBusy() && !keyRecent) {
      setCpuFrequencyMhz(SLOW_CPU_MHZ);
      slow = true;
    } else if (slow && (busy > GO_FAST_ABOVE_LOAD || linkBusy)) {
      setCpuFrequencyMhz(FAST_CPU_MHZ);
      slow = false;
    }
    if (busy < (slow ? SLEEP_LOAD_SLOW : SLEEP_LOAD_FAST)) {
      if (!lowLoadSince)
        lowLoadSince = ms ? ms : 1;
    } else {
      lowLoadSince = 0;
    }
  }

  if (nowUs - reportStart > REPORT_US) {
    const double span = (double)(nowUs - reportStart);
    Serial.printf(
        "[pwr] cpu %u MHz  nap %lu (%.0f%%)  light sleeps %lu (%.0f%% of wall)  link %d panel %d onBatt %d low-load "
        "for %lu ms\n",
        (unsigned)getCpuFrequencyMhz(), (unsigned long)naps, 100.0 * napUs / span, (unsigned long)sleeps,
        100.0 * sleepUs / span, (int)linkBusy, (int)panelOn(), (int)onBattery,
        lowLoadSince ? (unsigned long)(ms - lowLoadSince) : 0UL);
    if (onBattery) {
      powerLog.battSecs += 5;
      powerLog.sleeps += sleeps;
      powerLog.sleepMs += (uint32_t)(sleepUs / 1000);
      powerLog.napMs += (uint32_t)(napUs / 1000);
      if (ms - lastLogSave > LOG_SAVE_INTERVAL_MS) {
        lastLogSave = ms;
        prefs.putBytes("pwrlog", &powerLog, sizeof powerLog);
      }
    }
    reportStart = nowUs;
    naps = sleeps = 0;
    napUs = sleepUs = 0;
  }
  const double lag = (double)(nowUs - emuT0Us) / 1e6 - E->emu_secs;
  if (onBattery && lag > 0 && (uint32_t)(lag * 1000) > powerLog.maxLagMs)
    powerLog.maxLagMs = (uint32_t)(lag * 1000);
}

// ---- power test log ------------------------------------------------------------------------------------------------------------
// The power chip has no current reading, only the battery voltage, so the drain is measured from that: on battery, the voltage is read
// every second and a line is written to /power.csv on the card every 15 s with the mean / lowest / highest millivolts and what the board
// was doing (game, CPU clock, share of the time the screen was lit, keys pressed, share of the time in light sleep). A heavier load pulls
// the voltage down at once (the cell's internal resistance) and makes it fall faster. Lines are kept in RAM and written once a minute,
// and straight away when USB power comes back.
// Off unless asked for (28 November: it had been left running since the battery tests, reading the cell every second and writing the card
// every minute on battery): on while the automatic test is armed (serial =1), or always with serial =L1 (=L0 off again; kept in NVS).
static String powerTestPending;
static int csvLog = -1;  // -1 = not looked up yet
static bool powerTestLogWanted() {
  if (csvLog < 0) {
    uint8_t t[3] = {0, 0, 0};
    prefs.getBytes("ptest", t, sizeof t);
    csvLog = (t[0] || prefs.getBool("pwrcsv", false)) ? 1 : 0;
  }
  return csvLog == 1;
}
void powerTestLogSet(bool on) {
  prefs.putBool("pwrcsv", on);
  csvLog = -1;
  Serial.printf("[ptest] power log to /power.csv: %s\n", on ? "on (every 15 s on battery)" : "off (unless the automatic test is armed)");
}
static const char *powerTestPhase = "-";  // what the automatic test is doing (serial =1)
static bool logOnBattery = false;

static void powerTestFlush() {
  if (!powerTestPending.length())
    return;
  File f = SD.open("/power.csv", FILE_APPEND);
  if (f) {
    f.print(powerTestPending);
    f.close();
  }
  powerTestPending = "";
}

void powerTestLogTick() {
  constexpr uint32_t SAMPLE_MS = 1000, LINE_MS = 15000, FLUSH_MS = 60000;
  static uint32_t lastSample = 0, lineStart = 0, lastFlush = 0, keyMsSeen = 0;
  static uint32_t sum = 0, count = 0, lit = 0, keys = 0;
  static uint16_t lo = 0xFFFF, hi = 0;
  static uint64_t sleepAtLineStart = 0;
  static bool wasOnBattery = false, booted = false;
  if (!powerTestLogWanted())
    return;
  const uint32_t ms = millis();
  if (!booted) {  // a crash or watchdog restart on battery shows up as this line with its reason (esp_reset_reason_t)
    booted = true;
    powerTestPending += "# boot, reset reason " + String((int)esp_reset_reason()) + "\n";
  }
  if (ms - lastSample < SAMPLE_MS)
    return;
  lastSample = ms;
  const BatteryStatus b = pmuReadBattery();
  const bool onBattery = b.present && !b.vbus;
  logOnBattery = onBattery;
  if (onBattery != wasOnBattery) {
    if (onBattery) {
      powerTestPending += "# on battery, ms " + String(ms) + "\n";
      if (!SD.exists("/power.csv"))
        powerTestPending = "t_s,mv_mean,mv_min,mv_max,percent,cpu_mhz,screen_lit_pct,brightness,keys,light_sleep_pct,game\n" + powerTestPending;
    } else {
      powerTestPending += "# USB power back, ms " + String(ms) + "\n";
      powerTestFlush();
    }
    wasOnBattery = onBattery;
    sum = count = lit = keys = 0;
    lo = 0xFFFF;
    hi = 0;
    lineStart = lastFlush = ms;
    sleepAtLineStart = lightSleepTotalUs;
  }
  if (!onBattery)
    return;
  sum += b.millivolts;
  count++;
  lo = min(lo, b.millivolts);
  hi = max(hi, b.millivolts);
  if (panelOn())
    lit++;
  const uint32_t keyMs = buttonsLastActivityMs();
  if (keyMs != keyMsSeen) {
    keyMsSeen = keyMs;
    keys++;
  }
  if (ms - lineStart >= LINE_MS && count) {
    char line[192];
    snprintf(line, sizeof line, "%lu,%lu,%u,%u,%d,%u,%lu,%u,%lu,%.0f,%s\n", (unsigned long)(ms / 1000), (unsigned long)(sum / count), lo, hi,
             b.percent, (unsigned)getCpuFrequencyMhz(), (unsigned long)(100 * lit / count), (unsigned)gameSettings.brightness,
             (unsigned long)keys, 100.0 * (double)(lightSleepTotalUs - sleepAtLineStart) / ((ms - lineStart) * 1000.0), gameName(), powerTestPhase);
    powerTestPending += line;
    sum = count = lit = keys = 0;
    lo = 0xFFFF;
    hi = 0;
    lineStart = ms;
    sleepAtLineStart = lightSleepTotalUs;
  }
  if (ms - lastFlush >= FLUSH_MS) {
    lastFlush = ms;
    powerTestFlush();
  }
}

void powerTestNote(const char *note) {
  if (!logOnBattery)
    return;
  char line[96];
  snprintf(line, sizeof line, "# %lu %s\n", (unsigned long)(millis() / 1000), note);
  powerTestPending += line;
}

// ---- idle step for games with their own loop (the Meets) ----------------------------------------------------------------------
// The Meets' loop never came through powerSaveTick: it stayed at 240 MHz and never slept, even with the toy asleep and its screen off.
// Called on every pass; `rest` when it is ahead of its clock, in place of its delay(1). While the toy sleeps (no key for a while, no sound
// due) the CPU runs at 80 MHz; on battery it also light-sleeps in 50 ms slices with the panel and the speaker amplifier off. The loop's
// tick catch-up allows 300 ms of lag, so the ticks missed while asleep are run on waking and the toy's clock does not lose time. The clock
// is checked on every pass, not only when resting: an awake toy at 80 MHz is never ahead, so it stayed slow (85 % busy, 900 ticks/s).
// The toy asleep this long: the slow clock, the sound chip's standby and (on battery) light sleep. Short: the toy wakes itself once a minute
// and is asleep again within a second, and with the 2 s the other loops wait, the board spent 3 s of every minute awake at 240 MHz.
constexpr uint32_t MEETS_SETTLE_MS = 300;

void powerIdleStep(bool toyAsleep, bool rest) {
  shakeStep(millis());
  static uint32_t bootMs = millis(), batteryCheckedAt = 0, asleepSince = 0;
  static bool slow = false, onBattery = false;
  const uint32_t ms = millis();
  if (ms - batteryCheckedAt > BATTERY_CHECK_MS) {
    batteryCheckedAt = ms;
    const uint8_t status = pmuRead(0x00);
    onBattery = (status & 0x08) && !(status & 0x20);
    updateDimming(onBattery, ms);
  }
  const uint32_t lastKeyMs = buttonsLastActivityMs();
  const bool keyRecent = lastKeyMs && ms - lastKeyMs < KEY_KEEPS_FAST_MS;
  const bool quiet = toyAsleep && !keyRecent && !audioBusy() && !linkRadioUp() && ms - bootMs > NO_SLEEP_AFTER_BOOT_MS;
  if (!quiet)
    asleepSince = 0;
  else if (!asleepSince)
    asleepSince = ms ? ms : 1;
  const bool settled = asleepSince && ms - asleepSince > MEETS_SETTLE_MS;
  // The sound chip rests while the toy sleeps (soundChipStep above has the why). The toy's own dark wake-ups, one a minute, leave it
  // resting; one that beeps brings it back as its first note is queued.
  const bool ampHeld = soundChipStep(settled, audioBusy() || keyRecent || (!toyAsleep && panelOn()),
                                     audioBusy() ? "a sound is due" : keyRecent ? "key" : "screen shown");
  if (amplifierOff && audioBusy() && !ampHeld) {
    setAmplifier(true);
    amplifierOff = false;
  }
  if (settled && !slow) {
    setCpuFrequencyMhz(SLOW_CPU_MHZ);
    slow = true;
  } else if (!settled && slow) {
    setCpuFrequencyMhz(FAST_CPU_MHZ);
    slow = false;
  }
  const bool canSleep = settled && onBattery && !panelOn() && !displayWebSession() && buttonsIdle() && !buttonsInjecting() &&
                        ms - consoleLastInputMs() > NO_SLEEP_AFTER_SERIAL_MS && digitalRead(PIN_BTN_A) && digitalRead(PIN_BTN_C);
  // The toy also wakes by itself every few minutes (its clock chip's alarm) with its screen dark: on battery the panel stays off then too.
  const bool dark = onBattery && !panelOn() && !displayWebSession() && buttonsIdle();
  setSleepHardware(canSleep || ampHeld, canSleep || dark);
  if (!rest)
    return;
  if (!canSleep) {
    delay(1);
    return;
  }
  const uint64_t before = esp_timer_get_time();
  esp_sleep_enable_timer_wakeup(LIGHT_SLEEP_US);
  gpio_wakeup_enable((gpio_num_t)PIN_BTN_A, GPIO_INTR_LOW_LEVEL);
  gpio_wakeup_enable((gpio_num_t)PIN_BTN_C, GPIO_INTR_LOW_LEVEL);
  esp_sleep_enable_gpio_wakeup();
  esp_light_sleep_start();
  gpio_wakeup_disable((gpio_num_t)PIN_BTN_A);  // see powerSaveTick: a level interrupt left armed reboots the board on a held key
  gpio_wakeup_disable((gpio_num_t)PIN_BTN_C);
  gpio_set_intr_type((gpio_num_t)PIN_BTN_A, GPIO_INTR_DISABLE);
  gpio_set_intr_type((gpio_num_t)PIN_BTN_C, GPIO_INTR_DISABLE);
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
  lightSleepTotalUs += esp_timer_get_time() - before;
}

// ---- idle step for the monochrome games (Tama-Go, Friends, first generation) ---------------------------------------------------------
// Their loops rested with delay(1) at 240 MHz all the time. With the screen off (the screen timer, displayMonoScreenTick) the panel goes
// to sleep, the CPU drops to 80 MHz once a second of it was mostly idle (back to 240 MHz above half busy, at once on a key, a sound, the
// screen coming on or a pass that fell behind), and on battery the board light-sleeps in 50 ms slices with the speaker amplifier off. The loops make up up to 100 ms
// of toy time per pass, so nothing is lost. With the screen on nothing changes: 240 MHz and delay(1), as before.
void powerMonoStep(bool dark, bool caughtUp) {
  shakeStep(millis());
  static uint32_t bootMs = millis(), batteryCheckedAt = 0, darkSince = 0, behindAt = 0;
  static bool slow = false, onBattery = false;
  static uint64_t windowStart = 0, windowIdleUs = 0;
  const uint32_t ms = millis();
  const uint64_t nowUs = esp_timer_get_time();
  if (ms - batteryCheckedAt > BATTERY_CHECK_MS) {
    batteryCheckedAt = ms;
    const uint8_t status = pmuRead(0x00);
    onBattery = (status & 0x08) && !(status & 0x20);
    updateDimming(onBattery, ms);
  }
  const uint32_t lastKeyMs = buttonsLastActivityMs();
  const bool keyRecent = lastKeyMs && ms - lastKeyMs < KEY_KEEPS_FAST_MS;
  // The sound chip rests once the screen has been dark and nothing has sounded for SOUND_CHIP_REST_MS (soundChipStep above).
  static uint32_t silentSince = 0;
  const bool soundWanted = audioBusy() || keyRecent || !dark;
  if (soundWanted || linkRadioUp() || displayWebSession() || ms - bootMs < NO_SLEEP_AFTER_BOOT_MS)
    silentSince = 0;
  else if (!silentSince)
    silentSince = ms ? ms : 1;
  const bool ampHeld = soundChipStep(silentSince && ms - silentSince > SOUND_CHIP_REST_MS, soundWanted,
                                     audioBusy() ? "a sound is due" : keyRecent ? "key" : "screen shown");
  if (amplifierOff && audioBusy() && !ampHeld) {
    setAmplifier(true);
    amplifierOff = false;
  }
  // Behind: full speed at once, and for a few seconds, so no toy time is lost. The Tama-Go stays at 240 MHz this way: awake, its core
  // only just keeps up there (1.04x real) and at 80 MHz it ran at 0.6x and lost time (20 November). Light sleep is still allowed.
  if (!caughtUp)
    behindAt = ms ? ms : 1;
  const bool behindRecent = behindAt && ms - behindAt < KEY_KEEPS_FAST_MS;
  const bool quiet = dark && !keyRecent && !audioBusy() && !linkRadioUp() && !displayWebSession() && ms - bootMs > NO_SLEEP_AFTER_BOOT_MS;
  if (!quiet)
    darkSince = 0;
  else if (!darkSince)
    darkSince = ms ? ms : 1;
  const bool settled = darkSince && ms - darkSince > LOW_LOAD_BEFORE_SLEEP_MS;
  if (!windowStart || (slow && (!settled || behindRecent))) {
    if (slow) {
      setCpuFrequencyMhz(FAST_CPU_MHZ);
      slow = false;
    }
    windowStart = nowUs;
    windowIdleUs = 0;
  }
  if (nowUs - windowStart >= WINDOW_US) {  // once a second: the busy share decides the clock
    const double busy = 1.0 - (double)windowIdleUs / (double)(nowUs - windowStart);
    if (!slow && settled && !behindRecent && busy < GO_SLOW_BELOW_LOAD) {
      setCpuFrequencyMhz(SLOW_CPU_MHZ);
      slow = true;
    } else if (slow && busy > GO_FAST_ABOVE_LOAD) {
      setCpuFrequencyMhz(FAST_CPU_MHZ);
      slow = false;
    }
    windowStart = nowUs;
    windowIdleUs = 0;
  }
  const bool canSleep = settled && caughtUp && onBattery && buttonsIdle() && !buttonsInjecting() && ms - consoleLastInputMs() > NO_SLEEP_AFTER_SERIAL_MS &&
                        digitalRead(PIN_BTN_A) && digitalRead(PIN_BTN_C);
  setSleepHardware(canSleep || ampHeld, dark && !displayWebSession());
  const uint64_t before = esp_timer_get_time();
  if (canSleep) {
    esp_sleep_enable_timer_wakeup(LIGHT_SLEEP_US);
    gpio_wakeup_enable((gpio_num_t)PIN_BTN_A, GPIO_INTR_LOW_LEVEL);
    gpio_wakeup_enable((gpio_num_t)PIN_BTN_C, GPIO_INTR_LOW_LEVEL);
    esp_sleep_enable_gpio_wakeup();
    esp_light_sleep_start();
    gpio_wakeup_disable((gpio_num_t)PIN_BTN_A);  // see powerSaveTick: a level interrupt left armed reboots the board on a held key
    gpio_wakeup_disable((gpio_num_t)PIN_BTN_C);
    boardKeysNoInterrupt();
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
    lightSleepTotalUs += esp_timer_get_time() - before;
  } else {
    // Dark and quiet: 5 ms at a time. With delay(1) the passes' own bookkeeping made the board look 42 % busy with the core at 5 %
    // (a classic game, 20 November), so the clock never went down.
    delay(settled ? 5 : 1);
  }
  windowIdleUs += esp_timer_get_time() - before;
}

// ---- automatic power test (serial =1) -------------------------------------------------------------------------------------------
// Armed over USB, it waits for the board to be unplugged, then on battery goes through each game: IDLE (no key; the toy's screen goes off
// by itself) then PLAY (a key every 3 s, so the screen stays on and the game keeps drawing). Switching games restarts the board, so the
// step is kept in NVS ("ptest"). Every log line carries the phase. USB power coming back ends the test; the log is on the card.
struct PowerTestState {
  uint8_t armed, step, started;  // started: this step's game has been loaded
};
static const char *const TEST_ROMS[] = {"/ps_en.bin", "/idl.bin", "/meets.bin"};
static const char *const TEST_PHASES[] = {"P's idle", "P's play", "iD L idle", "iD L play", "Meets idle", "Meets play"};
constexpr int TEST_STEPS = 6;
constexpr uint32_t TEST_IDLE_MS = 8 * 60000, TEST_PLAY_MS = 6 * 60000, TEST_SETTLE_MS = 30000, TEST_KEY_EVERY_MS = 3000;

void powerTestArm(bool on) {
  PowerTestState t = {(uint8_t)on, 0, 0};
  if (on)
    SD.remove("/power.csv");  // the file holds this test only
  prefs.putBytes("ptest", &t, sizeof t);
  csvLog = -1;  // the log goes with it
  Serial.println(on ? "[ptest] armed: unplug the board; it runs P's, iD L and Meets idle + play (about 45 min), logging to /power.csv"
                    : "[ptest] off");
}

void powerTestAutoTick() {
  static uint32_t onBatterySince = 0, stepStart = 0, lastKey = 0, lastCheck = 0;
  static PowerTestState t = {};
  static bool loaded = false;
  static int keyTurn = 0;
  const uint32_t ms = millis();
  if (!loaded) {
    prefs.getBytes("ptest", &t, sizeof t);
    loaded = true;
  }
  if (!t.armed || ms - lastCheck < 200)
    return;
  lastCheck = ms;
  const BatteryStatus b = pmuReadBattery();
  if (!b.present || b.vbus) {  // on USB: waiting to be unplugged, or the test is over
    if (onBatterySince && t.started) {
      t.armed = 0;
      prefs.putBytes("ptest", &t, sizeof t);
      powerTestPending += "# test ended by USB power\n";
      powerTestFlush();
      Serial.println("[ptest] USB power back: test stopped");
    }
    onBatterySince = 0;
    powerTestPhase = "-";
    return;
  }
  if (!onBatterySince)
    onBatterySince = ms ? ms : 1;
  if (t.step >= TEST_STEPS) {
    t.armed = 0;
    prefs.putBytes("ptest", &t, sizeof t);
    powerTestPhase = "done";
    powerTestPending += "# test finished\n";
    powerTestFlush();
    return;
  }
  if (!t.started) {  // the first step waits for the unplug to settle; every game block starts by loading its ROM (a restart)
    if (t.step == 0 && ms - onBatterySince < TEST_SETTLE_MS)
      return;
    t.started = 1;
    prefs.putBytes("ptest", &t, sizeof t);
    powerTestPending += String("# step ") + TEST_PHASES[t.step] + "\n";
    powerTestFlush();
    SwitchRequest request = {SWITCH_ROM, {0}};
    strlcpy(request.path, TEST_ROMS[t.step / 2], sizeof request.path);
    lifecycleSwitch(request);
  }
  if (!stepStart)
    stepStart = ms ? ms : 1;
  powerTestPhase = TEST_PHASES[t.step];
  const bool play = t.step & 1;
  if (play && ms - lastKey > TEST_KEY_EVERY_MS) {
    lastKey = ms;
    static const uint8_t KEYS[] = {KEY_A, KEY_A, KEY_B, KEY_C, KEY_B, KEY_C};
    buttonsInject(KEYS[keyTurn++ % sizeof KEYS], 120);
  }
  if (ms - stepStart >= (play ? TEST_PLAY_MS : TEST_IDLE_MS)) {
    t.step++;
    t.started = (t.step & 1) ? 1 : 0;  // a PLAY step keeps the game its IDLE step loaded
    prefs.putBytes("ptest", &t, sizeof t);
    stepStart = ms;
    if (t.step < TEST_STEPS && t.started)
      powerTestPending += String("# step ") + TEST_PHASES[t.step] + "\n";
  }
}
