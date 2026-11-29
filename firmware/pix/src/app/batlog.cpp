#include "batlog.h"

#include <Preferences.h>
#include <SD.h>
#include <TamaBoard.h>
#include <sys/time.h>

#include "game.h"
#include "menu.h"
#include "pixflash.h"
#include "screen.h"

constexpr const char *LOG_PATH = "/pix_battery.csv", *LOG_OLD_PATH = "/pix_battery_old.csv";
constexpr int64_t SAMPLE_US = 5 * 60 * 1000000LL;
constexpr int64_t FIRST_SAMPLE_US = 20 * 1000000LL;  // the power chip has been read a few times by then
constexpr size_t LOG_MAX_BYTES = 400 * 1024;         // then the file becomes the "old" one (about four weeks each)
constexpr int64_t RETRY_US = 60 * 1000000LL;
constexpr int WAITING_MAX = 36;                     // three hours of the toy switched on without a break

struct Line {
  uint32_t wallS, upS;
  int8_t percent;
  char power;  // B on the cell, U on USB power, C on USB power and charging, N no cell fitted
  uint16_t millivolts, onS, asleepS, slowS;
  uint8_t brightness, game;
  int8_t reset;  // >= 0: the line of a start, with the reset reason
};

static Line waiting[WAITING_MAX];
static int waitingCount = 0;
static int64_t lastSampleUs = 0, lastPollUs = 0, onUs = 0;
static uint64_t lastAsleepUs = 0, lastSlowUs = 0;
static bool started = false;
extern Preferences prefs;  // pix.ino
constexpr const char *LOG_KEY = "pxbatlog";

static Line lineNow(int64_t now, uint64_t asleepUs, uint64_t slowUs) {
  const BatteryStatus b = screenBattery();
  timeval tv;
  gettimeofday(&tv, nullptr);
  Line l = {};
  l.wallS = (uint32_t)tv.tv_sec;
  l.upS = (uint32_t)(now / 1000000);
  l.percent = b.percent;
  l.power = !b.present ? 'N' : b.charging ? 'C' : b.vbus ? 'U' : 'B';
  l.millivolts = b.millivolts;
  l.onS = (uint16_t)(onUs / 1000000);
  l.asleepS = (uint16_t)((asleepUs - lastAsleepUs) / 1000000);
  l.slowS = (uint16_t)((slowUs - lastSlowUs) / 1000000);
  l.brightness = (uint8_t)menuBrightness();
  l.game = (uint8_t)gameIndex();
  l.reset = -1;
  return l;
}

static void keep(const Line &l) {
  if (waitingCount == WAITING_MAX) {  // full (the toy on for hours): the oldest goes
    memmove(waiting, waiting + 1, sizeof(Line) * (WAITING_MAX - 1));
    waitingCount--;
  }
  waiting[waitingCount++] = l;
}

// The waiting lines onto the card. With the toy off only: nothing of it runs while the card is busy here.
static void writeOut() {
  static int64_t triedUs = 0;
  const int64_t now = esp_timer_get_time();
  if (!waitingCount || pixFlashFailed() || (triedUs && now - triedUs < RETRY_US))
    return;
  triedUs = now;  // a card that will not open the file is asked again a minute later, not on every pass
  pixFlashLock();
  File f = SD.open(LOG_PATH, FILE_APPEND);
  if (f && f.size() > LOG_MAX_BYTES) {
    f.close();
    SD.remove(LOG_OLD_PATH);
    SD.rename(LOG_PATH, LOG_OLD_PATH);
    f = SD.open(LOG_PATH, FILE_APPEND);
  }
  if (f) {
    if (f.size() == 0)
      f.print("wall_s,up_s,percent,mv,power,toy_on_s,asleep_s,slow_s,brightness,game,note\n");
    for (int i = 0; i < waitingCount; i++) {
      const Line &l = waiting[i];
      char note[24] = "";
      if (l.reset >= 0)
        snprintf(note, sizeof note, "start (reset %d)", (int)l.reset);
      f.printf("%u,%u,%d,%u,%c,%u,%u,%u,%u,%u,%s\n", (unsigned)l.wallS, (unsigned)l.upS, (int)l.percent, (unsigned)l.millivolts, l.power,
               (unsigned)l.onS, (unsigned)l.asleepS, (unsigned)l.slowS, (unsigned)l.brightness, (unsigned)l.game, note);
    }
    f.close();
    waitingCount = 0;
  }
  pixFlashUnlock();
}

// Off unless asked for (28 November: it had been running since the battery tests, a card write every few minutes): serial L1 turns it
// on and L0 off again (kept in NVS); L alone prints the file.
void batlogBegin() {
  started = prefs.getBool(LOG_KEY, false);
}

void batlogSet(bool on) {
  prefs.putBool(LOG_KEY, on);
  started = on;
  if (on)
    lastSampleUs = 0;  // a start line first
  Serial.printf("[batlog] %s\n", on ? "on: a line every 5 minutes to /pix_battery.csv" : "off");
}

void batlogPoll(bool toyOn, uint64_t asleepUs, uint64_t slowUs) {
  if (!started)
    return;
  const int64_t now = esp_timer_get_time();
  if (toyOn && lastPollUs)
    onUs += now - lastPollUs;
  lastPollUs = now;
  if (!lastSampleUs) {  // the first line of this run: the start
    if (now < FIRST_SAMPLE_US)
      return;
    Line l = lineNow(now, asleepUs, slowUs);
    l.reset = (int8_t)esp_reset_reason();
    keep(l);
  } else if (now - lastSampleUs >= SAMPLE_US) {
    keep(lineNow(now, asleepUs, slowUs));
  } else {
    if (!toyOn)
      writeOut();
    return;
  }
  lastSampleUs = now;
  lastAsleepUs = asleepUs;
  lastSlowUs = slowUs;
  onUs = 0;
  if (!toyOn)
    writeOut();
}

void batlogPrint() {
  Serial.setTxTimeoutMs(200);  // asked for: every line of it
  Serial.printf("[batlog] %d lines wait in memory (written once the toy is off)\n", waitingCount);
  for (const char *path : {LOG_OLD_PATH, LOG_PATH}) {
    pixFlashLock();
    File f = SD.open(path, FILE_READ);
    if (f) {
      Serial.printf("[batlog] %s, %u bytes\n", path, (unsigned)f.size());
      uint8_t bytes[256];
      for (;;) {
        const int n = f.read(bytes, sizeof bytes);
        if (n <= 0)
          break;
        Serial.write(bytes, n);
      }
      f.close();
    }
    pixFlashUnlock();
  }
  Serial.println("[batlog] end");
  Serial.setTxTimeoutMs(0);
}
