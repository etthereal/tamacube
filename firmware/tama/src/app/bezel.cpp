#include "bezel.h"

#include "bezel_cow.h"
#include "bezel_friends.h"
#include "display.h"

const char *const BEZEL_NAMES[BEZEL_COUNT] = {"None",     "Shell",    "Candy",      "Hearts",     "Clouds",
                                              "Stars",    "Bubbles",  "Strawberry", "Paws",       "Egg Pink",
                                              "Egg Mint", "Egg Lime", "Egg Blue",   "Egg Purple", "Egg Yellow",
                                              "Friends",  "Cow"};
// Dimmer than the handheld's picture so the frame does not compete with the game. 20 and 40 since 20 November (the owner).
const uint8_t BEZEL_LEVELS[BEZEL_LEVEL_COUNT] = {20, 40, 60, 80, 100};

uint8_t bezelTheme = 0;
uint8_t bezelLevel = 1;
bool bezelDirty = true;
bool bezelOn = false;
uint32_t bezelDraws = 0;

// ---- small helpers -----------------------------------------------------------------------------------------------

struct Rgb {
  uint8_t r, g, b;
};

static inline uint16_t rgb565(int r, int g, int b) {
  r = constrain(r, 0, 255);
  g = constrain(g, 0, 255);
  b = constrain(b, 0, 255);
  return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}
static inline uint16_t rgb565(Rgb c) {
  return rgb565(c.r, c.g, c.b);
}

static inline uint32_t cellHash(uint32_t x, uint32_t y) {
  uint32_t h = x * 374761393u + y * 668265263u;
  h = (h ^ (h >> 13)) * 1274126177u;
  return h ^ (h >> 16);
}

static inline bool inCircle(int px, int py, int cx, int cy, int r) {
  const int dx = px - cx, dy = py - cy;
  return dx * dx + dy * dy <= r * r;
}

static inline bool inHeart(int px, int py, int halfWidth) {  // the classic heart curve
  const float x = px / (float)halfWidth, y = -py / (float)halfWidth * 1.05f + 0.15f;
  const float a = x * x + y * y - 1.0f;
  return a * a * a - x * x * y * y * y <= 0.0f;
}

static inline bool inSparkle(int px, int py, int r) {  // a 4-point star (astroid)
  const float x = sqrtf((float)abs(px)), y = sqrtf((float)abs(py));
  return x + y <= sqrtf((float)r);
}

// How far (in pixels) a point on a side of the panel lies from the corner arc of radius `radius`: 0 outside the
// corner zone along that axis.
static inline int cornerOvershoot(int v, int size, int radius) {
  if (v < radius)
    return radius - v;
  if (v > size - 1 - radius)
    return v - (size - 1 - radius);
  return 0;
}

// Distance (pixels) from the panel's rounded outline, measured inwards.
static inline int edgeDistance(int x, int y, int radius) {
  const int ex = cornerOvershoot(x, LCD_WIDTH, radius), ey = cornerOvershoot(y, LCD_HEIGHT, radius);
  const int nearLeftTop = min(x, y), nearRightBottom = min(LCD_WIDTH - 1 - x, LCD_HEIGHT - 1 - y);
  return (ex > 0 && ey > 0) ? radius - (int)sqrtf((float)(ex * ex + ey * ey)) : min(nearLeftTop, nearRightBottom);
}

// Where a frame pixel sits: its distance from the picture, a 24 px pattern cell (odd rows shifted half a cell) with
// the offset from the cell centre, and a per-cell random number.
struct Cell {
  int x, y;
  int distance;  // from the picture, 1..48
  int shade;     // 0..255 down the panel
  int lx, ly;    // offset from the cell centre
  uint32_t hash;
};

