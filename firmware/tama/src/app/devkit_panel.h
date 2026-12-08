#pragma once
#if defined(TAMA_BOARD_DEVKIT) || defined(TAMA_BOARD_LCD154)
#include <Arduino_GFX_Library.h>

class DevkitPanel : public Print {
 public:
  bool begin();
  void displayOn();
  void displayOff();
  void setBrightness(uint8_t b);
  int16_t width() const { return 480; }
  int16_t height() const { return 480; }
  void fillScreen(uint16_t colour);
  void fillRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t colour);
  void draw16bitRGBBitmap(int16_t x, int16_t y, const uint16_t *bitmap, int16_t w, int16_t h);
  void setCursor(int16_t x, int16_t y);
  void setTextColor(uint16_t colour) { textColour = colour; }
  void setTextSize(uint8_t) {}
  size_t write(uint8_t c) override;

 private:
  int textX = 0, textY = 0, textLeft = 0;  // TFT coordinates
  uint16_t textColour = 0xFFFF;
};
#endif
