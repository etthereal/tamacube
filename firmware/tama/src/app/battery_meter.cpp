#include "battery_meter.h"

#include <TamaBoard.h>

#include "bezel.h"
#include "display.h"
#include "romcard.h"

// Where the meter sits: right edge at x = 436, clear of the panel's rounded top-right corner. All values are even:
// the CO5300 ignores odd drawing windows.
constexpr int METER_W = 112;
constexpr int METER_H = 32;
constexpr int METER_X = 324;
constexpr int METER_Y = 8;

constexpr uint32_t READ_INTERVAL_MS = 10000;
constexpr uint32_t PRETEND_READ_INTERVAL_MS = 1000;
constexpr uint32_t PRETEND_DURATION_MS = 600000;

constexpr uint16_t WHITE = 0xFFFF;
constexpr uint16_t BLACK = 0x0000;
constexpr uint16_t COLOUR_CHARGING = 0x07FF;
constexpr uint16_t COLOUR_GOOD = 0x07E0;
constexpr uint16_t COLOUR_LOW = 0xFD20;
constexpr uint16_t COLOUR_EMPTY = 0xF800;
constexpr uint16_t COLOUR_BOLT = 0xFFE0;
constexpr uint16_t ZERO_PERCENT_MAX_MV = 3500;  // a gauge reading of 0% above this voltage is a misread

constexpr int MARK_W = 28;  // the card mark (paintCardMark): left of the meter, as high as it
constexpr int MARK_X = METER_X - MARK_W - 4;
static_assert(MARK_X % 2 == 0 && MARK_W % 2 == 0, "the CO5300 ignores odd drawing windows");

static BatteryStatus battery = {false, false, false, -2, 0};
static bool redrawWanted = true;
static bool shown = false;  // is the icon on the panel right now
static bool markShown = false;  // is the card mark
static int pretendValue = -1;
static uint32_t pretendUntilMs = 0;

static bool pretending(uint32_t nowMs) {
  return pretendValue >= 0 && (int32_t)(pretendUntilMs - nowMs) > 0;
}

static BatteryStatus readBattery() {
  BatteryStatus b = pmuReadBattery();
  // A failed I2C read comes back as 0 (pmuRead), and the icon showed 0% now and then on a charged battery (20 November). A cell
  // really at 0% sits between about 3.0 and 3.5 V: a 0 the voltage does not back up (outside that, a failed voltage read too) keeps the last
  // good reading.
  static int8_t lastGood = -1;
  if (b.present && b.percent == 0 && (b.millivolts < 2500 || b.millivolts > ZERO_PERCENT_MAX_MV) && lastGood > 0) {
    Serial.printf("[batt] gauge read 0%% at %u mV: taken as a misread, still %d%%\n", (unsigned)b.millivolts, lastGood);
    b.percent = lastGood;
  } else if (b.present && b.percent >= 0) {
    lastGood = b.percent;
  }
  if (pretending(millis())) {
    b.present = true;
    b.charging = pretendValue > 100;
    b.percent = (int8_t)(pretendValue > 100 ? pretendValue - 101 : pretendValue);
    b.vbus = b.charging;
  }
  return b;
}

// ---- drawing: 5x7 digits and "%" / "-" at double size, a battery body and a charging bolt ------------------------------

static const uint8_t GLYPHS[12][7] = {
    // 0-9, then '%' and '-'
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, {0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E},
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
    {0x19, 0x1A, 0x02, 0x04, 0x08, 0x0B, 0x13}, {0x00, 0x00, 0x00, 0x0E, 0x00, 0x00, 0x00}};
static const uint8_t BOLT[7] = {0x06, 0x0C, 0x18, 0x3E, 0x0C, 0x18, 0x30};

static uint16_t *icon;  // METER_W x METER_H pixels, lives in the display band buffer

static void fillRect(int x0, int y0, int x1, int y1, uint16_t colour) {
  for (int y = max(y0, 0); y < min(y1, METER_H); y++) {
    for (int x = max(x0, 0); x < min(x1, METER_W); x++)
      icon[y * METER_W + x] = colour;
  }
}

