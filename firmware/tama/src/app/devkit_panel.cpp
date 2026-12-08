#include "devkit_panel.h"

#if defined(TAMA_BOARD_LCD154)
#include <TamaBoard.h>
#include <driver/gpio.h>

namespace {
constexpr uint8_t TFT_ROTATION = 0;       // normal (botones arriba); si sale girada cambiamos a 1, 2 o 3
constexpr int TFT_W = 240, TFT_H = 240;
constexpr int32_t TFT_SPI_HZ = 40000000;

// Recorte del cuadrado central (384x384 desde x=48, y=48) escalado directo a 240x240 sin bordes
constexpr int CROP_X = 48;
constexpr int CROP_Y = 48;
constexpr int SRC_PX = 384;

Arduino_DataBus *bus = new Arduino_ESP32SPI(TFT_DC, TFT_CS, TFT_SCK, TFT_MOSI, GFX_NOT_DEFINED, FSPI);
Arduino_ST7789 *tft = new Arduino_ST7789(bus, TFT_RESET, TFT_ROTATION, true /* ips */, TFT_W, TFT_H, 0, 0, 0, 0);

constexpr int PUSH_ROWS = 12;
uint16_t rows[TFT_W * PUSH_ROWS];
uint8_t savedBrightness = 160;
bool panelOff = false;

static inline uint16_t avg2(uint16_t a, uint16_t b) {
  return (uint16_t)((((a ^ b) & 0xF7DEu) >> 1) + (a & b));
}

static inline uint16_t avg4(uint16_t a, uint16_t b, uint16_t c, uint16_t d) {
  return avg2(avg2(a, b), avg2(c, d));
}

void writeBacklight(uint8_t b) {
  const uint32_t duty = b ? (uint32_t)(10 + (uint32_t)b * 245 / 255) : 0;
  ledcWrite(TFT_BL, duty);
}

void testPattern() {
  tft->fillScreen(RGB565_BLACK);
  tft->drawRect(0, 0, TFT_W, TFT_H, RGB565_WHITE);
  tft->setTextColor(RGB565_WHITE);
  tft->setTextSize(2);
  tft->setCursor(TFT_W / 2 - 18, 10);
  tft->print("TOP");
  const uint16_t colours[3] = {RGB565_RED, RGB565_GREEN, RGB565_BLUE};
  for (int i = 0; i < 3; i++)
    tft->fillRect(24 + i * 70, 75, 52, 52, colours[i]);
  tft->setCursor(32, 155);
  tft->print("TamaCube 1.54");
}
}  // namespace

bool DevkitPanel::begin() {
  ledcAttach(TFT_BL, 5000, 8);
  writeBacklight(0);
  if (!tft->begin(TFT_SPI_HZ))
    return false;
  tft->setTextWrap(false);
  // Evita que light sleep desconfigure los pines del LCD y la batería
  const gpio_num_t keep[] = {(gpio_num_t)TFT_CS, (gpio_num_t)TFT_DC, (gpio_num_t)TFT_RESET,
                             (gpio_num_t)TFT_BL, (gpio_num_t)TFT_SCK, (gpio_num_t)TFT_MOSI,
                             (gpio_num_t)PIN_POWER_LATCH};
  for (gpio_num_t pin : keep)
    gpio_sleep_sel_dis(pin);
  testPattern();
  writeBacklight(savedBrightness);
  delay(1200);
  return true;
}

void DevkitPanel::displayOn() {
  tft->displayOn();
  if (panelOff) {
    panelOff = false;
    writeBacklight(savedBrightness);
  }
}

void DevkitPanel::displayOff() {
  panelOff = true;
  writeBacklight(0);
  tft->displayOff();
}

void DevkitPanel::setBrightness(uint8_t b) {
  if (b > 0)
    savedBrightness = b;
  if (!panelOff || b == 0)
    writeBacklight(b);
}

void DevkitPanel::fillScreen(uint16_t colour) {
  tft->fillScreen(colour);
}

void DevkitPanel::fillRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t colour) {
  if (w <= 0 || h <= 0)
    return;
  const int xe = x + w - 1;
  const int ye = y + h - 1;
  if (xe < CROP_X || x >= CROP_X + SRC_PX || ye < CROP_Y || y >= CROP_Y + SRC_PX)
    return;
  const int x0 = x <= CROP_X ? 0 : ((x - CROP_X) * 5 + 7) / 8;
  const int x1 = min(TFT_W - 1, ((min(xe, CROP_X + SRC_PX - 1) - CROP_X + 1) * 5 - 1) / 8);
  const int y0 = y <= CROP_Y ? 0 : ((y - CROP_Y) * 5 + 7) / 8;
  const int y1 = min(TFT_H - 1, ((min(ye, CROP_Y + SRC_PX - 1) - CROP_Y + 1) * 5 - 1) / 8);
  if (x0 <= x1 && y0 <= y1)
    tft->fillRect(x0, y0, x1 - x0 + 1, y1 - y0 + 1, colour);
}

