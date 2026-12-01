#include "shake.h"

#include <Arduino.h>
#include <SD.h>
#include <Wire.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <math.h>

#include "app.h"
#include "audio.h"
#include "bezel.h"
#include "display.h"
#include "game.h"
#include "layout.h"
#include <esp_rom_crc.h>
#define PNG_WRITER_IMPLEMENTATION
#include "png_writer.h"

namespace {

// ---- the sensor: QMI8658, accelerometer only -------------------------------------------------------------------------------------
constexpr uint8_t ADDRESS = 0x6B;
constexpr uint8_t REG_WHO_AM_I = 0x00, REG_CTRL1 = 0x02, REG_CTRL2 = 0x03, REG_CTRL7 = 0x08, REG_AX_L = 0x35;
constexpr uint8_t WHO_AM_I = 0x05;
constexpr uint8_t CTRL1_AUTO_INCREMENT = 0x40;     // little-endian data, register address steps on by itself
constexpr uint8_t CTRL2_8G_62HZ = (2 << 4) | 0x07;  // +-8 g, 62.5 readings a second
constexpr float LSB_PER_G = 4096.0f;                // at +-8 g

// A shake: the strength (all three axes together, in g) goes above PEAK_G and back under CALM_G, PEAKS_NEEDED times within WINDOW_MS.
// Walking, a bag or a tap on the keys stays well under 2.5 g; shaking hard by hand goes over 3.
constexpr float PEAK_G = 2.5f, CALM_G = 1.6f;
// Two (the owner, 30 November: four was too many). Measured on COM6: a hard shake by hand peaks at 2.5-5.4 g, a few times a second.
constexpr int PEAKS_NEEDED = 2;
constexpr uint32_t WINDOW_MS = 1000, READ_EVERY_MS = 16, COOLDOWN_MS = 3000;

enum class Chip : uint8_t { Unknown, Missing, Asleep, Awake };
Chip chip = Chip::Unknown;
uint32_t lastReadMs = 0, peakTimes[PEAKS_NEEDED] = {}, cooldownUntil = 0;
int peakCount = 0;
bool aboveNow = false;
float strongest = 0;  // the strongest reading of the shake, for the log

bool writeRegister(uint8_t reg, uint8_t value) {
  Wire.beginTransmission(ADDRESS);
  Wire.write(reg);
  Wire.write(value);
  return Wire.endTransmission() == 0;
}

bool readRegisters(uint8_t reg, uint8_t *out, uint8_t n) {
  Wire.beginTransmission(ADDRESS);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0)
    return false;
  if (Wire.requestFrom(ADDRESS, n) != n)
    return false;
  for (uint8_t i = 0; i < n; i++)
    out[i] = Wire.read();
  return true;
}

// The chip, once: there and answering as a QMI8658, set up, left asleep (shakeStep wakes it with the screen)
bool chipFound() {
  if (chip != Chip::Unknown)
    return chip != Chip::Missing;
  uint8_t id = 0;
  if (!readRegisters(REG_WHO_AM_I, &id, 1) || id != WHO_AM_I || !writeRegister(REG_CTRL1, CTRL1_AUTO_INCREMENT) ||
      !writeRegister(REG_CTRL2, CTRL2_8G_62HZ) || !writeRegister(REG_CTRL7, 0)) {
    chip = Chip::Missing;
    Serial.printf("[shake] no motion sensor (id %02x): shake for a screenshot is off\n", id);
    return false;
  }
  chip = Chip::Asleep;
  Serial.println("[shake] motion sensor QMI8658 found: shake hard for a screenshot");
  return true;
}

void setAwake(bool awake) {
  if (chip == (awake ? Chip::Awake : Chip::Asleep))
    return;
  writeRegister(REG_CTRL7, awake ? 0x01 : 0x00);  // the accelerometer on / off (off: a few microamps)
  chip = awake ? Chip::Awake : Chip::Asleep;
  peakCount = 0;
  aboveNow = false;
}

bool readStrength(float *g) {
  uint8_t raw[6];
  if (!readRegisters(REG_AX_L, raw, 6))
    return false;
  const float x = (int16_t)(raw[0] | raw[1] << 8) / LSB_PER_G, y = (int16_t)(raw[2] | raw[3] << 8) / LSB_PER_G,
              z = (int16_t)(raw[4] | raw[5] << 8) / LSB_PER_G;
  *g = sqrtf(x * x + y * y + z * z);
  return true;
}

