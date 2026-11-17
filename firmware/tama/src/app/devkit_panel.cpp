#include "devkit_panel.h"

#ifdef TAMA_BOARD_DEVKIT
#include <TamaBoard.h>

namespace {
// The TFT in landscape. If the picture comes out upside down use rotation 1; if one edge shows a line of noise, the offsets are wrong
// (this module: none; the "green tab" 2 columns, 1 row left junk pixels on the left and top edges).
constexpr uint8_t TFT_ROTATION = 3;
constexpr int TFT_W = 160, TFT_H = 128;
constexpr uint8_t TFT_COL_OFFSET = 0, TFT_ROW_OFFSET = 0;
constexpr int32_t TFT_SPI_HZ = 27000000;  // a full 128x128 picture is ~10 ms at this rate (the Meets redraws it 30 times a second)
constexpr bool TFT_BGR = false;           // this panel takes red first (BGR showed red and blue swapped)

constexpr int SHRINK = 3;                                // panel pixels per TFT pixel
constexpr int CROP_X = (LCD_WIDTH / SHRINK - TFT_W) / 2;  // 0 in landscape
constexpr int CROP_Y = (LCD_HEIGHT / SHRINK - TFT_H) / 2;  // 16 in landscape

Arduino_DataBus *bus = new Arduino_ESP32SPI(TFT_DC, TFT_CS, TFT_SCK, TFT_MOSI, GFX_NOT_DEFINED, FSPI);
Arduino_ST7735 *tft = new Arduino_ST7735(bus, TFT_RESET, TFT_ROTATION, false, 128, 160, TFT_COL_OFFSET, TFT_ROW_OFFSET,
                                         TFT_COL_OFFSET, TFT_ROW_OFFSET, TFT_BGR);
constexpr int PUSH_ROWS = 8;  // TFT rows collected before one push (each push costs an address-window setup)
uint16_t rows[TFT_W * PUSH_ROWS];

// A few seconds at boot that show whether the direction, the offsets and the colour order are right: a white border on all four edges,
// "TOP" at the top, and three squares that must read red, green, blue from the left.
void testPattern() {
  tft->fillScreen(RGB565_BLACK);
  tft->drawRect(0, 0, TFT_W, TFT_H, RGB565_WHITE);
  tft->setTextColor(RGB565_WHITE);
  tft->setTextSize(1);
  tft->setCursor(TFT_W / 2 - 9, 4);
  tft->print("TOP");
  const uint16_t colours[3] = {RGB565_RED, RGB565_GREEN, RGB565_BLUE};
  for (int i = 0; i < 3; i++)
    tft->fillRect(20 + i * 44, 40, 32, 32, colours[i]);
  tft->setCursor(20, 90);
  tft->print("red green blue");
  tft->setCursor(20, 104);
  tft->print("Tama-emu32 test unit");
}
}  // namespace

bool DevkitPanel::begin() {
  if (!tft->begin(TFT_SPI_HZ))
    return false;
  tft->setTextWrap(false);
  testPattern();
  delay(2500);
  return true;
}

void DevkitPanel::displayOn() {
  tft->displayOn();
}
void DevkitPanel::displayOff() {
  tft->displayOff();
}

void DevkitPanel::fillScreen(uint16_t colour) {
  tft->fillScreen(colour);
}

// Every TFT pixel the rectangle touches.
void DevkitPanel::fillRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t colour) {
  if (w <= 0 || h <= 0)
    return;
  const int x0 = max(0, x / SHRINK - CROP_X), x1 = min(TFT_W - 1, (x + w - 1) / SHRINK - CROP_X);
  const int y0 = max(0, y / SHRINK - CROP_Y), y1 = min(TFT_H - 1, (y + h - 1) / SHRINK - CROP_Y);
  if (x0 <= x1 && y0 <= y1)
    tft->fillRect(x0, y0, x1 - x0 + 1, y1 - y0 + 1, colour);
}

// Each TFT pixel the bitmap touches gets the average of the panel pixels of its 3x3 block that the bitmap covers. Bitmaps that start and
// end on a block edge (the handheld's picture, the menus) cover whole blocks.
void DevkitPanel::draw16bitRGBBitmap(int16_t x, int16_t y, const uint16_t *bitmap, int16_t w, int16_t h) {
  if (w <= 0 || h <= 0)
    return;
  const int tx0 = max(0, x / SHRINK - CROP_X), tx1 = min(TFT_W - 1, (x + w - 1) / SHRINK - CROP_X);
  const int ty0 = max(0, y / SHRINK - CROP_Y), ty1 = min(TFT_H - 1, (y + h - 1) / SHRINK - CROP_Y);
  if (tx0 > tx1 || ty0 > ty1)
    return;
  const int n = tx1 - tx0 + 1;
  int pushTop = ty0, filled = 0;  // rows waiting in `rows`, starting at TFT row pushTop
  for (int ty = ty0; ty <= ty1; ty++) {
    const int by = ty + CROP_Y;
    const int ry0 = max(by * SHRINK, (int)y), ry1 = min(by * SHRINK + SHRINK, y + h);
    uint16_t *out = rows + filled * n;
    for (int tx = tx0; tx <= tx1; tx++) {
      const int bx = tx + CROP_X;
      const int rx0 = max(bx * SHRINK, (int)x), rx1 = min(bx * SHRINK + SHRINK, x + w);
      uint32_t r = 0, g = 0, b = 0, count = 0;
      for (int py = ry0; py < ry1; py++) {
        const uint16_t *p = bitmap + (size_t)(py - y) * w + (rx0 - x);
        for (int i = 0; i < rx1 - rx0; i++) {
          const uint16_t c = p[i];
          r += c >> 11;
          g += (c >> 5) & 0x3F;
          b += c & 0x1F;
          count++;
        }
      }
      *out++ = (uint16_t)(((r / count) << 11) | ((g / count) << 5) | (b / count));
    }
    if (++filled == PUSH_ROWS || ty == ty1) {
      tft->draw16bitRGBBitmap(tx0, pushTop, rows, n, filled);
      pushTop = ty + 1;
      filled = 0;
    }
  }
}

void DevkitPanel::setCursor(int16_t x, int16_t y) {
  textX = textLeft = x / SHRINK - CROP_X;
  textY = y / SHRINK - CROP_Y;
}

size_t DevkitPanel::write(uint8_t c) {
  if (c == '\r')
    return 1;
  if (c == '\n' || textX + 6 > TFT_W) {
    textX = c == '\n' ? textLeft : 0;
    textY += 9;
    if (c == '\n')
      return 1;
  }
  tft->drawChar(textX, textY, c, textColour, textColour);  // same colour twice = no background
  textX += 6;
  return 1;
}
#endif