static Cell makeCell(int x, int y) {
  Cell c;
  c.x = x;
  c.y = y;
  const int right = LCD_X0 + LCD_PX - 1, bottom = LCD_Y0 + LCD_PX - 1;
  const int dx = x < LCD_X0 ? LCD_X0 - x : (x > right ? x - right : 0);
  const int dy = y < LCD_Y0 ? LCD_Y0 - y : (y > bottom ? y - bottom : 0);
  c.distance = max(dx, dy);
  c.shade = y * 255 / (LCD_HEIGHT - 1);
  const int row = y / 24, xs = x + ((row & 1) ? 12 : 0);
  c.lx = xs % 24 - 12;
  c.ly = y % 24 - 12;
  c.hash = cellHash((uint32_t)(xs / 24), (uint32_t)row);
  return c;
}

// ---- themes: each returns the colour of one frame pixel ---------------------------------------------------------------

static uint16_t shellPixel(
    const Cell &c) {  // pearly pink-to-lilac with a shadow and a highlight line round the picture
  if (c.distance <= 2)
    return rgb565(255, 255, 255);
  if (c.distance <= 5)
    return rgb565(150, 110, 170);
  int r = 255 - c.shade / 8, g = 200 - c.shade / 6, b = 225 + c.shade / 12;
  if (((c.x / 16 + c.y / 16) & 1) == 0) {
    r -= 6;
    g -= 6;
    b -= 4;
  }
  return rgb565(r, g, b);
}

static uint16_t candyPixel(const Cell &c) {  // diagonal pink and cream stripes
  if (c.distance <= 2)
    return rgb565(255, 255, 255);
  if (c.distance <= 4)
    return rgb565(230, 90, 140);
  return (((c.x + c.y) / 14) & 1) ? rgb565(255, 160, 195) : rgb565(255, 244, 232);
}

static uint16_t heartsPixel(const Cell &c) {  // pink with white and hot-pink hearts
  if (c.distance <= 2)
    return rgb565(255, 250, 252);
  if (c.distance <= 4)
    return rgb565(255, 105, 160);
  const int size = (c.hash & 1) ? 9 : 6;
  if (inHeart(c.lx, c.ly, size))
    return (c.hash & 2) ? rgb565(255, 248, 250) : rgb565(255, 95, 150);
  return rgb565(255, 200 - c.shade / 10, 222 - c.shade / 12);
}

static uint16_t cloudsPixel(const Cell &c) {  // sky blue with fluffy white clouds
  if (c.distance <= 2)
    return rgb565(255, 255, 255);
  if (c.distance <= 4)
    return rgb565(110, 170, 235);
  if (c.hash % 3 != 0) {
    const bool cloud = inCircle(c.lx, c.ly + 1, 0, 0, 6) || inCircle(c.lx, c.ly + 1, -7, 3, 5) ||
                       inCircle(c.lx, c.ly + 1, 7, 3, 5) || (c.ly >= 2 && c.ly <= 8 && c.lx >= -8 && c.lx <= 8);
    if (cloud) {
      const int underside = c.ly > 4 ? 22 : 0;
      return rgb565(255 - underside, 255 - underside / 2, 255);
    }
  }
  return rgb565(135 + c.shade / 12, 200 + c.shade / 14, 255);
}

static uint16_t starsPixel(const Cell &c) {  // lavender night with gold sparkles and tiny dots
  if (c.distance <= 2)
    return rgb565(255, 230, 130);
  if (c.distance <= 4)
    return rgb565(120, 90, 190);
  if (inSparkle(c.lx, c.ly, (c.hash & 1) ? 12 : 8))
    return (c.hash & 2) ? rgb565(255, 236, 130) : rgb565(255, 255, 255);
  const uint32_t dot = cellHash((uint32_t)c.x, (uint32_t)c.y) % 90;
  if (dot == 0)
    return rgb565(255, 255, 255);
  if (dot == 1)
    return rgb565(190, 170, 255);
  return rgb565(135 - c.shade / 6, 105 - c.shade / 7, 205 - c.shade / 8);
}

