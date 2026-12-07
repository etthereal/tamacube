#include "ui.h"

#include <esp_heap_caps.h>

#include "screen.h"
#include "../ui/ui_fonts.h"
#include <board_loading.h>
#include <board_menu_look.h>

constexpr int ROWS_PER_PUSH = 8;  // 480 x 8 pixels fit the display band buffer

static uint16_t *target = nullptr;
static int targetH = UI_H;

uint16_t *uiCanvasAlloc() {
  return (uint16_t *)heap_caps_malloc((size_t)UI_W * UI_H * 2, MALLOC_CAP_SPIRAM);
}
void uiCanvasFree(uint16_t *canvas) {
  if (canvas == target)
    target = nullptr;
  free(canvas);
}
// The C key's hold box (board_menu.h): its corner drawn again on the menu's canvas and pushed (not on a strip of the game's screen).
void menuHoldRedraw() {
  if (target && targetH >= UI_H && menuLookCKeyRedraw())
    uiPush(target, MENU_HOLD_ROWS_TOP, MENU_HOLD_ROWS_BOTTOM - MENU_HOLD_ROWS_TOP);
}

void uiSetTarget(uint16_t *canvas, int height) {
  target = canvas;
  targetH = height;
}

void uiPushAt(const uint16_t *strip, int panelY, int h) {
  for (int y = 0; y < h; y += ROWS_PER_PUSH) {
    const int rows = min(ROWS_PER_PUSH, h - y);
    memcpy(screenBand(), strip + (size_t)y * UI_W, (size_t)rows * UI_W * 2);
    gfx->draw16bitRGBBitmap(0, panelY + y, screenBand(), UI_W, rows);
  }
}

void uiPush(const uint16_t *canvas, int y0, int h) {
  uiPushAt(canvas + (size_t)y0 * UI_W, y0, h);
}

uint16_t uiBlend(uint16_t a, uint16_t b, int t) {
  const int ar = a >> 11, ag = (a >> 5) & 63, ab = a & 31, br = b >> 11, bg = (b >> 5) & 63, bb = b & 31;
  return (uint16_t)((((ar * (16 - t) + br * t) >> 4) << 11) | (((ag * (16 - t) + bg * t) >> 4) << 5) |
                    ((ab * (16 - t) + bb * t) >> 4));
}

static int clipTop = 0, clipBottom = UI_H;

int uiClipTop() {
  return clipTop;
}
int uiClipBottom() {
  return clipBottom;
}

void uiClipRows(int y0, int y1) {
  clipTop = max(0, y0);
  clipBottom = min(UI_H, y1);
}

static int clipLeft = 0, clipRight = UI_W;  // the columns drawn: uiClipCols

void uiClipCols(int x0, int x1) {
  clipLeft = max(0, x0);
  clipRight = min(UI_W, x1);
}

static inline void blendPixel(int x, int y, uint16_t colour, int t) {
  if ((unsigned)x >= UI_W || x < clipLeft || x >= clipRight || y < clipTop || y >= clipBottom || y >= targetH || t <= 0)
    return;
  uint16_t *p = target + y * UI_W + x;
  *p = t >= 16 ? colour : uiBlend(*p, colour, t);
}

void uiFillRect(int x, int y, int w, int h, uint16_t colour) {
  if (x < clipLeft) {
    w -= clipLeft - x;
    x = clipLeft;
  }
  if (y < clipTop) {
    h -= clipTop - y;
    y = clipTop;
  }
  w = min(w, clipRight - x);
  h = min(h, min(targetH, clipBottom) - y);
  for (int j = 0; j < h; j++) {
    uint16_t *row = target + (y + j) * UI_W + x;
    for (int i = 0; i < w; i++)
      row[i] = colour;
  }
}

// ---- shapes ---------------------------------------------------------------------------------------------------------------

// How much (0..16) of pixel (px, py) a rounded rectangle covers, sampled 4x4.
static int roundRectCoverage(float px, float py, float x0, float y0, float x1, float y1, float r) {
  int n = 0;
  for (int sy = 0; sy < 4; sy++) {
    for (int sx = 0; sx < 4; sx++) {
      const float X = px + (sx + 0.5f) / 4, Y = py + (sy + 0.5f) / 4;
      if (X < x0 || X > x1 || Y < y0 || Y > y1)
        continue;
      const float cx = X < x0 + r ? x0 + r : X > x1 - r ? x1 - r : X;
      const float cy = Y < y0 + r ? y0 + r : Y > y1 - r ? y1 - r : Y;
      const float dx = X - cx, dy = Y - cy;
      if (dx * dx + dy * dy <= r * r)
        n++;
    }
  }
  return n;
}

