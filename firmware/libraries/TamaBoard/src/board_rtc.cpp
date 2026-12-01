#include "board_rtc.h"

#include <Preferences.h>
#include <Wire.h>
#include <sys/time.h>
#include <time.h>

#include "board_pins.h"

#ifndef TAMA_BOARD_DEVKIT

namespace {
constexpr uint8_t RTC_ADDR = 0x51;
constexpr uint8_t REG_CONTROL1 = 0x00;  // bit 5 STOP, bit 1 12/24 hour mode
constexpr uint8_t REG_SECONDS = 0x04;   // bit 7 OS: the oscillator stopped (power was lost), time not trustworthy
constexpr const char *NVS_NAMESPACE = "tama";

uint8_t bcd(uint8_t v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }
uint8_t unbcd(uint8_t v) { return (uint8_t)((v >> 4) * 10 + (v & 0x0F)); }

bool readRegs(uint8_t first, uint8_t *out, uint8_t count) {
  Wire.beginTransmission(RTC_ADDR);
  Wire.write(first);
  if (Wire.endTransmission(false) != 0)
    return false;
  if (Wire.requestFrom(RTC_ADDR, count) != count)
    return false;
  for (uint8_t i = 0; i < count; i++)
    out[i] = Wire.read();
  return true;
}

bool writeRegs(uint8_t first, const uint8_t *data, uint8_t count) {
  Wire.beginTransmission(RTC_ADDR);
  Wire.write(first);
  for (uint8_t i = 0; i < count; i++)
    Wire.write(data[i]);
  return Wire.endTransmission() == 0;
}

bool markerSet() {
  Preferences nvs;
  const bool set = nvs.begin(NVS_NAMESPACE, true) && nvs.getUChar("rtcset", 0) != 0;
  nvs.end();
  return set;
}

void setMarker() {
  Preferences nvs;
  if (nvs.begin(NVS_NAMESPACE, false))
    nvs.putUChar("rtcset", 1);
  nvs.end();
}
}  // namespace

bool boardRtcPresent() {
  uint8_t c;
  return readRegs(REG_CONTROL1, &c, 1);
}

bool boardRtcValid() {
  uint8_t s;
  return markerSet() && readRegs(REG_SECONDS, &s, 1) && !(s & 0x80);
}

bool boardRtcRead(BoardTime *t) {
  uint8_t r[7];
  if (!readRegs(REG_SECONDS, r, 7))
    return false;
  t->second = unbcd(r[0] & 0x7F);
  t->minute = unbcd(r[1] & 0x7F);
  t->hour = unbcd(r[2] & 0x3F);
  t->day = unbcd(r[3] & 0x3F);
  t->month = unbcd(r[5] & 0x1F);
  t->year = (uint16_t)(2000 + unbcd(r[6]));
  return true;
}

bool boardRtcWrite(const BoardTime &t) {
  if (!boardTimeFieldsOk(t))
    return false;
  uint8_t control;
  if (!readRegs(REG_CONTROL1, &control, 1))
    return false;
  control &= (uint8_t) ~((1 << 5) | (1 << 1));  // running, 24 hour mode
  if (!writeRegs(REG_CONTROL1, &control, 1))
    return false;
  const uint32_t days = boardTimeToEpoch(t) / 86400;
  const uint8_t weekday = (uint8_t)((days + 4) % 7);  // 1970-01-01 was a Thursday; the chip counts 0 = Sunday
  const uint8_t r[7] = {bcd(t.second), bcd(t.minute), bcd(t.hour), bcd(t.day), weekday, bcd(t.month), bcd((uint8_t)(t.year - 2000))};
  if (!writeRegs(REG_SECONDS, r, 7))
    return false;
  setMarker();
  boardSetSystemClock();  // the time was just set: the files written from now on get it
  return true;
}

void boardRtcDump() {
  uint8_t r[16];
  if (!readRegs(0x00, r, 16)) {
    Serial.println("[rtc] no answer at 0x51");
    return;
  }
  Serial.print("[rtc] regs 00..0F:");
  for (int i = 0; i < 16; i++)
    Serial.printf(" %02x", r[i]);
  Serial.println();
}

#else  // TAMA_BOARD_DEVKIT: no RTC

bool boardRtcPresent() { return false; }
bool boardRtcValid() { return false; }
bool boardRtcRead(BoardTime *) { return false; }
bool boardRtcWrite(const BoardTime &) { return false; }
void boardRtcDump() { Serial.println("[rtc] this board has none"); }

#endif

// ---- date arithmetic (proleptic Gregorian, no time zone) -----------------------------------------------------------------

int boardTimeDaysInMonth(int year, int month) {
  static const uint8_t days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
  return days[(month - 1) % 12] + (month == 2 && leap ? 1 : 0);
}

bool boardTimeFieldsOk(const BoardTime &t) {
  return t.year >= 2000 && t.year <= 2099 && t.month >= 1 && t.month <= 12 && t.day >= 1 && t.day <= boardTimeDaysInMonth(t.year, t.month) &&
         t.hour < 24 && t.minute < 60 && t.second < 60;
}

static int32_t daysFromCivil(int y, int m, int d) {  // days since 1970-01-01
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int)doe - 719468;
}

uint32_t boardTimeToEpoch(const BoardTime &t) {
  return (uint32_t)daysFromCivil(t.year, t.month, t.day) * 86400u + t.hour * 3600u + t.minute * 60u + t.second;
}

void boardTimeFromEpoch(uint32_t epoch, BoardTime *t) {
  int32_t z = (int32_t)(epoch / 86400) + 719468;
  const uint32_t secs = epoch % 86400;
  const int era = (z >= 0 ? z : z - 146096) / 146097;
  const unsigned doe = (unsigned)(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const int y = (int)yoe + era * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  const unsigned d = doy - (153 * mp + 2) / 5 + 1;
  const unsigned m = mp < 10 ? mp + 3 : mp - 9;
  t->year = (uint16_t)(y + (m <= 2));
  t->month = (uint8_t)m;
  t->day = (uint8_t)d;
  t->hour = (uint8_t)(secs / 3600);
  t->minute = (uint8_t)(secs / 60 % 60);
  t->second = (uint8_t)(secs % 60);
}

uint32_t boardTimeEpoch() {
  BoardTime t;
  return boardRtcValid() && boardRtcRead(&t) && boardTimeFieldsOk(t) ? boardTimeToEpoch(t) : 0;
}

void boardSetSystemClock() {
  const uint32_t epoch = boardTimeEpoch();
  if (!epoch)
    return;  // no board time yet (never set, or no clock chip): the files keep the card's 1980 date, as before
  setenv("TZ", "UTC0", 1);  // the board time is local time as entered: the program's clock counts it as it is
  tzset();
  const struct timeval now = {(time_t)epoch, 0};
  const int result = settimeofday(&now, nullptr);
  Serial.printf("[time] program clock set to %u: %s, time() now %ld%c", (unsigned)epoch, result == 0 ? "ok" : "FAILED", (long)time(nullptr), 10);
}