void DevkitPanel::draw16bitRGBBitmap(int16_t x, int16_t y, const uint16_t *bitmap, int16_t w, int16_t h) {
  if (w <= 0 || h <= 0)
    return;
  const int xe = x + w - 1;
  const int ye = y + h - 1;
  if (xe < CROP_X || x >= CROP_X + SRC_PX || ye < CROP_Y || y >= CROP_Y + SRC_PX)
    return;
  const int tx0 = x <= CROP_X ? 0 : ((x - CROP_X) * 5 + 7) / 8;
  const int tx1 = min(TFT_W - 1, ((min(xe, CROP_X + SRC_PX - 1) - CROP_X + 1) * 5 - 1) / 8);
  const int ty0 = y <= CROP_Y ? 0 : ((y - CROP_Y) * 5 + 7) / 8;
  const int ty1 = min(TFT_H - 1, ((min(ye, CROP_Y + SRC_PX - 1) - CROP_Y + 1) * 5 - 1) / 8);
  if (tx0 > tx1 || ty0 > ty1)
    return;

  const int n = tx1 - tx0 + 1;
  int pushTop = ty0, filled = 0;
  for (int ty = ty0; ty <= ty1; ty++) {
    const int vy = CROP_Y + (ty * 8) / 5;
    const int sy0 = vy - y;
    const int sy1 = sy0 + 1 < h ? sy0 + 1 : sy0;
    const uint16_t *row0 = bitmap + (size_t)sy0 * w;
    const uint16_t *row1 = bitmap + (size_t)sy1 * w;
    uint16_t *out = rows + filled * n;
    for (int tx = tx0; tx <= tx1; tx++) {
      const int vx = CROP_X + (tx * 8) / 5;
      const int sx0 = vx - x;
      const int sx1 = sx0 + 1 < w ? sx0 + 1 : sx0;
      *out++ = avg4(row0[sx0], row0[sx1], row1[sx0], row1[sx1]);
    }
    if (++filled == PUSH_ROWS || ty == ty1) {
      tft->draw16bitRGBBitmap(tx0, pushTop, rows, n, filled);
      pushTop = ty + 1;
      filled = 0;
    }
  }
}

void DevkitPanel::setCursor(int16_t x, int16_t y) {
  textX = textLeft = constrain(((x - CROP_X) * 5) / 8, 0, TFT_W - 6);
  textY = constrain(((y - CROP_Y) * 5) / 8, 0, TFT_H - 9);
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
  tft->drawChar(textX, textY, c, textColour, textColour);
  textX += 6;
  return 1;
}

#elif defined(TAMA_BOARD_DEVKIT)
#include <TamaBoard.h>

namespace {
constexpr uint8_t TFT_ROTATION = 3;
constexpr int TFT_W = 160, TFT_H = 128;
constexpr uint8_t TFT_COL_OFFSET = 0, TFT_ROW_OFFSET = 0;
constexpr int32_t TFT_SPI_HZ = 27000000;
constexpr bool TFT_BGR = false;

constexpr int SHRINK = 3;
constexpr int CROP_X = (LCD_WIDTH / SHRINK - TFT_W) / 2;
constexpr int CROP_Y = (LCD_HEIGHT / SHRINK - TFT_H) / 2;

Arduino_DataBus *bus = new Arduino_ESP32SPI(TFT_DC, TFT_CS, TFT_SCK, TFT_MOSI, GFX_NOT_DEFINED, FSPI);
Arduino_ST7735 *tft = new Arduino_ST7735(bus, TFT_RESET, TFT_ROTATION, false, 128, 160, TFT_COL_OFFSET, TFT_ROW_OFFSET,
                                         TFT_COL_OFFSET, TFT_ROW_OFFSET, TFT_BGR);
constexpr int PUSH_ROWS = 8;
uint16_t rows[TFT_W * PUSH_ROWS];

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
void DevkitPanel::setBrightness(uint8_t) {}

void DevkitPanel::fillScreen(uint16_t colour) {
  tft->fillScreen(colour);
}

void DevkitPanel::fillRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t colour) {
  if (w <= 0 || h <= 0)
    return;
  const int x0 = max(0, x / SHRINK - CROP_X), x1 = min(TFT_W - 1, (x + w - 1) / SHRINK - CROP_X);
  const int y0 = max(0, y / SHRINK - CROP_Y), y1 = min(TFT_H - 1, (y + h - 1) / SHRINK - CROP_Y);
  if (x0 <= x1 && y0 <= y1)
    tft->fillRect(x0, y0, x1 - x0 + 1, y1 - y0 + 1, colour);
}

void DevkitPanel::draw16bitRGBBitmap(int16_t x, int16_t y, const uint16_t *bitmap, int16_t w, int16_t h) {
  if (w <= 0 || h <= 0)
    return;
  const int tx0 = max(0, x / SHRINK - CROP_X), tx1 = min(TFT_W - 1, (x + w - 1) / SHRINK - CROP_X);
  const int ty0 = max(0, y / SHRINK - CROP_Y), ty1 = min(TFT_H - 1, (y + h - 1) / SHRINK - CROP_Y);
  if (tx0 > tx1 || ty0 > ty1)
    return;
  const int n = tx1 - tx0 + 1;
  int pushTop = ty0, filled = 0;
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
  tft->drawChar(textX, textY, c, textColour, textColour);
  textX += 6;
  return 1;
}
#endif
