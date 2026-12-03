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
// (one .bdr file each, made from the old drawing code; the project's borders/ folder held them all until 2 December and now keeps Cow).
// The board has no border of its own any more.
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
static char cardName[BEZEL_CARD_NAME] = "";
static char peekName[BEZEL_CARD_NAME] = "";

// The lit frame as last worked out (prepareLitFrame): a new border has to throw it away.
static uint16_t *litFrame = nullptr;
static int litFrameTheme = -1, litFrameLevel = -1;
constexpr size_t LIT_FRAME_LEAVES = 1200000;  // free PSRAM that must remain once the lit frame is taken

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
  if (!*into) {
    Serial.printf("[bezel] no memory for a border (%u free)\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return false;
  }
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

// The border list's picture is 128 pixels across, a pixel of every three or four of the panel's. So the border it shows is kept at a third of
// the size each way (18 KB) and read from the card a row at a time. It used to be read whole into 166 KB of its own, next to the chosen
// border's 166 KB: with a big On game loaded and the menu open about 150 KB are left, and every border showed "Can't read" (the owner's
// board, the Wonder Garden, 26 November).
constexpr int PEEK_DIV = 3, PEEK_W = LCD_WIDTH / PEEK_DIV, PEEK_R = LCD_Y0 / PEEK_DIV, PEEK_SIDE = (LCD_HEIGHT - 2 * LCD_Y0) / PEEK_DIV;
constexpr uint32_t PEEK_PIXELS = (uint32_t)PEEK_W * PEEK_R * 2 + (uint32_t)PEEK_R * PEEK_SIDE * 2;
static_assert(LCD_WIDTH % PEEK_DIV == 0 && LCD_Y0 % PEEK_DIV == 0 && LCD_HEIGHT == LCD_WIDTH, "the small border's geometry");
static uint16_t *peekSmall = nullptr;  // top, bottom, left, right, like the file, every third pixel of every third row

bool bezelPeek(const char *name) {
  if (!strcmp(name, peekName) && peekSmall)
    return true;
  peekName[0] = 0;
  if (!name || !name[0] || strlen(name) >= BEZEL_CARD_NAME || strchr(name, '/'))
    return false;
  if (!peekSmall)
    peekSmall = (uint16_t *)heap_caps_malloc(PEEK_PIXELS * 2, MALLOC_CAP_SPIRAM);
  uint16_t *row = (uint16_t *)malloc(LCD_WIDTH * 2);
  const bool mounted = SD.cardType() != CARD_NONE;
  bool ok = false;
  if (peekSmall && row && (mounted || cardMount())) {
    char path[64];
    snprintf(path, sizeof path, "/borders/%s.bdr", name);
    File f = SD.open(path, FILE_READ);
    uint8_t head[8];
    if (f && f.size() == sizeof head + STRIP_PIXELS * 2 && f.read(head, sizeof head) == sizeof head && !memcmp(head, "TBDR", 4) &&
        (head[4] | head[5] << 8) == LCD_WIDTH && (head[6] | head[7] << 8) == LCD_Y0) {
      ok = true;
      uint16_t *out = peekSmall;
      uint32_t at = sizeof head;  // where the strip being read starts in the file
      for (int strip = 0; strip < 4 && ok; strip++) {
        const int width = strip < 2 ? LCD_WIDTH : LCD_Y0, rows = strip < 2 ? LCD_Y0 : LCD_HEIGHT - 2 * LCD_Y0;
        for (int r = PEEK_DIV / 2; r < rows && ok; r += PEEK_DIV) {
          ok = f.seek(at + (uint32_t)r * width * 2) && f.read((uint8_t *)row, width * 2) == width * 2;
          for (int c = PEEK_DIV / 2; c < width; c += PEEK_DIV)
            *out++ = row[c];
        }
        at += (uint32_t)rows * width * 2;
      }
    }
    if (f)
      f.close();
    if (!mounted)
      cardUnmount();
  }
  free(row);
  if (!ok) {
    Serial.printf("[bezel] /borders/%s.bdr: %s\n", name, peekSmall ? "not a border this board can read" : "no memory for its picture");
    return false;
  }
  strlcpy(peekName, name, sizeof peekName);
  return true;
}

uint16_t bezelPeekPixel(int x, int y) {
  if (!peekName[0] || !peekSmall || x < 0 || y < 0 || x >= LCD_WIDTH || y >= LCD_HEIGHT || outsideCorners(x, y))
    return 0;
  const uint16_t *top = peekSmall, *bottom = top + PEEK_W * PEEK_R, *left = bottom + PEEK_W * PEEK_R, *right = left + PEEK_R * PEEK_SIDE;
  if (y < LCD_Y0)
    return top[(y / PEEK_DIV) * PEEK_W + x / PEEK_DIV];
  if (y >= LCD_HEIGHT - LCD_Y0)
    return bottom[((y - (LCD_HEIGHT - LCD_Y0)) / PEEK_DIV) * PEEK_W + x / PEEK_DIV];
  if (x < LCD_Y0)
    return left[((y - LCD_Y0) / PEEK_DIV) * PEEK_R + x / PEEK_DIV];
  if (x >= LCD_WIDTH - LCD_Y0)
    return right[((y - LCD_Y0) / PEEK_DIV) * PEEK_R + (x - (LCD_WIDTH - LCD_Y0)) / PEEK_DIV];
  return 0;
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
  // Only where memory is plentiful (the Tama-Go and the classic games it was made for): it is 461 KB, and the menu needs about 710 KB
  // when it opens. With an On game loaded 730 KB are free beside the border; taken from that, the menu could not open any more.
  if (!litFrame && heap_caps_get_free_size(MALLOC_CAP_SPIRAM) >= (size_t)LCD_WIDTH * LCD_HEIGHT * 2 + LIT_FRAME_LEAVES)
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
// `solid` >= 0: that one colour instead of the border. `white` > 0: the border (or black) mixed that far towards white, 255 = white
// (the screenshot flash fading out).
static uint16_t towardsWhite(uint16_t p, uint8_t white) {
  int r = p >> 11, g = (p >> 5) & 0x3F, b = p & 0x1F;
  r += (31 - r) * white / 255;
  g += (63 - g) * white / 255;
  b += (31 - b) * white / 255;
  return (uint16_t)(r << 11 | g << 5 | b);
}

static void fillFrameRect(int x0, int y0, int w, int h, bool lit, int solid = -1, uint8_t white = 0) {
  if (!displayBand)
    return;
  const int rowsPerPush = max(2, ((LCD_PX * BAND_DST) / w) & ~1);
  for (int y = y0; y < y0 + h; y += rowsPerPush) {
    const int rows = min(rowsPerPush, y0 + h - y);
    for (int r = 0; r < rows; r++) {
      if (solid >= 0) {
        for (int c = 0; c < w; c++)
          displayBand[r * w + c] = (uint16_t)solid;
        continue;
      }
      if (lit && litFrame && litFrameTheme == bezelTheme && litFrameLevel == bezelLevel)
        memcpy(displayBand + r * w, litFrame + (size_t)(y + r) * LCD_WIDTH + x0, (size_t)w * 2);
      else
        for (int c = 0; c < w; c++)
          displayBand[r * w + c] = lit ? bezelDim(bezelPixel(bezelTheme, x0 + c, y + r)) : 0;
      if (white)
        for (int c = 0; c < w; c++)
          displayBand[r * w + c] = towardsWhite(displayBand[r * w + c], white);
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

// The screenshot flash (bezelFlash): the frame snaps to white, holds, then fades back into the border (or black) in a few steps, like a
// camera's flash. A single 0.15 s white frame looked like a glitch (the owner, 30 November). Drawn here, by whatever draws the game's
// picture (the other core for most games), so it never paints at the same time as the picture. Each step is one frame paint, ~25 ms.
struct FlashStep {
  uint16_t atMs;
  uint8_t white;  // 255 = white
};
static const FlashStep FLASH_STEPS[] = {{0, 255}, {140, 190}, {220, 120}, {300, 55}};
constexpr uint32_t FLASH_END_MS = 380;
constexpr int FLASH_STEP_COUNT = sizeof FLASH_STEPS / sizeof FLASH_STEPS[0];
static volatile uint32_t flashStartMs = 0;
static int flashStepShown = -1;

void bezelFlash() {
  flashStepShown = -1;
  flashStartMs = millis() | 1;
}

static void drawFrameMixed(int solid, uint8_t white) {
  const bool themed = bezelTheme != 0 && solid < 0;
  if (themed)
    prepareLitFrame();
  fillFrameRect(0, 0, LCD_WIDTH, LCD_Y0, themed, solid, white);
  fillFrameRect(0, LCD_Y0 + LCD_PX, LCD_WIDTH, LCD_HEIGHT - LCD_Y0 - LCD_PX, themed, solid, white);
  fillFrameRect(0, LCD_Y0, LCD_X0, LCD_PX, themed, solid, white);
  fillFrameRect(LCD_X0 + LCD_PX, LCD_Y0, LCD_WIDTH - LCD_X0 - LCD_PX, LCD_PX, themed, solid, white);
}

void bezelUpdate(bool screenLit) {
  const uint32_t start = flashStartMs;
  if (start) {
    const uint32_t elapsed = millis() - start;
    if (screenLit && elapsed < FLASH_END_MS) {
      int step = 0;
      while (step + 1 < FLASH_STEP_COUNT && elapsed >= FLASH_STEPS[step + 1].atMs)
        step++;
      if (step != flashStepShown) {
        if (FLASH_STEPS[step].white == 255)
          drawFrameMixed(0xFFFF, 0);
        else
          drawFrameMixed(-1, FLASH_STEPS[step].white);
        flashStepShown = step;
      }
      return;
    }
    // over (or the screen went dark): the border as it was
    flashStartMs = 0;
    if (flashStepShown >= 0) {
      flashStepShown = -1;
      if (bezelTheme == 0)
        drawFrameMixed(0x0000, 0);  // with no border bezelDraw paints nothing (the frame is black already, it thinks)
      bezelDirty = true;
    }
  }
  if (!bezelDirty && screenLit == bezelOn)
    return;
  const bool wasDirty = bezelDirty;
  bezelDirty = false;
  if (wasDirty || (screenLit && bezelTheme) || (!screenLit && bezelOn))
    bezelDraw(screenLit);
}