static uint16_t bubblesPixel(const Cell &c) {  // aqua water with shiny bubbles
  if (c.distance <= 2)
    return rgb565(255, 255, 255);
  if (c.distance <= 4)
    return rgb565(70, 170, 215);
  const int radius = 4 + (int)(c.hash % 6);
  const int ox = (int)((c.hash >> 8) % 7) - 3, oy = (int)((c.hash >> 12) % 7) - 3;
  const int dx = c.lx - ox, dy = c.ly - oy, dist2 = dx * dx + dy * dy;
  if ((c.hash >> 4) % 4 != 0 && dist2 <= radius * radius) {
    if (dist2 >= (radius - 1) * (radius - 1))
      return rgb565(240, 255, 255);  // rim
    if (inCircle(c.lx, c.ly, ox - radius / 3, oy - radius / 3, 1 + radius / 4))
      return rgb565(255, 255, 255);  // shine
    return rgb565(150 + c.shade / 16, 235, 245);
  }
  return rgb565(95 + c.shade / 10, 205 - c.shade / 14, 230);
}

static uint16_t strawberryPixel(const Cell &c) {  // red skin with yellow seeds inside a leafy green ring
  if (c.distance <= 3)
    return rgb565(80, 185, 90);
  if (c.distance <= 5)
    return rgb565(45, 130, 70);
  const int sx = (c.x + ((c.y / 12) & 1) * 6) % 12 - 6, sy = c.y % 12 - 6;
  if (sx >= -1 && sx <= 1 && sy >= -2 && sy <= 2)
    return rgb565(255, 225, 120);  // seed
  return rgb565(240 - c.shade / 14, 70 + c.shade / 20, 95);
}

static uint16_t pawsPixel(const Cell &c) {  // cream with little pink paw prints
  if (c.distance <= 2)
    return rgb565(255, 255, 255);
  if (c.distance <= 4)
    return rgb565(215, 130, 140);
  const int px = (c.hash & 2) ? -c.lx : c.lx, py = c.ly;
  const bool paw = inCircle(px, py, 0, 3, 5) || inCircle(px, py, -7, -4, 2) || inCircle(px, py, -2, -8, 2) ||
                   inCircle(px, py, 3, -8, 2) || inCircle(px, py, 8, -3, 2);
  if (paw && (c.hash & 4))
    return (c.hash & 8) ? rgb565(245, 150, 165) : rgb565(205, 150, 120);
  return rgb565(255, 238 - c.shade / 20, 220 - c.shade / 16);
}

// ---- egg themes: like the toy's shell, translucent gel with faceted sparkles and a soft highlight round the window --

struct EggPalette {
  Rgb gel;     // body colour
  Rgb dark;    // sparkle facet, shadow side
  Rgb light;   // sparkle facet, lit side
  Rgb centre;  // sparkle centre
  Rgb outline;
  Rgb window;     // edge of the picture window
  Rgb highlight;  // highlight line round the window
};
static const EggPalette EGG_PALETTES[6] = {
    {{205, 40, 95},
     {125, 10, 52},
     {240, 100, 140},
     {255, 215, 228},
     {110, 12, 50},
     {60, 18, 40},
     {255, 195, 215}},                                                                                           // pink
    {{25, 175, 120}, {6, 95, 66}, {120, 230, 180}, {225, 255, 240}, {8, 90, 62}, {8, 48, 36}, {190, 255, 225}},  // mint
    {{160, 195, 30},
     {85, 115, 6},
     {222, 245, 100},
     {250, 255, 205},
     {88, 115, 10},
     {42, 58, 8},
     {236, 255, 175}},  // lime
    {{50, 125, 225},
     {16, 58, 145},
     {135, 190, 255},
     {228, 242, 255},
     {16, 58, 138},
     {10, 26, 62},
     {192, 222, 255}},  // blue
    {{150, 72, 208},
     {80, 26, 132},
     {212, 152, 255},
     {246, 228, 255},
     {76, 26, 122},
     {36, 12, 62},
     {232, 202, 255}},  // purple
    {{235, 185, 30},
     {140, 95, 5},
     {255, 225, 110},
     {255, 250, 215},
     {135, 90, 5},
     {62, 42, 6},
     {255, 240, 170}},  // yellow
};
constexpr int EGG_CORNER_RADIUS = 40;  // the panel's own curve: at 60 the four corners showed black inside the shell's window (the user's photo, 26 November)
constexpr int EGG_SPARKLE_SPACING = 26;

