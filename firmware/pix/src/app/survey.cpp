#include "survey.h"

#include <SD.h>
#include <TamaBoard.h>
#include <Wire.h>
#include <esp_sleep.h>
#include <math.h>
#include <stdarg.h>
#include <sys/time.h>

#include "input.h"
#include "pixflash.h"
#include "screen.h"

constexpr const char *RESULT_PATH = "/pix_power.txt";
constexpr int RESULT_BYTES = 3072;
constexpr int PAIRS = 5;                       // base, on, base, on ... base: 11 phases a test
constexpr uint32_t SETTLE_MS = 500, SAMPLE_MS = 2000, SAMPLE_EVERY_MS = 20;
constexpr uint32_t CHARGE_SETTLE_MS = 2000;    // the charger starts gently
constexpr uint64_t SLEEP_SLICE_US = 100000;
constexpr uint8_t MICROPHONE_CHIP = 0x40, MOTION_CHIP = 0x6B, CLOCK_CHIP = 0x51;
constexpr uint8_t REG_CHARGER = 0x18;          // bit 1: the cell is charged

enum Mode { MODE_IDLE, MODE_BUSY, MODE_ASLEEP };  // what this task does between two readings of a phase

static char result[RESULT_BYTES];
static int resultLength = 0;
static bool stoppedByKey = false, resultSaved = true;
static bool cellOnly = false, usbCameBack = false;  // the survey proper: it ends the moment USB power is back
static uint32_t readings = 0, readingChanges = 0;

// Onto the serial port (lost on the cell: nobody listens) and into the results kept for later.
static void say(const char *format, ...) {
  char line[200];
  va_list arguments;
  va_start(arguments, format);
  int n = vsnprintf(line, sizeof line, format, arguments);
  va_end(arguments);
  if (n >= (int)sizeof line)
    n = sizeof line - 1;
  Serial.print(line);
  if (n > 0 && resultLength + n < RESULT_BYTES) {
    memcpy(result + resultLength, line, (size_t)n);
    resultLength += n;
  }
  resultSaved = false;
}

static int chipRead(uint8_t address, uint8_t reg) {
  Wire.beginTransmission(address);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0)
    return -1;
  if (Wire.requestFrom(address, (uint8_t)1) != 1)
    return -1;
  return Wire.read();
}

// The cell in millivolts. Two bytes read one after the other: read again if the high one moved in between (4095 to 4096 mV).
static uint8_t gaugeReg = 0x34;  // 34: the cell. 38: the USB supply, which sags a little with the board's draw (the tests on USB power)
static int cellMillivolts() {
  for (int tries = 0; tries < 3; tries++) {
    const uint8_t high = pmuRead(gaugeReg), low = pmuRead(gaugeReg + 1);
    if (pmuRead(gaugeReg) == high)
      return ((high & 0x3F) << 8) | low;
  }
  return ((pmuRead(gaugeReg) & 0x3F) << 8) | pmuRead(gaugeReg + 1);
}

// A key, or (the survey on the cell) USB power back: a light sleep on USB power stops this chip's USB port until the next restart,
// which is what happened to the first run (16 November: the cable went back in during the last sleep test).
static bool keyDown() {
  if (!digitalRead(PIN_BTN_A) || !digitalRead(PIN_BTN_C))
    stoppedByKey = true;
  if (cellOnly && (pmuRead(0x00) & 0x20))
    stoppedByKey = usbCameBack = true;
  return stoppedByKey;
}

// One phase: the average cell voltage in microvolts over SAMPLE_MS, after `settleMs` in the new state.
static int32_t phase(Mode mode, uint32_t settleMs) {
  const int64_t start = esp_timer_get_time(), from = start + (int64_t)settleMs * 1000, until = from + (int64_t)SAMPLE_MS * 1000;
  int64_t sum = 0;
  int count = 0, last = -1;
  while (esp_timer_get_time() < until && !keyDown()) {
    if (mode == MODE_ASLEEP) {  // the reading right after each wake-up is one the power chip took while this chip slept
      esp_sleep_enable_timer_wakeup(SLEEP_SLICE_US);
      esp_light_sleep_start();
    } else if (mode == MODE_BUSY) {
      const int64_t spinUntil = esp_timer_get_time() + (int64_t)(SAMPLE_EVERY_MS - 1) * 1000;
      while (esp_timer_get_time() < spinUntil) {
      }
      delay(1);  // the idle task gets its turn: the watchdog watches it
    } else {
      delay(SAMPLE_EVERY_MS);
    }
    const int mv = cellMillivolts();
    if (esp_timer_get_time() >= from) {
      sum += mv;
      count++;
      readings++;
      if (last >= 0 && mv != last)
        readingChanges++;
      last = mv;
    }
  }
  return count ? (int32_t)(sum * 1000 / count) : 0;
}

