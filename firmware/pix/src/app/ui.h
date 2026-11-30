// A small drawing toolkit for the menus: everything is drawn into a 480x480 RGB565 canvas in PSRAM and then pushed to the
// panel (the whole frame, or a band of rows). Shapes have anti-aliased edges; text uses the glyph atlases in ui/ui_fonts.h.
// A copy of firmware/smart/src/app/ui.*, plus canvases shorter than the panel (the status strips above and below the picture):
// moving it into TamaBoard would have changed how the two working apps are built, so it was copied, as the Smart app copied it.
#pragma once
#include <Arduino.h>
#include <TamaBoard.h>

constexpr int UI_W = LCD_WIDTH, UI_H = LCD_HEIGHT;

constexpr uint16_t uiRgb(int r, int g, int b) {
  return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}
constexpr uint16_t UI_WHITE = uiRgb(255, 255, 255);
constexpr uint16_t UI_DIM = uiRgb(172, 172, 172);  // quiet text: the grey of the menus (board_menu_look.h)

enum UiFontId { UI_FONT_SMALL, UI_FONT_BODY, UI_FONT_HEAD };

// A canvas is only held while a menu is open (PSRAM is almost full while a big ROM runs). Null when PSRAM is full.
uint16_t *uiCanvasAlloc();
void uiCanvasFree(uint16_t *canvas);

// Which canvas the drawing functions below draw into; `height` rows of UI_W pixels (a strip may be shorter than the panel).
void uiSetTarget(uint16_t *canvas, int height = UI_H);

// Pushes rows [y0, y0+h) of a canvas to the panel.
void uiPush(const uint16_t *canvas, int y0, int h);
// Drawing touches only rows [y0, y1) until uiClipRows(0, UI_H): a menu redraws just the rows a key changed (as the Tamagotchi app's).
void uiClipRows(int y0, int y1);
// Drawing touches only columns [x0, x1) until uiClipCols(0, UI_W): a fill that has got partway across.
void uiClipCols(int x0, int x1);
int uiClipTop();
int uiClipBottom();
// Pushes the h rows of a strip to the panel from row panelY on (panelY and h even: the panel ignores odd windows).
void uiPushAt(const uint16_t *strip, int panelY, int h);

// Mixes two RGB565 colours: t = 0..16 is the share of b.
uint16_t uiBlend(uint16_t a, uint16_t b, int t);

// Plain filled rectangle.
void uiFillRect(int x, int y, int w, int h, uint16_t colour);

// Rounded rectangle, filled / outlined, with optional opacity alpha (0..16).
void uiFillRound(int x, int y, int w, int h, int radius, uint16_t colour, int alpha = 16);
void uiStrokeRound(int x, int y, int w, int h, int radius, int thickness, uint16_t colour, int alpha = 16);

// Text, UTF-8, drawn with its baseline at y. Characters outside the atlas show as a dot.
void uiText(UiFontId font, int x, int y, const char *text, uint16_t colour);
void uiTextCentered(UiFontId font, int centreX, int y, const char *text, uint16_t colour);
int uiTextWidth(UiFontId font, const char *text);
void uiTextRight(UiFontId font, int rightX, int y, const char *text, uint16_t colour);