// One 2x2-pixel dot per set bit of a glyph row. Pass 0 draws each dot's black outline, pass 1 the dot itself on top.
static void drawBitsPass(const uint8_t *rows, int rowCount, int width, int originX, int originY, uint16_t colour,
                         int pass) {
  for (int r = 0; r < rowCount; r++) {
    for (int c = 0; c < width; c++) {
      if (!(rows[r] & (1 << (width - 1 - c))))
        continue;
      const int x = originX + c * 2, y = originY + r * 2;
      if (pass == 0)
        fillRect(x - 1, y - 1, x + 3, y + 3, BLACK);
      else
        fillRect(x, y, x + 2, y + 2, colour);
    }
  }
}

// White text with a black outline: the outlines of all characters first, then the characters.
static void drawText(const char *text, int rightAlignX) {
  const int n = strlen(text);
  const int originX = rightAlignX - n * 12 + 1;
  for (int pass = 0; pass < 2; pass++) {
    for (int k = 0; k < n; k++) {
      const int glyph = text[k] == '%' ? 10 : text[k] == '-' ? 11 : text[k] - '0';
      drawBitsPass(GLYPHS[glyph], 7, 5, originX + k * 12, 9, WHITE, pass);
    }
  }
}

// The card mark, left of the meter: a memory card with a red "!" on it, white with a black outline like the meter. Shown while the
// card the game runs from does not answer, or a save has not reached it (romcard.cpp): until 4 December nothing on the screen said so,
// and the game was lost from that moment at the next restart.
static void paintCardMark(bool on) {
  if (!displayBand || (!on && !markShown))
    return;
  uint16_t *mark = displayBand;
  for (int r = 0; r < METER_H; r++) {
    for (int c = 0; c < MARK_W; c++)
      mark[r * MARK_W + c] = bezelBackground(MARK_X + c, METER_Y + r);
  }
  if (on) {
    const auto rect = [mark](int x0, int y0, int x1, int y1, uint16_t colour) {
      for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++)
          mark[y * MARK_W + x] = colour;
      }
    };
    rect(3, 3, 25, 29, BLACK);  // outline
    rect(4, 4, 24, 28, WHITE);  // the card
    for (int i = 0; i < 7; i++) {  // its top-left corner cut off: the frame shows there, with a black edge
      for (int x = 3; x < 10 - i; x++)
        mark[(3 + i) * MARK_W + x] = bezelBackground(MARK_X + x, METER_Y + 3 + i);
      mark[(3 + i) * MARK_W + 10 - i] = BLACK;
    }
    rect(12, 9, 16, 20, COLOUR_EMPTY);   // "!"
    rect(12, 22, 16, 26, COLOUR_EMPTY);
  }
  gfx->draw16bitRGBBitmap(MARK_X, METER_Y, mark, MARK_W, METER_H);
  markShown = on;
}

static void drawMeter() {
  if (!displayBand)
    return;
  icon = displayBand;
  for (int r = 0; r < METER_H; r++) {
    for (int c = 0; c < METER_W; c++)
      icon[r * METER_W + c] = bezelBackground(METER_X + c, METER_Y + r);
  }
  const bool known = battery.present && battery.percent >= 0;  // without a gauge reading: "--%" and an empty cell
  char text[8];
  if (known)
    snprintf(text, sizeof text, "%d%%", battery.percent);
  else
    strcpy(text, "--%");
  drawText(text, 58);

  const uint16_t fillColour = battery.charging        ? COLOUR_CHARGING
                              : battery.percent >= 40 ? COLOUR_GOOD
                              : battery.percent >= 20 ? COLOUR_LOW
                                                      : COLOUR_EMPTY;
  fillRect(61, 5, 103, 27, BLACK);  // outline round the body and the nub
  fillRect(103, 11, 109, 21, BLACK);
  fillRect(62, 6, 102, 26, WHITE);  // white body and nub
  fillRect(102, 12, 108, 20, WHITE);
  fillRect(65, 9, 99, 23, BLACK);  // dark cell
  int fillWidth = known ? 32 * battery.percent / 100 : 0;
  if (known && battery.percent > 0 && fillWidth < 2)
    fillWidth = 2;
  fillRect(66, 10, 66 + fillWidth, 22, fillColour);
  if (known && battery.charging) {
    for (int pass = 0; pass < 2; pass++)
      drawBitsPass(BOLT, 7, 7, 77, 9, COLOUR_BOLT, pass);
  }

  gfx->draw16bitRGBBitmap(METER_X, METER_Y, icon, METER_W, METER_H);
  paintCardMark(cardTrouble());
}