// Sparkles sit in a row along each side of the picture (never touching the rim): thick at the top left, thinner down
// the right side. Returns the sparkle colour at (x, y), or 0 with `found` false.
static uint16_t eggSparkle(const EggPalette &pal, int x, int y, bool *found) {
  // side 0 = top, 1 = bottom, 2 = left, 3 = right; u runs along the frame
  int side, u;
  if (y < LCD_Y0) {
    side = 0;
    u = x;
  } else if (y >= LCD_Y0 + LCD_PX) {
    side = 1;
    u = x;
  } else if (x < LCD_X0) {
    side = 2;
    u = y;
  } else {
    side = 3;
    u = y;
  }
  const int k0 = u / EGG_SPARKLE_SPACING;
  for (int k = k0 - 1; k <= k0 + 1; k++) {
    if (k < 0)
      continue;
    const uint32_t h = cellHash((uint32_t)k, (uint32_t)(side + 7));
    const int along = k * EGG_SPARKLE_SPACING + 6 + (int)(h % 14);
    const int out = 16 + (int)((h >> 6) % 18);  // distance from the picture edge
    const int r = 5 + (int)((h >> 12) % 6);
    const int cx = side <= 1 ? along : (side == 2 ? LCD_X0 - out : LCD_X0 + LCD_PX - 1 + out);
    const int cy = side >= 2 ? along : (side == 0 ? LCD_Y0 - out : LCD_Y0 + LCD_PX - 1 + out);
    const int dx = x - cx, dy = y - cy, ax = abs(dx), ay = abs(dy);
    if (ax > r || ay > r || ax * ay * 9 > r * r)
      continue;

    // density: highest at the top left, fading with the distance from it, with a second band down the right side
    const int fromCorner = (int)sqrtf((float)((cx - 20) * (cx - 20) + (cy - 20) * (cy - 20)));
    int density = fromCorner < 360 ? 150 - fromCorner / 3 : 0;
    if (cx > 400 && cy > 70 && cy < 440)
      density = max(density, 85 - (479 - cx) / 2);
    if (cy > 392 && cx < 150)
      density = max(density, 45);
    if ((int)((h >> 20) % 100) >= density)
      continue;
    if (edgeDistance(cx, cy, EGG_CORNER_RADIUS) < r + 4)
      continue;  // would touch the outline

    *found = true;
    if (ax + ay <= 2)
      return rgb565(pal.centre);
    return ((dx > 0) != (dy > 0)) ? rgb565(pal.dark) : rgb565(pal.light);
  }
  *found = false;
  return 0;
}

static uint16_t eggPixel(int palette, const Cell &c) {
  const EggPalette &pal = EGG_PALETTES[palette];
  const int R = EGG_CORNER_RADIUS;
  const int ex = cornerOvershoot(c.x, LCD_WIDTH, R), ey = cornerOvershoot(c.y, LCD_HEIGHT, R);
  if (ex * ex + ey * ey > R * R)
    return 0;
  const int edge = edgeDistance(c.x, c.y, R);
  if (edge <= 1)
    return rgb565(pal.outline);
  if (c.distance <= 1)
    return rgb565(pal.window);
  if (c.distance <= 3) {
    const int d = c.distance;
    return rgb565(pal.highlight.r - d * 16, pal.highlight.g - d * 18, pal.highlight.b - d * 12);
  }
  bool sparkle;
  const uint16_t spark = eggSparkle(pal, c.x, c.y, &sparkle);
  if (sparkle)
    return spark;

  // the gel: a little deeper towards the bottom and towards the outline, with a glossy streak at the top left
  int f = 100 - c.shade * 12 / 255;
  if (edge < 12)
    f = f * 90 / 100;
  int r = pal.gel.r * f / 100, g = pal.gel.g * f / 100, b = pal.gel.b * f / 100;
  const int diagonal = c.x + c.y;
  if (diagonal > 70 && diagonal < 190) {
    const int gloss = 28 - abs(diagonal - 130) / 2;
    if (gloss > 0) {
      r += gloss;
      g += gloss;
      b += gloss;
    }
  }
  return rgb565(r, g, b);
}

