#include "bezel.h"

#include "display.h"
#include "romcard.h"

#include <SD.h>

// Dimmer than the handheld's picture so the frame does not compete with the game. 20 and 40 since 20 November (the owner).
const uint8_t BEZEL_LEVELS[BEZEL_LEVEL_COUNT] = {20, 40, 60, 80, 100};

uint8_t bezelTheme = 0;
uint8_t bezelLevel = 1;
bool bezelDirty = true;
bool bezelOn = false;
uint32_t bezelDraws = 0;

// The borders the firmware drew itself until 26 November, by their old numbers: a game that had one finds the card file of that name
// (the project's borders/ folder holds them, one .bdr file each, made from the old drawing code). The board has no border of its own any more.
static const char *const BUILT_IN_NAMES[] = {"None",       "Shell",    "Candy",    "Hearts",   "Clouds",     "Stars",
                                             "Bubbles",    "Strawberry", "Paws", "Egg Pink", "Egg Mint",   "Egg Lime",
                                             "Egg Blue",   "Egg Purple", "Egg Yellow", "Friends", "Cow"};

const char *bezelBuiltInName(uint8_t theme) {
  return theme > 0 && theme < sizeof BUILT_IN_NAMES / sizeof BUILT_IN_NAMES[0] ? BUILT_IN_NAMES[theme] : "";
}

constexpr int PANEL_CORNER_RADIUS = 40;  // the panel's own rounded corners stay black

static inline int cornerOvershoot(int v, int size, int radius) {
  if (v < radius)
    return radius - v;
  if (v > size - 1 - radius)
    return v - (size - 1 - radius);
  return 0;
}

static inline bool outsideCorners(int x, int y) {
  const int cx = cornerOvershoot(x, LCD_WIDTH, PANEL_CORNER_RADIUS), cy = cornerOvershoot(y, LCD_HEIGHT, PANEL_CORNER_RADIUS);
  return cx * cx + cy * cy > PANEL_CORNER_RADIUS * PANEL_CORNER_RADIUS;
}

// ---- borders on the card ------------------------------------------------------------------------------------------------
constexpr uint32_t STRIP_PIXELS = (uint32_t)LCD_WIDTH * LCD_Y0 * 2 + (uint32_t)LCD_Y0 * (LCD_HEIGHT - 2 * LCD_Y0) * 2;
static uint16_t *cardStrips = nullptr;  // the chosen border: top, bottom, left, right, as in the file
static uint16_t *peekStrips = nullptr;  // the one the border list shows
static char cardName[BEZEL_CARD_NAME] = "";
static char peekName[BEZEL_CARD_NAME] = "";

// The lit frame as last worked out (prepareLitFrame): a new border has to throw it away.
static uint16_t *litFrame = nullptr;
static int litFrameTheme = -1, litFrameLevel = -1;

