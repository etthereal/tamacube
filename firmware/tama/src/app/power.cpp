#include "power.h"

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
#include "link.h"

constexpr uint32_t SLOW_CPU_MHZ = 80, FAST_CPU_MHZ = 240;
constexpr double GO_SLOW_BELOW_LOAD = 0.20, GO_FAST_ABOVE_LOAD = 0.55;  // busy fraction of the last second
constexpr double SLEEP_LOAD_FAST = 0.15, SLEEP_LOAD_SLOW = 0.45;        // "low load" for sleeping, at 240 / 80 MHz
constexpr double FALLING_BEHIND_SECONDS = 0.02;                         // idle at 80 MHz stays within about 5 ms
constexpr uint32_t LOW_LOAD_BEFORE_SLEEP_MS = 2000;
constexpr uint32_t NO_SLEEP_AFTER_BOOT_MS = 10000;
constexpr uint32_t NO_SLEEP_AFTER_SERIAL_MS = 3000;
constexpr uint32_t BATTERY_CHECK_MS = 2000;
constexpr uint32_t LIGHT_SLEEP_US = 50000;
constexpr uint32_t FORCED_SLEEP_MS = 40000;
constexpr uint64_t WINDOW_US = 1000000;
constexpr uint64_t REPORT_US = 5000000;
constexpr uint32_t LOG_SAVE_INTERVAL_MS = 55000;

// Totals while on battery, kept in NVS ("pwrlog").
struct PowerLog {
  uint32_t battSecs, sleeps, sleepMs, napMs, maxLagMs;
};
static PowerLog powerLog;
static uint32_t forceSleepUntilMs = 0;

void powerAllowSleepOnUsb() {
  forceSleepUntilMs = millis() + FORCED_SLEEP_MS;
  Serial.println("[pwr] light sleep allowed for 40 s even on USB (the USB port may drop while it naps)");
}

void powerPrintLog() {
  PowerLog l = {};
  prefs.getBytes("pwrlog", &l, sizeof l);
  Serial.printf(
      "[pwrlog] on battery %lu s, light sleeps %lu (%lu ms asleep, %lu ms napping), worst emulation lag %lu ms\n",
      (unsigned long)l.battSecs, (unsigned long)l.sleeps, (unsigned long)l.sleepMs, (unsigned long)l.napMs,
      (unsigned long)l.maxLagMs);
}

// The speaker amplifier is switched off while napping in light sleep (its input floats when the I2S clock stops: a
// ~33 Hz hum), and the AMOLED driver goes display-off + sleep-in (about 240 ms).
static void setSleepHardware(bool sleeping) {
  static bool amplifierOff = false, panelAsleep = false;
  if (sleeping && !amplifierOff) {
    digitalWrite(PA, LOW);
    amplifierOff = true;
  } else if (!sleeping && amplifierOff) {
    digitalWrite(PA, HIGH);
    amplifierOff = false;
  }
  if (sleeping && !panelAsleep) {
    gfx->displayOff();
    panelAsleep = true;
  } else if (!sleeping && panelAsleep) {  // back on: repaint everything (writes while it slept are lost)
    gfx->displayOn();
    panelAsleep = false;
    bezelDirty = true;
    batteryMeterInvalidate();
    renderLcd(true);
  }
}

void powerSaveTick() {
  static uint32_t bootMs = millis(), batteryCheckedAt = 0, lowLoadSince = 0, naps = 0, sleeps = 0, lastLogSave = 0;
  static bool slow = false, onBattery = false;
  static uint64_t totalIdleUs = 0, napUs = 0, sleepUs = 0, reportStart = 0, windowStart = 0, windowIdleStart = 0;

  const uint64_t nowUs = esp_timer_get_time();
  if (!windowStart)
    windowStart = reportStart = nowUs;
  const uint32_t ms = millis();
  const bool linkBusy = linkRadioUp() || E->link != NULL || emulationCallPending();

  if (ms - batteryCheckedAt > BATTERY_CHECK_MS) {  // a battery is fitted and USB power is absent
    batteryCheckedAt = ms;
    const uint8_t status = pmuRead(0x00);
    onBattery = (status & 0x08) && !(status & 0x20);
  }

  const double behindSeconds = (double)(nowUs - emuT0Us) / 1e6 - E->emu_secs;
  if (slow && behindSeconds > FALLING_BEHIND_SECONDS) {  // don't wait for the end of the second: a wake-up's attention call plays its first notes in it
    setCpuFrequencyMhz(FAST_CPU_MHZ);
    slow = false;
    windowStart = nowUs;
    windowIdleStart = totalIdleUs;
  }
  const bool caughtUp = behindSeconds <= 0.001;
  if (caughtUp && !linkBusy) {
    const bool canSleep =
        lowLoadSince && ms - lowLoadSince > LOW_LOAD_BEFORE_SLEEP_MS && !panelOn() && !audioBusy() && buttonsIdle() &&
        !buttonsInjecting() && ms - bootMs > NO_SLEEP_AFTER_BOOT_MS && (onBattery || ms < forceSleepUntilMs) &&
        ms - consoleLastInputMs() > NO_SLEEP_AFTER_SERIAL_MS && digitalRead(PIN_BTN_A) && digitalRead(PIN_BTN_C);
    setSleepHardware(canSleep);
    const uint64_t before = esp_timer_get_time();
    uint64_t after;
    if (canSleep) {
      esp_sleep_enable_timer_wakeup(LIGHT_SLEEP_US);
      gpio_wakeup_enable((gpio_num_t)PIN_BTN_A, GPIO_INTR_LOW_LEVEL);
      gpio_wakeup_enable((gpio_num_t)PIN_BTN_C, GPIO_INTR_LOW_LEVEL);
      esp_sleep_enable_gpio_wakeup();
      esp_light_sleep_start();
      // Left armed, the pins stay low-level interrupt sources: the likely cause of A / C going dead until a restart (after time on battery)
      // and of a watchdog reboot inside the GPIO interrupt. The Smart app has always disarmed them like this.
      gpio_wakeup_disable((gpio_num_t)PIN_BTN_A);
      gpio_wakeup_disable((gpio_num_t)PIN_BTN_C);
      // The disarm alone was not enough (15 November): it leaves "low level" in each pin's interrupt type, and after the next
      // restart of the program a held key was an interrupt without end. TamaBoard's boardKeysNoInterrupt has the whole story.
      boardKeysNoInterrupt();
      after = esp_timer_get_time();
      sleeps++;
      sleepUs += after - before;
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
    if (!slow && busy < GO_SLOW_BELOW_LOAD && !linkBusy) {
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
