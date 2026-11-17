#include "ui.h"

#include "display.h"
#include "../ui/ui_fonts.h"

#ifdef TAMA_BOARD_DEVKIT
constexpr int ROWS_PER_PUSH = 9;  // whole 3-row blocks for DevkitPanel's 3x shrink; 480 x 9 still fits the band buffer
#else
constexpr int ROWS_PER_PUSH = 8;  // 480 x 8 pixels fit the display band buffer
#endif

static uint16_t *target = nullptr;

uint16_t *uiCanvasAlloc() {
  return (uint16_t *)heap_caps_malloc((size_t)UI_W * UI_H * 2, MALLOC_CAP_SPIRAM);
}
void uiCanvasFree(uint16_t *canvas) {
  if (canvas == target)
    target = nullptr;
  free(canvas);
}
void uiSetTarget(uint16_t *canvas) {
  target = canvas;
}

void uiPush(const uint16_t *canvas, int y0, int h) {
  for (int y = y0; y < y0 + h; y += ROWS_PER_PUSH) {
    const int rows = min(ROWS_PER_PUSH, y0 + h - y);
    memcpy(displayBand, canvas + (size_t)y * UI_W, (size_t)rows * UI_W * 2);
    gfx->draw16bitRGBBitmap(0, y, displayBand, UI_W, rows);
  }
}

void uiDumpCanvas(const uint16_t *canvas) {
  Serial.print("[ui]#");
  const uint8_t *q = (const uint8_t *)canvas;
  for (size_t o = 0; o < (size_t)UI_W * UI_H * 2; o += 64) {
    while (Serial.availableForWrite() < 64)
      delay(1);
    Serial.write(q + o, 64);
  }
}

uint16_t uiBlend(uint16_t a, uint16_t b, int t) {
  const int ar = a >> 11, ag = (a >> 5) & 63, ab = a & 31, br = b >> 11, bg = (b >> 5) & 63, bb = b & 31;
  return (uint16_t)((((ar * (16 - t) + br * t) >> 4) << 11) | (((ag * (16 - t) + bg * t) >> 4) << 5) |
                    ((ab * (16 - t) + bb * t) >> 4));
}

static inline void blendPixel(int x, int y, uint16_t colour, int t) {
  if ((unsigned)x >= UI_W || (unsigned)y >= UI_H || t <= 0)
    return;
  uint16_t *p = target + y * UI_W + x;
  *p = t >= 16 ? colour : uiBlend(*p, colour, t);
}

void uiFillRect(int x, int y, int w, int h, uint16_t colour) {
  if (x < 0) {
    w += x;
    x = 0;
  }
  if (y < 0) {
    h += y;
    y = 0;
  }
  w = min(w, UI_W - x);
  h = min(h, UI_H - y);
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

void uiFillRound(int x, int y, int w, int h, int radius, uint16_t colour, int alpha) {
  const float x0 = x, y0 = y, x1 = x + w, y1 = y + h;
  for (int j = 0; j < h; j++) {
    const bool edgeRow = j < radius || j >= h - radius;
    for (int i = 0; i < w; i++) {
      const int coverage =
          (!edgeRow || (i >= radius && i < w - radius)) ? 16 : roundRectCoverage(x + i, y + j, x0, y0, x1, y1, radius);
      if (coverage)
        blendPixel(x + i, y + j, colour, coverage * alpha / 16);
    }
  }
}

void uiStrokeRound(int x, int y, int w, int h, int radius, int thickness, uint16_t colour, int alpha) {
  for (int j = 0; j < h; j++) {
    for (int i = 0; i < w; i++) {
      const bool insideA = i >= thickness + radius && i < w - thickness - radius && j >= thickness && j < h - thickness;
      const bool insideB = j >= thickness + radius && j < h - thickness - radius && i >= thickness && i < w - thickness;
      if (insideA || insideB)
        continue;  // far from the outline
      const int outer = roundRectCoverage(x + i, y + j, x, y, x + w, y + h, radius);
      const int inner = roundRectCoverage(x + i, y + j, x + thickness, y + thickness, x + w - thickness,
                                          y + h - thickness, radius > thickness ? radius - thickness : 0);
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
