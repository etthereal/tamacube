// Where things sit on the 480x480 panel. The handheld's 128x128 picture is drawn 3x as large (384x384) in the middle;
// the 48 px frame round it carries the bezel and the battery meter.
#pragma once
#include <TamaBoard.h>

#include "../core/emu.h"

constexpr int SCALE = 3;                           // screen pixels per handheld pixel
constexpr int LCD_PX = PANEL_W * SCALE;            // 384: side of the picture on the panel
constexpr int LCD_X0 = (LCD_WIDTH - LCD_PX) / 2;   // 48: left edge of the picture
constexpr int LCD_Y0 = (LCD_HEIGHT - LCD_PX) / 2;  // 48: top edge of the picture
constexpr int BAND_SRC = 4;                        // handheld rows per DMA band (a small buffer: DMA RAM is scarce)
constexpr int BAND_DST = BAND_SRC * SCALE;         // panel rows per band

constexpr int UI_W = LCD_WIDTH;  // the menus draw into a full-panel canvas
constexpr int UI_H = LCD_HEIGHT;
