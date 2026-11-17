// The breadboard test unit's screen (TAMA_BOARD_DEVKIT): a 1.8" ST7735 TFT, 160x128 in landscape.
//
// The rest of the app keeps drawing for the Waveshare's 480x480 panel. This class takes those drawing calls and shrinks them 3x: each
// TFT pixel is the average of a 3x3 block, so the handheld's 128x128 picture (drawn 3x at 48,48) lands on the TFT pixel for pixel. The
// 160x160 result is cropped to the TFT: in landscape the 16-pixel frame above and below the picture is cut off. Text from print() is
// drawn in the TFT's own 6x8 font at the shrunk cursor position (the 480-panel font would be unreadable at a third of its size).
#pragma once
#ifdef TAMA_BOARD_DEVKIT
#include <Arduino_GFX_Library.h>

class DevkitPanel : public Print {
 public:
  bool begin();
  void displayOn();
  void displayOff();
  void setBrightness(uint8_t) {}  // the backlight is wired to 3V3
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