// Switches `set` (or changes what this task does: `modeOn`) on and off and says how far the cell's voltage moved with it on.
static void test(const char *name, void (*set)(bool), Mode modeOn, uint32_t settleMs = SETTLE_MS) {
  if (stoppedByKey)
    return;
  int32_t base[PAIRS + 1], on[PAIRS];
  for (int i = 0; i <= PAIRS && !stoppedByKey; i++) {
    if (set)
      set(false);
    base[i] = phase(MODE_IDLE, settleMs);
    if (i == PAIRS || stoppedByKey)
      break;
    if (set)
      set(true);
    on[i] = phase(modeOn, settleMs);
  }
  if (set)
    set(false);
  if (stoppedByKey) {
    say("%s: stopped (%s)\n", name, usbCameBack ? "USB power came back" : "a key");
    return;
  }
  int64_t sum = 0, squares = 0;
  for (int i = 0; i < PAIRS; i++) {
    const int64_t d = on[i] - ((int64_t)base[i] + base[i + 1]) / 2;
    sum += d;
    squares += d * d;
  }
  const int64_t mean = sum / PAIRS, variance = (squares - sum * sum / PAIRS) / (PAIRS - 1);
  const int32_t error = (int32_t)sqrtf((float)(variance > 0 ? variance : 0) / PAIRS);
  say("%s: %+d uV (+-%d) with it on; cell %d mV\n", name, (int)mean, (int)error, (int)(base[PAIRS] / 1000));
}

static void setFast(bool on) {
  setCpuFrequencyMhz(on ? 240 : 80);
}
static void setTouch(bool on) {
  inputTouchOn(on);
}
static void setSound(bool on) {  // the amplifier stays off either way
  if (on)
    boardAudioResume();
  else
    boardAudioStandby();
}
static void setPanel(bool on) {
  if (on) {
    gfx->displayOn();
    gfx->fillScreen(RGB565_BLACK);
  } else {
    gfx->displayOff();
  }
}
static uint8_t chargerWas = 0;
static void setCharging(bool on) {
  pmuWrite(REG_CHARGER, on ? (chargerWas | 0x02) : (chargerWas & ~0x02));
}

static void start(const char *what) {
  resultLength = 0;
  stoppedByKey = usbCameBack = cellOnly = false;
  readings = readingChanges = 0;
  timeval tv;
  gettimeofday(&tv, nullptr);
  const BatteryStatus b = pmuReadBattery();
  say("[survey] %s; board time %u s, cell %d%% %u mV, %s\n", what, (unsigned)tv.tv_sec, (int)b.percent, (unsigned)b.millivolts,
      b.charging ? "charging" : b.vbus ? "on USB power" : "on the cell");
}

static void dumpChip(const char *name, uint8_t address, uint8_t from, uint8_t to) {
  Serial.printf("[survey] %s (%02x) from %02x:", name, address, from);
  for (int reg = from; reg <= to; reg++) {
    const int value = chipRead(address, (uint8_t)reg);
    if (value < 0)
      Serial.print(" --");
    else
      Serial.printf(" %02x", value);
  }
  Serial.println();
}

static void dump() {
  dumpChip("power chip status", PMU_I2C_ADDRESS, 0x00, 0x02);
  dumpChip("power chip limits and charger switch", PMU_I2C_ADDRESS, 0x10, 0x1A);
  dumpChip("power chip measuring", PMU_I2C_ADDRESS, 0x30, 0x30);
  dumpChip("power chip temperature pin", PMU_I2C_ADDRESS, 0x50, 0x50);
  dumpChip("power chip charger", PMU_I2C_ADDRESS, 0x61, 0x6A);
  dumpChip("power chip supplies on/off and mode", PMU_I2C_ADDRESS, 0x80, 0x84);
  dumpChip("power chip small supplies on/off and volts", PMU_I2C_ADDRESS, 0x90, 0x9A);
  dumpChip("microphone chip", MICROPHONE_CHIP, 0x00, 0x0D);
  dumpChip("microphone chip analogue", MICROPHONE_CHIP, 0x40, 0x4C);
  dumpChip("motion sensor", MOTION_CHIP, 0x00, 0x0A);
  dumpChip("clock chip", CLOCK_CHIP, 0x00, 0x03);
  uint8_t sound[0x46];
  const int n = boardAudioReadRegisters(sound, sizeof sound);
  Serial.printf("[survey] sound chip from 00 (%d read):", n);
  for (int i = 0; i < n; i++)
    Serial.printf(" %02x", sound[i]);
  Serial.println();
}