// ---- friends: the frame is a picture (the sparkly shell with the little characters), stored as four strips ------------

// A frame drawn as a picture (docs/bezel/*_border_480.png, made into four strips by docs/bezel/make_border_header.py).
static uint16_t stripPixel(const uint16_t *top, const uint16_t *bottom, const uint16_t *left, const uint16_t *right, int x, int y) {
  constexpr int R = LCD_Y0;  // frame thickness
  if (y < R)
    return top[y * LCD_WIDTH + x];
  if (y >= LCD_HEIGHT - R)
    return bottom[(y - (LCD_HEIGHT - R)) * LCD_WIDTH + x];
  if (x < R)
    return left[(y - R) * R + x];
  if (x >= LCD_WIDTH - R)
    return right[(y - R) * R + (x - (LCD_WIDTH - R))];
  return 0;
}

static uint16_t friendsPixel(int x, int y) {
  constexpr int R = LCD_Y0;  // frame thickness
  if (y < R)
    return FRIENDS_TOP[y * LCD_WIDTH + x];
  if (y >= LCD_HEIGHT - R)
    return FRIENDS_BOTTOM[(y - (LCD_HEIGHT - R)) * LCD_WIDTH + x];
  if (x < R)
    return FRIENDS_LEFT[(y - R) * R + x];
  if (x >= LCD_WIDTH - R)
    return FRIENDS_RIGHT[(y - R) * R + (x - (LCD_WIDTH - R))];
  return 0;
}

// ---- public -----------------------------------------------------------------------------------------------------------

constexpr int PANEL_CORNER_RADIUS = 40;  // the panel's own rounded corners stay black

uint16_t bezelPixel(int theme, int x, int y) {
  const int cx = cornerOvershoot(x, LCD_WIDTH, PANEL_CORNER_RADIUS);
  const int cy = cornerOvershoot(y, LCD_HEIGHT, PANEL_CORNER_RADIUS);
  if (cx * cx + cy * cy > PANEL_CORNER_RADIUS * PANEL_CORNER_RADIUS)
    return 0;
  const Cell c = makeCell(x, y);
  switch (theme) {
    case 1:
      return shellPixel(c);
    case 2:
      return candyPixel(c);
    case 3:
      return heartsPixel(c);
    case 4:
      return cloudsPixel(c);
    case 5:
      return starsPixel(c);
    case 6:
      return bubblesPixel(c);
    case 7:
      return strawberryPixel(c);
    case 8:
      return pawsPixel(c);
    case 9:
    case 10:
    case 11:
    case 12:
    case 13:
    case 14:
      return eggPixel(theme - 9, c);
    case 15:
      return friendsPixel(x, y);
    case 16:  // the owner's cow print (26 November)
      return stripPixel(COW_TOP, COW_BOTTOM, COW_LEFT, COW_RIGHT, x, y);
    default:
      return 0;
  }
}

uint16_t bezelDim(uint16_t p) {
  const int percent = BEZEL_LEVELS[bezelLevel];
  const int r = ((p >> 11) & 31) * percent / 100, g = ((p >> 5) & 63) * percent / 100, b = (p & 31) * percent / 100;
  return (uint16_t)((r << 11) | (g << 5) | b);
}

