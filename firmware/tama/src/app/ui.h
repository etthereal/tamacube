// A small drawing toolkit for the menus: everything is drawn into a 480x480 RGB565 canvas in PSRAM and then pushed to the
// panel (the whole frame, or a band of rows). Shapes have anti-aliased edges; text uses the glyph atlases in ui/ui_fonts.h.
#pragma once
#include <functional>

#include "app.h"

constexpr uint16_t uiRgb(int r, int g, int b) {
  return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}
constexpr uint16_t UI_WHITE = uiRgb(255, 255, 255);
constexpr uint16_t UI_DIM = uiRgb(172, 172, 172);  // quiet text: the grey of the menus (board_menu_look.h)

enum UiFontId { UI_FONT_SMALL, UI_FONT_BODY, UI_FONT_HEAD };

// A canvas is only held while a menu is open (PSRAM is almost full while a big ROM runs). Null when PSRAM is full.
//
// The canvas of the whole panel is 461 KB in one piece. Where the memory does not have such a piece (a big On game with its downloads,
// or a game whose free memory is in pieces after a long session: Spacey with every download store full had 839 KB free and 467 KB
// of it in one piece, 27 November) uiCanvasAlloc gives a canvas that holds only a strip of the screen. A screen's drawing function
// says how it is drawn again (UiDrawScope), and uiPush then runs it once for each strip, with the canvas pointer moved so that
// `canvas + y * UI_W` is the strip's row y, and with the drawing kept to the strip's rows (uiClipTop / uiClipBottom: whatever writes
// into a canvas itself must keep to them). With a whole canvas nothing of this happens: it is drawn once and pushed, as always.
uint16_t *uiCanvasAlloc();
void uiCanvasFree(uint16_t *canvas);
// The menus draw in strips now: no whole canvas (or the test switch below).
bool uiStrips();
// Is this canvas (as uiCanvasAlloc gave it) the whole panel, drawn in one go?
bool uiCanvasWhole(const uint16_t *canvas);
// Test: draw in strips of `rows` rows although the canvas is whole (0: as the canvas is).
void uiForceStrips(int rows);

// At the top of a screen's drawing function: how to draw this screen again into `canvas`, with the same arguments. Kept until the
// next screen says its own. Nested ones, and the ones met while a screen is being drawn again, are not taken.
struct UiDrawScope {
  explicit UiDrawScope(std::function<void(uint16_t *canvas)> again);
  ~UiDrawScope();
};

// Which canvas the drawing functions below draw into.
void uiSetTarget(uint16_t *canvas);

// Pushes rows [y0, y0+h) of a canvas to the panel (in strips: draws each strip of them again first).
void uiPush(const uint16_t *canvas, int y0, int h);

// Drawing touches only rows [y0, y1) until uiClipRows(0, UI_H): a menu redraws just the rows a key changed.
void uiClipRows(int y0, int y1);
// Drawing touches only columns [x0, x1) until uiClipCols(0, UI_W): a fill that has got partway across.
void uiClipCols(int x0, int x1);
int uiClipTop();
int uiClipBottom();

// Draws rows [y0, y1) of the screen shown again (its UiDrawScope) and pushes them: a part that changes while nothing else does.
void uiRedrawRows(int y0, int y1);

// Debugging: sends "[ui]#" and the whole 480 x 480 RGB565 canvas over serial.
void uiDumpCanvas(const uint16_t *canvas);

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

// A notice outside the menus ("Saving...", "Can't save", a game that will not start), in the menus' look (the owner, 5 December: they
// were in the panel library's own font at places of their own): `title` as a menu's title (red with `danger`), `head` in white under
// it, up to two grey lines, and B's word over the B key when B does something there. Each is cut to the menus' text width. It takes
// a canvas for as long as it draws (in strips when memory is short). False: nothing drawn (no memory at all, or the panel's band
// buffer is not there yet): the caller writes it in plain text.
bool uiNotice(const char *title, const char *head = nullptr, const char *line1 = nullptr, const char *line2 = nullptr,
              const char *bWord = nullptr, bool danger = false);