static uint16_t stripPixel(const uint16_t *strips, int x, int y) {
  if (!strips || outsideCorners(x, y))
    return 0;
  constexpr int R = LCD_Y0;  // frame thickness
  const uint16_t *top = strips, *bottom = top + LCD_WIDTH * R, *left = bottom + LCD_WIDTH * R, *right = left + R * (LCD_HEIGHT - 2 * R);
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

// Reads /borders/<name>.bdr into `*into` (taken in PSRAM the first time). False if it is not there or not a border file.
static bool readBorder(const char *name, uint16_t **into) {
  if (!name || !name[0] || strlen(name) >= BEZEL_CARD_NAME || strchr(name, '/'))
    return false;
  if (!*into)
    *into = (uint16_t *)heap_caps_malloc(STRIP_PIXELS * 2, MALLOC_CAP_SPIRAM);
  if (!*into)
    return false;
  const bool mounted = SD.cardType() != CARD_NONE;  // the running game's card stays mounted; else it is mounted to read
  if (!mounted && !cardMount())
    return false;
  char path[64];
  snprintf(path, sizeof path, "/borders/%s.bdr", name);
  File f = SD.open(path, FILE_READ);
  bool ok = false;
  uint8_t head[8];
  if (f && f.size() == sizeof head + STRIP_PIXELS * 2 && f.read(head, sizeof head) == sizeof head && !memcmp(head, "TBDR", 4) &&
      (head[4] | head[5] << 8) == LCD_WIDTH && (head[6] | head[7] << 8) == LCD_Y0)
    ok = f.read((uint8_t *)*into, STRIP_PIXELS * 2) == STRIP_PIXELS * 2;
  if (f)
    f.close();
  if (!mounted)
    cardUnmount();
  if (!ok)
    Serial.printf("[bezel] %s: not a border this board can read\n", path);
  return ok;
}

bool bezelLoadCard(const char *name) {
  if (!readBorder(name, &cardStrips))
    return false;
  strlcpy(cardName, name, sizeof cardName);
  bezelTheme = BEZEL_CARD;
  litFrameTheme = -1;  // the kept lit frame is of another picture
  bezelDirty = true;
  Serial.printf("[bezel] border %s\n", cardName);
  return true;
}

bool bezelPeek(const char *name) {
  if (!strcmp(name, peekName) && peekStrips)
    return true;
  peekName[0] = 0;
  if (!readBorder(name, &peekStrips))
    return false;
  strlcpy(peekName, name, sizeof peekName);
  return true;
}

uint16_t bezelPeekPixel(int x, int y) {
  return peekName[0] ? stripPixel(peekStrips, x, y) : 0;
}

const char *bezelCardName() {
  return bezelTheme == BEZEL_CARD ? cardName : "";
}

const char *bezelName() {
  return bezelTheme == BEZEL_CARD ? cardName : "None";
}

int bezelCardList(char names[][BEZEL_CARD_NAME], int max) {
  const bool mounted = SD.cardType() != CARD_NONE;
  if (!mounted && !cardMount())
    return 0;
  int n = 0;
  File dir = SD.open("/borders");
  if (dir && dir.isDirectory()) {
    for (File f = dir.openNextFile(); f && n < max; f = dir.openNextFile()) {
      const char *base = strrchr(f.name(), '/');
      base = base ? base + 1 : f.name();
      const size_t len = strlen(base);
      if (!f.isDirectory() && len > 4 && len - 4 < BEZEL_CARD_NAME && !strcasecmp(base + len - 4, ".bdr")) {
        memcpy(names[n], base, len - 4);
        names[n][len - 4] = 0;
        n++;
      }
      f.close();
    }
  }
  if (dir)
    dir.close();
  if (!mounted)
    cardUnmount();
  for (int i = 1; i < n; i++)  // by name, so the order does not depend on the card
    for (int j = i; j > 0 && strcasecmp(names[j - 1], names[j]) > 0; j--) {
      char t[BEZEL_CARD_NAME];
      strcpy(t, names[j]);
      strcpy(names[j], names[j - 1]);
      strcpy(names[j - 1], t);
    }
  return n;
}

// ---- drawing ------------------------------------------------------------------------------------------------------------

uint16_t bezelPixel(int theme, int x, int y) {
  return theme == BEZEL_CARD && cardName[0] ? stripPixel(cardStrips, x, y) : 0;
}

uint16_t bezelDim(uint16_t p) {
  const int percent = BEZEL_LEVELS[bezelLevel];
  const int r = ((p >> 11) & 31) * percent / 100, g = ((p >> 5) & 63) * percent / 100, b = (p & 31) * percent / 100;
  return (uint16_t)((r << 11) | (g << 5) | b);
}

uint16_t bezelBackground(int x, int y) {
  return (bezelOn && bezelTheme) ? bezelDim(bezelPixel(bezelTheme, x, y)) : 0;
}

// The lit frame (the whole panel, in PSRAM), dimmed to the chosen brightness: worked out once, then copied each time the screen comes on
// (the Tama-Go's call, 26 November). Kept for one border and brightness.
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
  Serial.printf("[bezel] %s %s drawn in %u ms\n", bezelName(), themed ? "lit" : "dark", (unsigned)(millis() - t0));
}

void bezelUpdate(bool screenLit) {
  if (!bezelDirty && screenLit == bezelOn)
    return;
  const bool wasDirty = bezelDirty;
  bezelDirty = false;
  if (wasDirty || (screenLit && bezelTheme) || (!screenLit && bezelOn))
    bezelDraw(screenLit);
}