// ---- the screenshot: the picture area caught on its next push, then written out as a PNG a few rows per pass ------------
enum class Shot : uint8_t { Idle, Catching, Writing };
Shot shot = Shot::Idle;
uint16_t *picture = nullptr;  // LCD_PX x LCD_PX, RGB565, in PSRAM (kept for the next one)
uint32_t catchStartMs = 0;
File out;
int rowsLeft = 0;
char path[40];
// A little at a time: rows for up to WRITE_BUDGET_US, then at least WRITE_GAP_MS for the game. 32 rows (37 KB) a pass held the game up
// for about 0.6 s in all, and its sound with it: a note stuck on, then silence (the owner's video, 30 November). Saving now takes about
// a second and a half, with the game running all through.
constexpr uint32_t WRITE_BUDGET_US = 2000, WRITE_GAP_MS = 8;
uint32_t nextWriteMs = 0, saveStartMs = 0, longestStepUs = 0;
// PNG (the owner, 30 November: a BMP was 442 KB, the same picture as a PNG ~10-30 KB): png_writer.h packs a row at a time
constexpr size_t PNG_OUT_BYTES = 16384;
PngWriter png;
uint8_t pngPrevious[LCD_PX * 3];
uint8_t *pngOut = nullptr;  // PSRAM, kept
uint32_t pngCrc(uint32_t crc, const uint8_t *data, size_t n) {
  return esp_rom_crc32_le(crc, data, (uint32_t)n);
}

void startShot(const char *why) {
  if (shot != Shot::Idle)
    return;
  if (!picture)
    picture = (uint16_t *)heap_caps_malloc((size_t)LCD_PX * LCD_PX * 2, MALLOC_CAP_SPIRAM);
  if (!picture) {
    Serial.println("[shake] no memory for a screenshot");
    return;
  }
  Serial.printf("[shake] screenshot (%s)\n", why);
  displayCaptureStart(picture);  // the next push of the picture area copies itself here
  catchStartMs = millis();
  shot = Shot::Catching;
}

// The running game's file name without folder or extension ("/ps_en.bin" -> "ps_en"), only letters, digits, - and _
void gameStem(char *stem, size_t size) {
  const char *name = strrchr(game.path, '/');
  name = name ? name + 1 : game.path;
  size_t n = 0;
  for (; *name && *name != '.' && n + 1 < size; name++)
    if (isalnum((unsigned char)*name) || *name == '-' || *name == '_')
      stem[n++] = *name;
  stem[n] = 0;
  if (!n)
    strlcpy(stem, "screen", size);
}

// /screenshots/<game>_NNNN.png, numbered per game (the owner, 30 November): the first free number, looked for from the last one this
// game used since the board started
bool openFile() {
  if (!SD.exists("/screenshots"))
    SD.mkdir("/screenshots");
  static char lastStem[24] = "";
  static unsigned lastNumber = 0;
  char stem[24];
  gameStem(stem, sizeof stem);
  unsigned number = strcmp(stem, lastStem) ? 0 : lastNumber;
  do {
    number++;
    snprintf(path, sizeof path, "/screenshots/%s_%04u.png", stem, number);
  } while (number < 9999 && SD.exists(path));
  strlcpy(lastStem, stem, sizeof lastStem);
  lastNumber = number;
  if (!pngOut)
    pngOut = (uint8_t *)heap_caps_malloc(PNG_OUT_BYTES, MALLOC_CAP_SPIRAM);
  if (!pngOut)
    return false;
  out = SD.open(path, FILE_WRITE);
  if (!out)
    return false;
  uint8_t header[33];
  const size_t n = pngHeader(header, LCD_PX, LCD_PX, pngCrc);
  pngBegin(&png, LCD_PX, pngPrevious, pngOut, PNG_OUT_BYTES);
  return out.write(header, n) == n;
}

// What the PNG writer has packed so far, as an IDAT chunk
bool flushPng() {
  if (!png.outLen)
    return true;
  uint8_t head[8], tail[4];
  pngChunkHead(head, "IDAT", png.outLen);
  const uint32_t crc = pngChunkCrc("IDAT", png.out, png.outLen, pngCrc);
  tail[0] = (uint8_t)(crc >> 24), tail[1] = (uint8_t)(crc >> 16), tail[2] = (uint8_t)(crc >> 8), tail[3] = (uint8_t)crc;
  const bool ok = out.write(head, 8) == 8 && out.write(png.out, png.outLen) == png.outLen && out.write(tail, 4) == 4;
  png.outLen = 0;
  return ok;
}

void writeSomeRows() {
  static uint8_t line[LCD_PX * 3];
  const int64_t t0 = esp_timer_get_time();
  bool ok = true;
  while (ok && rowsLeft > 0 && esp_timer_get_time() - t0 < WRITE_BUDGET_US) {
    const int r = LCD_PX - rowsLeft;
    const uint16_t *src = picture + (size_t)r * LCD_PX;
    for (int x = 0; x < LCD_PX; x++) {
      const uint16_t c = src[x];
      line[3 * x] = (uint8_t)((c >> 11) << 3 | (c >> 11) >> 2);                    // red
      line[3 * x + 1] = (uint8_t)(((c >> 5) & 0x3F) << 2 | ((c >> 5) & 0x3F) >> 4);  // green
      line[3 * x + 2] = (uint8_t)((c & 0x1F) << 3 | (c & 0x1F) >> 2);              // blue
    }
    pngAddRow(&png, line);
    rowsLeft--;
    if (png.outLen > PNG_OUT_BYTES - 4096)  // a row packs into ~1.3 KB at most: room for the next
      ok = flushPng();
  }
  if (ok && rowsLeft == 0) {
    pngFinish(&png);
    ok = flushPng() && out.write(PNG_IEND, sizeof PNG_IEND) == sizeof PNG_IEND;
  } else if (ok) {
    ok = flushPng();
  }
  if (!ok)
    rowsLeft = -1;
  const uint32_t took = (uint32_t)(esp_timer_get_time() - t0);
  if (took > longestStepUs)
    longestStepUs = took;
}