uint16_t bezelBackground(int x, int y) {
  return (bezelOn && bezelTheme) ? bezelDim(bezelPixel(bezelTheme, x, y)) : 0;
}

// The lit frame as last worked out (the whole panel, in PSRAM): working it out pixel by pixel takes about 200 ms, and it was done each
// time the screen came on, with the toy stopped meanwhile (the Tama-Go's call, 26 November). Kept for one theme and brightness.
static uint16_t *litFrame = nullptr;
static int litFrameTheme = -1, litFrameLevel = -1;

static void prepareLitFrame() {
  if (litFrameTheme == bezelTheme && litFrameLevel == bezelLevel)
    return;
  if (!litFrame)
    litFrame = (uint16_t *)heap_caps_malloc((size_t)LCD_WIDTH * LCD_HEIGHT * 2, MALLOC_CAP_SPIRAM);
  if (!litFrame)
    return;
  for (int y = 0; y < LCD_HEIGHT; y++) {
    const bool pictureRows = y >= LCD_Y0 && y < LCD_Y0 + LCD_PX;
    for (int x = 0; x < LCD_WIDTH; x++) {
      if (pictureRows && x == LCD_X0)
        x = LCD_X0 + LCD_PX;  // the picture's square is never taken from here
      litFrame[(size_t)y * LCD_WIDTH + x] = bezelDim(bezelPixel(bezelTheme, x, y));
    }
  }
  litFrameTheme = bezelTheme;
  litFrameLevel = bezelLevel;
}

// Paints one rectangle of the frame through the band buffer. x0, y0, w and h must be even: the CO5300 ignores odd windows.
static void fillFrameRect(int x0, int y0, int w, int h, bool lit) {
  if (!displayBand)
    return;
  const int rowsPerPush = max(2, ((LCD_PX * BAND_DST) / w) & ~1);
  for (int y = y0; y < y0 + h; y += rowsPerPush) {
    const int rows = min(rowsPerPush, y0 + h - y);
    for (int r = 0; r < rows; r++) {
      if (lit && litFrame && litFrameTheme == bezelTheme && litFrameLevel == bezelLevel) {
        memcpy(displayBand + r * w, litFrame + (size_t)(y + r) * LCD_WIDTH + x0, (size_t)w * 2);
        continue;
      }
      for (int c = 0; c < w; c++)
        displayBand[r * w + c] = lit ? bezelDim(bezelPixel(bezelTheme, x0 + c, y + r)) : 0;
    }
    gfx->draw16bitRGBBitmap(x0, y, displayBand, w, rows);
  }
}

void bezelDraw(bool lit) {
  const bool themed = lit && bezelTheme != 0;
  bezelOn = themed;
  const uint32_t t0 = millis();
  bezelDraws++;
  if (!themed && bezelTheme == 0 && !bezelDirty)
    return;
  if (themed)
    prepareLitFrame();
  fillFrameRect(0, 0, LCD_WIDTH, LCD_Y0, themed);                                       // top
  fillFrameRect(0, LCD_Y0 + LCD_PX, LCD_WIDTH, LCD_HEIGHT - LCD_Y0 - LCD_PX, themed);   // bottom
  fillFrameRect(0, LCD_Y0, LCD_X0, LCD_PX, themed);                                     // left
  fillFrameRect(LCD_X0 + LCD_PX, LCD_Y0, LCD_WIDTH - LCD_X0 - LCD_PX, LCD_PX, themed);  // right
  Serial.printf("[bezel] %s %s drawn in %u ms\n", BEZEL_NAMES[bezelTheme], themed ? "lit" : "dark",
                (unsigned)(millis() - t0));
}

void bezelUpdate(bool screenLit) {
  if (!bezelDirty && screenLit == bezelOn)
    return;
  const bool wasDirty = bezelDirty;
  bezelDirty = false;
  if (wasDirty || (screenLit && bezelTheme) || (!screenLit && bezelOn))
    bezelDraw(screenLit);
}