static void chargeStep() {
  start("charger off and on");
  const BatteryStatus b = pmuReadBattery();
  if (!b.vbus || !b.present) {
    say("[survey] not run: this needs USB power and a cell\n");
    return;
  }
  chargerWas = pmuRead(REG_CHARGER);
  say("[survey] charger switch %02x, charge current setting %02x, input limit %02x, state %02x\n", chargerWas, pmuRead(0x62), pmuRead(0x16),
      pmuRead(0x01));
  test("charging", setCharging, MODE_IDLE, CHARGE_SETTLE_MS);
  pmuWrite(REG_CHARGER, chargerWas | 0x02);
  delay(CHARGE_SETTLE_MS);
  const uint8_t state = pmuRead(0x01);
  pmuWrite(REG_CHARGER, chargerWas);
  say("[survey] state while charging %02x (low 3 bits: 2 constant current, 3 constant voltage, 4 full); charger switch back to %02x\n", state,
      pmuRead(REG_CHARGER));
}

// The cell's voltage every 100 ms, the last 45 s of it: what it did just before the cable was pulled or put back.
constexpr int RING = 450, RING_MS = 100;
constexpr int STEP_FIT = 200;                           // the line through the last 20 s before the step...
constexpr uint32_t STEP_SETTLE_MS = 2000, STEP_SAMPLE_MS = 4000;  // ...against the average of 4 s, from 2 s after it
static int16_t ring[RING];
static int ringCount = 0;

static bool usbPower() {
  return (pmuRead(0x00) & 0x20) != 0;
}

// Samples until USB power is `wanted` (twice in a row), a key, or `timeoutMs`. Returns the seconds it took, -1 if it did not happen.
static int waitForUsb(bool wanted, uint32_t timeoutMs) {
  const uint32_t t0 = millis();
  int agreed = 0;
  ringCount = 0;
  while (millis() - t0 < timeoutMs) {
    if (!digitalRead(PIN_BTN_A) || !digitalRead(PIN_BTN_C)) {
      stoppedByKey = true;
      return -1;
    }
    delay(RING_MS);
    agreed = usbPower() == wanted ? agreed + 1 : 0;
    if (agreed >= 2)
      return (int)((millis() - t0) / 1000);
    if (!agreed) {  // (the reading taken as the cable moved is left out)
      if (ringCount == RING) {
        memmove(ring, ring + 1, sizeof(int16_t) * (RING - 1));
        ringCount--;
      }
      ring[ringCount++] = (int16_t)cellMillivolts();
    }
  }
  return -1;
}

// The step in the cell's voltage across a cable change that waitForUsb() has just seen: the cell goes from carrying nothing (USB
// power feeds the board, the charger is off) to carrying all of it, or back. So this one is the board's whole draw, not a difference.
static void usbStep(const char *name, int waitedS) {
  const int n = ringCount < STEP_FIT ? ringCount : STEP_FIT;
  if (n < 20) {
    say("%s: too few readings before it (%d)\n", name, n);
    return;
  }
  // Least squares over the last n readings, time in samples with 0 at the last one.
  double sumT = 0, sumV = 0, sumTT = 0, sumTV = 0;
  for (int i = 0; i < n; i++) {
    const double t = (double)(i - (n - 1)), v = ring[ringCount - n + i];
    sumT += t;
    sumV += v;
    sumTT += t * t;
    sumTV += t * v;
  }
  const double slope = (n * sumTV - sumT * sumV) / (n * sumTT - sumT * sumT), level = (sumV - slope * sumT) / n;  // mV per sample, mV at t = 0
  delay(STEP_SETTLE_MS);
  int64_t sum = 0;
  int count = 0;
  const uint32_t t0 = millis();
  while (millis() - t0 < STEP_SAMPLE_MS) {
    delay(RING_MS);
    sum += cellMillivolts();
    count++;
  }
  // The middle of the sampling, in samples after the last reading before the step (two readings were spent seeing the change).
  const double middle = 2 + (STEP_SETTLE_MS + STEP_SAMPLE_MS / 2) / (double)RING_MS;
  const double expected = level + slope * middle, after = (double)sum / count;
  say("%s: %+d uV (the cell was drifting %+d uV/s; %d s waited, %d readings in the line)\n", name, (int)((after - expected) * 1000),
      (int)(slope * 1000 * (1000 / RING_MS)), waitedS, n);
}