void shotStep(uint32_t ms) {
  if (shot == Shot::Catching) {
    if (!displayCaptureDone()) {
      if (ms - catchStartMs > 1000) {  // nothing pushed (the screen went dark): give up
        displayCaptureStop();
        shot = Shot::Idle;
        Serial.println("[shake] screenshot NOT taken (no picture came)");
      }
      return;
    }
    displayCaptureStop();
    // The picture is taken: the flash now, as a camera's goes off with the shot (after the ~2 s save it came late, the owner,
    // 30 November). No click: a jingle takes the game's own sound channel and cut the game off. The saving goes on unseen.
    bezelFlash();
    if (!openFile()) {
      Serial.printf("[shake] screenshot NOT saved: could not write %s\n", path);
      if (out)
        out.close();
      shot = Shot::Idle;
      return;
    }
    rowsLeft = LCD_PX;
    shot = Shot::Writing;
    saveStartMs = ms;
    nextWriteMs = ms + WRITE_GAP_MS;
    longestStepUs = 0;
    return;
  }
  if (shot != Shot::Writing || (int32_t)(ms - nextWriteMs) < 0)
    return;
  writeSomeRows();
  nextWriteMs = millis() + WRITE_GAP_MS;
  if (rowsLeft > 0)
    return;
  const bool ok = rowsLeft == 0;
  out.close();
  shot = Shot::Idle;
  Serial.printf("[shake] screenshot %s %s (in %lu ms, longest step %.1f ms)\n", ok ? "saved" : "NOT saved (card write failed)", path,
                (unsigned long)(millis() - saveStartMs), longestStepUs / 1000.0f);
}

// Settings > Shake screenshot: read from NVS once, written when the row changes it
int8_t enabledCache = -1;
bool enabledNow() {
  if (enabledCache < 0)
    enabledCache = prefs.getBool("shakeshot", true) ? 1 : 0;
  return enabledCache == 1;
}

}  // namespace

bool shakeAvailable() {
  return chipFound();
}
bool shakeEnabled() {
  return enabledNow();
}
void shakeSetEnabled(bool on) {
  enabledCache = on ? 1 : 0;
  prefs.putBool("shakeshot", on);
}

void shakeStep(uint32_t ms) {
  shotStep(ms);
  if (!chipFound())
    return;
  setAwake(panelOn() && enabledNow());  // only with the screen on (a dark screen has nothing worth a picture) and the setting on
  if (chip != Chip::Awake || ms - lastReadMs < READ_EVERY_MS)
    return;
  lastReadMs = ms;
  float g;
  if (!readStrength(&g))
    return;
  if (g > strongest)
    strongest = g;
  if (!aboveNow && g > PEAK_G) {
    aboveNow = true;
    for (int i = PEAKS_NEEDED - 1; i > 0; i--)
      peakTimes[i] = peakTimes[i - 1];
    peakTimes[0] = ms;
    if (peakCount < PEAKS_NEEDED)
      peakCount++;
    if (peakCount == PEAKS_NEEDED && ms - peakTimes[PEAKS_NEEDED - 1] <= WINDOW_MS && (int32_t)(ms - cooldownUntil) >= 0) {
      Serial.printf("[shake] shaken: %d peaks in %lu ms, strongest %.1f g\n", PEAKS_NEEDED, (unsigned long)(ms - peakTimes[PEAKS_NEEDED - 1]),
                    strongest);
      cooldownUntil = ms + COOLDOWN_MS;
      peakCount = 0;
      strongest = 0;
      startShot("shaken");
    }
  } else if (aboveNow && g < CALM_G) {
    aboveNow = false;
  }
  // Every strong movement in the log with its strength, for setting PEAK_G from real shakes: a line when one is over (back under 1.3 g)
  static float moveTop = 0;
  if (g > 1.8f && g > moveTop)
    moveTop = g;
  else if (moveTop > 0 && g < 1.3f) {
    Serial.printf("[shake] movement %.1f g%s, %d of %d\n", moveTop, moveTop > PEAK_G ? "" : " (under the limit)", peakCount, PEAKS_NEEDED);
    moveTop = 0;
  }
  if (peakCount && ms - peakTimes[0] > WINDOW_MS) {  // the shake stopped short: start counting again
    peakCount = 0;
    strongest = 0;
  }
}

void shakeTest() {
  if (!chipFound())
    return;
  const bool wasAwake = chip == Chip::Awake;
  setAwake(true);
  delay(40);
  float g = 0;
  const bool ok = readStrength(&g);
  if (!wasAwake)
    setAwake(false);
  Serial.printf("[shake] sensor QMI8658: %s %.2f g (lying still reads about 1.00)\n", ok ? "reading" : "reading FAILED,", g);
}

void shakeShootNow() {
  startShot("serial o");
}