// The coverage of one corner of a rounded rectangle of this radius, worked out once: sampling every corner pixel 4x4 on every draw
// was most of a menu redraw in the Tamagotchi app (its ui.cpp has the same). The four corners are mirror images of each other. All in
// PSRAM, the list of tables too: this app's internal RAM has nothing to spare.
constexpr int CORNER_TABLE_MAX_RADIUS = 40;
static const uint8_t *cornerTable(int radius) {
  static uint8_t **tables = nullptr;
  if (!tables)
    tables = (uint8_t **)heap_caps_calloc(CORNER_TABLE_MAX_RADIUS + 1, sizeof *tables, MALLOC_CAP_SPIRAM);
  if (!tables)
    return nullptr;
  if (!tables[radius]) {
    uint8_t *t = (uint8_t *)heap_caps_malloc((size_t)radius * radius, MALLOC_CAP_SPIRAM);
    if (!t)
      return nullptr;
    for (int j = 0; j < radius; j++) {
      for (int i = 0; i < radius; i++)
        t[j * radius + i] = (uint8_t)roundRectCoverage(i, j, 0, 0, 2 * radius + 2, 2 * radius + 2, radius);
    }
    tables[radius] = t;
  }
  return tables[radius];
}

// How much (0..16) of pixel (i, j) a w x h rounded rectangle with its corner at (0, 0) covers. -1: no table for it, sample it.
static int roundCoverage(int i, int j, int w, int h, int radius) {
  if (i < 0 || j < 0 || i >= w || j >= h)
    return 0;
  const int ci = i < radius ? i : i >= w - radius ? w - 1 - i : -1;
  const int cj = j < radius ? j : j >= h - radius ? h - 1 - j : -1;
  if (ci < 0 || cj < 0)
    return 16;
  const uint8_t *t = radius <= CORNER_TABLE_MAX_RADIUS && 2 * radius <= w && 2 * radius <= h ? cornerTable(radius) : nullptr;
  return t ? t[cj * radius + ci] : -1;
}

void uiFillRound(int x, int y, int w, int h, int radius, uint16_t colour, int alpha) {
  const float x0 = x, y0 = y, x1 = x + w, y1 = y + h;
  const int j0 = max(0, clipTop - y), j1 = min(h, clipBottom - y);
  for (int j = j0; j < j1; j++) {
    for (int i = 0; i < w; i++) {
      int coverage = roundCoverage(i, j, w, h, radius);
      if (coverage < 0)
        coverage = roundRectCoverage(x + i, y + j, x0, y0, x1, y1, radius);
      if (coverage)
        blendPixel(x + i, y + j, colour, coverage * alpha / 16);
    }
  }
}

void uiStrokeRound(int x, int y, int w, int h, int radius, int thickness, uint16_t colour, int alpha) {
  const int innerRadius = radius > thickness ? radius - thickness : 0;
  const int j0 = max(0, clipTop - y), j1 = min(h, clipBottom - y);
  for (int j = j0; j < j1; j++) {
    for (int i = 0; i < w; i++) {
      const bool insideA = i >= thickness + radius && i < w - thickness - radius && j >= thickness && j < h - thickness;
      const bool insideB = j >= thickness + radius && j < h - thickness - radius && i >= thickness && i < w - thickness;
      if (insideA || insideB)
        continue;  // far from the outline
      int outer = roundCoverage(i, j, w, h, radius);
      if (outer < 0)
        outer = roundRectCoverage(x + i, y + j, x, y, x + w, y + h, radius);
      int inner = roundCoverage(i - thickness, j - thickness, w - 2 * thickness, h - 2 * thickness, innerRadius);
      if (inner < 0)
        inner = roundRectCoverage(x + i, y + j, x + thickness, y + thickness, x + w - thickness, y + h - thickness, innerRadius);
      const int coverage = outer - inner;
      if (coverage > 0)
        blendPixel(x + i, y + j, colour, coverage * alpha / 16);
    }
  }
}

// ---- text -----------------------------------------------------------------------------------------------------------------

static const UiFont &fontOf(UiFontId id) {
  return id == UI_FONT_SMALL ? uif_S : id == UI_FONT_BODY ? uif_B : uif_H;
}