static void clearMeter() {
  if (!displayBand)
    return;
  for (int r = 0; r < METER_H; r++) {
    for (int c = 0; c < METER_W; c++)
      displayBand[r * METER_W + c] = bezelBackground(METER_X + c, METER_Y + r);
  }
  gfx->draw16bitRGBBitmap(METER_X, METER_Y, displayBand, METER_W, METER_H);
  paintCardMark(false);
}

// ---- public -------------------------------------------------------------------------------------------------------------

void batteryMeterInvalidate() {
  redrawWanted = true;
}

void batteryMeterPaint() {
  if (battery.percent == -2 || !panelOn())  // never read yet (the tick draws it), or a picture taken of a dark screen
    return;
  drawMeter();
}

void batteryMeterTick() {
  static uint32_t lastReadMs = 0;
  static bool wasPretending = false, readForWake = false, cardLooked = false;
  static uint32_t bezelSeen = 0;
  const uint32_t ms = millis();

  if (!panelOn()) {  // the handheld's screen is off: keep the whole panel dark (a lit icon all night costs battery)
    if (shown) {
      clearMeter();
      shown = false;
      Serial.println("[batt] meter hidden (screen off)");
    }
    redrawWanted = true;
    readForWake = false;
    cardLooked = false;
    return;
  }
  // The card the game runs from (romcard.cpp): is it still there, once each time the screen comes on; while it is not, the slot is
  // looked at every few seconds, so that the mark goes soon after the card is back. Nothing of this runs with the screen dark.
  if (!cardLooked) {
    cardLooked = true;
    cardCheckOnWake();
  } else if (cardTrouble()) {
    cardLook();
  }
  if (displayBand && cardTrouble() != markShown)
    redrawWanted = true;
  // Lit, but its picture is not on the panel yet: the meter would show alone on a black screen for a few frames (it did, in the user's
  // video of 23 November). display.cpp paints it with the rest (batteryMeterPaint); what is done here is the reading, so that the
  // number it paints is not the one from before the screen went off.
  if (!displayPictureLit()) {
    if (!readForWake) {
      readForWake = true;
      lastReadMs = ms;
      battery = readBattery();
    }
    redrawWanted = true;
    return;
  }
  const bool pretend = pretending(ms);
  if (pretend != wasPretending) {
    wasPretending = pretend;
    redrawWanted = true;
  }
  if (bezelDraws != bezelSeen) {  // the frame was just painted over the margin
    bezelSeen = bezelDraws;
    redrawWanted = true;
  }
  if (!redrawWanted && ms - lastReadMs < (pretend ? PRETEND_READ_INTERVAL_MS : READ_INTERVAL_MS))
    return;

  lastReadMs = ms;
  battery = readBattery();
  redrawWanted = false;
  drawMeter();  // redrawn at every read: whatever painted over it is put right
  if (!shown)
    Serial.println("[batt] meter shown");
  shown = true;
}

void batteryMeterPretend(int value) {
  pretendValue = value;
  pretendUntilMs = millis() + PRETEND_DURATION_MS;
  redrawWanted = true;
  Serial.printf("[batt] pretend battery %d for 10 min\n", value);
}

void batteryMeterPrintStatus() {
  const BatteryStatus b = pmuReadBattery();
  Serial.printf(
      "[batt] present=%d pct=%d mv=%u charging=%d vbus=%d regs: s1=%02x s2=%02x lcd(sleep_out=%d disp_on=%d) shown=%d "
      "pretend=%d\n",
      b.present, b.percent, b.millivolts, b.charging, b.vbus, pmuRead(0x00), pmuRead(0x01), (int)E->lcd.sleep_out,
      (int)E->lcd.disp_on, (int)shown, pretendValue);
}