static uint8_t motionWas = 0;
static void setMotion(bool on) {  // CTRL1 bit 0: the sensor's own oscillator off
  Wire.beginTransmission(MOTION_CHIP);
  Wire.write(0x02);
  Wire.write(on ? motionWas : (uint8_t)(motionWas | 0x01));
  Wire.endTransmission();
}

// The microphone chip (ES7210): boardMicOff() at start powers its channels down; its driver's full stop also switches its clocks off
// (register 01 = 7F) and its analogue side down (40 = C0). `asFound` false is that full stop.
static uint8_t micClockWas = 0, micAnalogWas = 0;
static void micWrite(uint8_t reg, uint8_t value) {
  Wire.beginTransmission(MICROPHONE_CHIP);
  Wire.write(reg);
  Wire.write(value);
  Wire.endTransmission();
}
static void setMic(bool asFound) {
  micWrite(0x01, asFound ? micClockWas : 0x7F);
  micWrite(0x40, asFound ? micAnalogWas : 0xC0);
}

// 45 s of the cell's voltage while the panel asks for the card to be taken out (or put back): the largest step in it, between the
// averages of 2.5 s either side of each moment, and when. Nothing reads the card meanwhile (the caller of the survey waits).
static bool cardWasOut = false;
static void cardStep(const char *name, const char *message) {
  gfx->fillScreen(RGB565_BLACK);
  screenMessage(message);
  for (ringCount = 0; ringCount < RING; ringCount++) {
    delay(RING_MS);
    ring[ringCount] = (int16_t)cellMillivolts();
  }
  constexpr int SIDE = 25, GAP = 5;
  int32_t best = 0;
  int bestAt = 0;
  for (int k = SIDE + GAP; k <= RING - SIDE - GAP; k++) {
    int32_t before = 0, after = 0;
    for (int i = 0; i < SIDE; i++) {
      before += ring[k - GAP - SIDE + i];
      after += ring[k + GAP + i];
    }
    const int32_t step = (after - before) * 1000 / SIDE;
    if (abs(step) > abs(best)) {
      best = step;
      bestAt = k;
    }
  }
  int32_t first = 0, last = 0;
  for (int i = 0; i < 30; i++) {
    first += ring[i];
    last += ring[RING - 30 + i];
  }
  say("%s: largest step %+d uV at %d.%d s; the last 3 s against the first 3 s %+d uV; cell %d mV\n", name, (int)best, bestAt / 10, bestAt % 10,
      (int)((last - first) * 1000 / 30), (int)(last / 30));
}

bool surveyCardWasOut() {
  const bool was = cardWasOut;
  cardWasOut = false;
  return was;
}

// Starts on USB power with the toy off (serial Y): the charger off, then it waits for the cable to be pulled. That step is the
// board's whole draw at rest; the tests after it are each part's share. It ends by waiting for the cable to come back.
static void run() {
  start("power survey 2");
  const BatteryStatus b = pmuReadBattery();
  if (!b.vbus || !b.present) {
    say("[survey] not run: start it on USB power with a cell fitted\n");
    return;
  }
  chargerWas = pmuRead(REG_CHARGER);
  pmuWrite(REG_CHARGER, chargerWas & ~0x02);  // the cell carries nothing now: its voltage settles (give it two minutes or more)
  say("[survey] charger off (switch %02x to %02x); waiting for the cable to be pulled\n", chargerWas, pmuRead(REG_CHARGER));
  const int waited = waitForUsb(false, 15 * 60 * 1000);
  if (waited < 0) {
    pmuWrite(REG_CHARGER, chargerWas);
    say("[survey] the cable was not pulled (%s); charger switch back to %02x\n", stoppedByKey ? "a key" : "15 minutes", pmuRead(REG_CHARGER));
    return;
  }
  // As found: the toy off, 80 MHz, the panel in its sleep, the touch chip asleep, the sound chip in standby, the amplifier off.
  usbStep("cable pulled, the board at rest and awake at 80 MHz", waited);
  cellOnly = true;
  // (Measured in the earlier runs and left out now: panel on and black, light sleep, the motion sensor's oscillator, the touch and
  // sound chips, the clock speeds: setPanel, setMotion, setTouch, setSound, setFast and MODE_ASLEEP / MODE_BUSY are theirs.)
  micClockWas = (uint8_t)chipRead(MICROPHONE_CHIP, 0x01);
  micAnalogWas = (uint8_t)chipRead(MICROPHONE_CHIP, 0x40);
  test("microphone chip as found (against fully shut down)", setMic, MODE_IDLE);
  setMic(true);
  cellOnly = false;
  say("[survey] tests done%s; the cell's reading changed %u times in %u readings\n",
      usbCameBack ? " (stopped: USB power came back)" : stoppedByKey ? " (stopped by a key)" : "", (unsigned)readingChanges, (unsigned)readings);
  // The sign that the cable can go back in; the step as it does is the board's draw once more, this time with the panel lit.
  gfx->displayOn();
  if (!stoppedByKey) {  // the card has no power switch: its share is the step as the owner takes it out and puts it back
    cardStep("card taken out", "Take the card out now");
    cardWasOut = true;
    cardStep("card put back", "Put the card back in now");
  }
  gfx->fillScreen(RGB565_BLACK);
  screenMessage(stoppedByKey && !usbCameBack ? "Power test stopped" : "Power test done: plug in");
  stoppedByKey = false;
  const int back = usbCameBack ? -1 : waitForUsb(true, 5 * 60 * 1000);
  if (back >= 0)
    usbStep("cable back, the panel on with one line of text", back);
  gfx->fillScreen(RGB565_BLACK);
  gfx->displayOff();
  pmuWrite(REG_CHARGER, chargerWas);
  say("[survey] charger switch back to %02x\n", pmuRead(REG_CHARGER));
}