static uint32_t nextCodePoint(const char **s) {
  const uint8_t *p = (const uint8_t *)*s;
  uint32_t c = *p++;
  if (c >= 0xF0 && p[0] && p[1] && p[2]) {
    c = ((c & 7) << 18) | ((p[0] & 63) << 12) | ((p[1] & 63) << 6) | (p[2] & 63);
    p += 3;
  } else if (c >= 0xE0 && p[0] && p[1]) {
    c = ((c & 15) << 12) | ((p[0] & 63) << 6) | (p[1] & 63);
    p += 2;
  } else if (c >= 0xC0 && p[0]) {
    c = ((c & 31) << 6) | (p[0] & 63);
    p += 1;
  }
  *s = (const char *)p;
  return c;
}

static const UiGlyph *findGlyph(const UiFont &f, uint32_t codePoint) {
  int lo = 0, hi = f.n - 1;
  while (lo <= hi) {
    const int mid = (lo + hi) / 2;
    const uint32_t v = f.g[mid].cp;
    if (v == codePoint)
      return &f.g[mid];
    if (v < codePoint)
      lo = mid + 1;
    else
      hi = mid - 1;
  }
  return NULL;
}

static const UiGlyph *glyphOrSubstitute(const UiFont &f, uint32_t codePoint) {
  const UiGlyph *g = findGlyph(f, codePoint);
  if (!g && codePoint >= 0x80)
    g = findGlyph(f, 0x2022);  // anything outside the atlas (kanji ...) shows as a dot
  if (!g)
    g = findGlyph(f, '?');
  return g;
}

static int textWidth(const UiFont &f, const char *s) {
  int w = 0;
  while (*s) {
    const UiGlyph *g = glyphOrSubstitute(f, nextCodePoint(&s));
    if (g)
      w += g->adv;
  }
  return w;
}

static void drawGlyph(const UiFont &f, const UiGlyph *g, int x, int y, uint16_t colour) {
  if (y + g->yo + g->h <= clipTop || y + g->yo >= clipBottom)
    return;  // nothing of it in the rows being drawn
  const uint8_t *bits = f.bits + g->off;
  const int rowBytes = (g->w + 1) / 2;
  for (int j = 0; j < g->h; j++) {
    for (int i = 0; i < g->w; i++) {
      const uint8_t v = bits[j * rowBytes + i / 2];
      const int a = (i & 1) ? v >> 4 : v & 15;
      if (a)
        blendPixel(x + g->xo + i, y + g->yo + j, colour, (a * 16 + 7) / 15);
    }
  }
}

void uiText(UiFontId id, int x, int y, const char *s, uint16_t colour) {
  const UiFont &f = fontOf(id);
  while (*s) {
    const UiGlyph *g = glyphOrSubstitute(f, nextCodePoint(&s));
    if (g) {
      drawGlyph(f, g, x, y, colour);
      x += g->adv;
    }
  }
}

int uiTextWidth(UiFontId id, const char *s) {
  return textWidth(fontOf(id), s);
}

void uiTextCentered(UiFontId id, int centreX, int y, const char *s, uint16_t colour) {
  uiText(id, centreX - textWidth(fontOf(id), s) / 2, y, s, colour);
}

void uiTextRight(UiFontId id, int rightX, int y, const char *s, uint16_t colour) {
  uiText(id, rightX - textWidth(fontOf(id), s), y, s, colour);
}

// The loading screen's words (TamaBoard's board_loading.h) in the menus' own font, as in the Tamagotchi app: drawn into a band of
// the panel's width and sent. `target` points where the band's first row would be row BOARD_LOADING_WORDS_TOP of a whole canvas.
bool boardLoadingDrawWords(const char *text) {
  constexpr int TOP = BOARD_LOADING_WORDS_TOP, ROWS = BOARD_LOADING_WORDS_H;
  if (!screenBand())
    return false;
  uint16_t *band = (uint16_t *)heap_caps_calloc((size_t)UI_W * ROWS, 2, MALLOC_CAP_SPIRAM);
  if (!band)
    return false;
  uint16_t *const targetBefore = target;
  const int targetHBefore = targetH;
  const int clipTopBefore = clipTop, clipBottomBefore = clipBottom;
  target = band - (ptrdiff_t)TOP * UI_W;
  targetH = UI_H;
  uiClipRows(TOP, TOP + ROWS);
  char cut[48];
  menuLookFit(UI_FONT_BODY, text, BOARD_LOADING_BAR_W, cut, sizeof cut);
  uiText(UI_FONT_BODY, BOARD_LOADING_X, BOARD_LOADING_BASELINE, cut, MENU_TEXT);
  uiPush(target, TOP, ROWS);
  target = targetBefore;
  targetH = targetHBefore;
  clipTop = clipTopBefore;
  clipBottom = clipBottomBefore;
  free(band);
  return true;
}