// At every start, before the renderer task runs: a survey cut short by a restart must not leave the charger off.
void surveyChargerOn() {
  const uint8_t now = pmuRead(REG_CHARGER);
  if (!(now & 0x02)) {
    pmuWrite(REG_CHARGER, now | 0x02);
    Serial.printf("[survey] the charger was found switched off (%02x): on again (%02x)\n", now, pmuRead(REG_CHARGER));
  }
}

static void setCard(bool asLeft) {
  if (asLeft)
    pixFlashCardTouch();
  else
    pixFlashCardRest();
}

// On USB power, nobody needed: with the charger off, all the board draws comes down the cable, and the USB supply's voltage at the
// power chip sags with it (the cable's and the port's resistance: not known, so the 240 MHz step is run too, 7 mA at the cell).
static void usbTests() {
  start("tests on USB power (its voltage as the gauge)");
  const BatteryStatus b = pmuReadBattery();
  if (!b.vbus) {
    say("[survey] not run: this needs USB power\n");
    return;
  }
  chargerWas = pmuRead(REG_CHARGER);
  const uint8_t measuringWas = pmuRead(0x30);
  pmuWrite(REG_CHARGER, chargerWas & ~0x02);
  pmuWrite(0x30, measuringWas | 0x04);  // the USB supply's voltage is measured too
  gaugeReg = 0x38;
  delay(3000);
  test("240 MHz idle (against 80 MHz idle)", setFast, MODE_IDLE);
  test("card as the library leaves it after a read (against rested with idle clocks)", setCard, MODE_IDLE);
  test("240 MHz idle again", setFast, MODE_IDLE);
  gaugeReg = 0x34;
  pmuWrite(0x30, measuringWas);
  pmuWrite(REG_CHARGER, chargerWas);
  say("[survey] done%s; the reading changed %u times in %u readings; charger switch back to %02x\n", stoppedByKey ? " (stopped by a key)" : "",
      (unsigned)readingChanges, (unsigned)readings, pmuRead(REG_CHARGER));
}

void surveyJob(int job) {
  if (job == SURVEY_USB)
    usbTests();
  else if (job == SURVEY_DUMP)
    dump();
  else if (job == SURVEY_CHARGE)
    chargeStep();
  else if (job == SURVEY_RUN)
    run();
}

void surveyRefused() {
  start("power survey");
  say("[survey] not run: the toy was on\n");
}

void surveySave() {
  if (resultSaved || !resultLength || pixFlashFailed())
    return;
  pixFlashLock();
  File f = SD.open(RESULT_PATH, FILE_APPEND);
  if (f) {
    f.write((const uint8_t *)result, (size_t)resultLength);
    f.close();
    resultSaved = true;
  }
  pixFlashUnlock();
}

void surveyPrint() {
  Serial.setTxTimeoutMs(200);
  if (resultLength) {
    Serial.println("[survey] the last run:");
    Serial.write((const uint8_t *)result, (size_t)resultLength);
  } else {
    pixFlashLock();
    File f = SD.open(RESULT_PATH, FILE_READ);
    if (f) {
      Serial.printf("[survey] nothing run since this start; %s, %u bytes:\n", RESULT_PATH, (unsigned)f.size());
      uint8_t bytes[256];
      for (;;) {
        const int n = f.read(bytes, sizeof bytes);
        if (n <= 0)
          break;
        Serial.write(bytes, n);
      }
      f.close();
    } else {
      Serial.println("[survey] nothing run yet");
    }
    pixFlashUnlock();
  }
  Serial.println("[survey] end");
  Serial.setTxTimeoutMs(0);
}
