#include "display.h"

#include "bezel.h"
#include "buttons.h"

static Arduino_DataBus *bus = new Arduino_ESP32QSPI(LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);
Arduino_CO5300 *gfx = new Arduino_CO5300(bus, LCD_RESET, 0, LCD_WIDTH, LCD_HEIGHT, 0, 0, 0, 0);

uint16_t *displayBand;
static uint16_t (*prevFrame)[GRAM_W];  // the picture as last pushed to the panel
static uint32_t prevFlags = 0xFFFFFFFF;

static bool wakeSuppressed = false;

bool panelOn() {
  if (E->stay_awake)
    return true;
  return !wakeSuppressed && E->lcd.sleep_out && E->lcd.disp_on;
}

void displayUpdateWakePolicy() {
  constexpr uint32_t SOLICITED_MS = 3000;  // a key or sound this recent explains the screen coming on
  static bool initialised = false, litBefore = false;
  static uint32_t toneCount = 0, lastToneMs = 0;
  const uint32_t ms = millis();
  if (E->tone_ev_w != toneCount) {
    toneCount = E->tone_ev_w;
    lastToneMs = ms;
  }
  const bool lit = E->stay_awake || (E->lcd.sleep_out && E->lcd.disp_on);
  const uint32_t keyMs = buttonsLastActivityMs();
  const bool asked = (keyMs && ms - keyMs < SOLICITED_MS) || (lastToneMs && ms - lastToneMs < SOLICITED_MS);
  if (!initialised) {  // boot, or a restored game: whatever the screen shows now is wanted
    initialised = true;
    litBefore = lit;
  }
  if (!lit) {
    wakeSuppressed = false;
  } else if (!litBefore) {
    wakeSuppressed = !(E->stay_awake || asked);
    if (wakeSuppressed)
      Serial.println("[screen] the game lit its screen by itself (no key, no sound): keeping it dark");
  } else if (wakeSuppressed && asked) {
    wakeSuppressed = false;
    Serial.println("[screen] key or sound: showing the screen");
  }
  litBefore = lit;
}

static BandOverlay overlay = nullptr;
static bool *overlayActive = nullptr;
static uint16_t *captureDst = nullptr;
static bool captureComplete = false;

constexpr uint8_t MADCTL_REG = 0x36;
constexpr uint8_t BOOT_BRIGHTNESS = 160;

void displayApplyRotation() {
  bus->writeC8D8(MADCTL_REG, boardMadctl());
}

bool displayBegin() {
  const bool ok = gfx->begin();
  if (!ok)
    Serial.println("gfx->begin() failed");
  displayApplyRotation();
  gfx->setBrightness(BOOT_BRIGHTNESS);
  gfx->fillScreen(RGB565_BLACK);
  return ok;
}

bool displayAllocBand() {
  if (!displayBand)
    displayBand = (uint16_t *)heap_caps_malloc(LCD_PX * BAND_DST * 2, MALLOC_CAP_DMA);
  return displayBand != nullptr;
}

bool displayAllocFrameCopy() {
  if (!prevFrame)
    prevFrame = (uint16_t (*)[GRAM_W])heap_caps_calloc(GRAM_H, GRAM_W * 2, MALLOC_CAP_SPIRAM);
  return prevFrame != nullptr;
}

void displayMessage(const char *line1, const char *line2) {
  gfx->fillScreen(RGB565_BLACK);
  gfx->setTextColor(0xFFFF);
  gfx->setTextSize(2);
  gfx->setCursor(30, 200);
  gfx->print(line1);
  if (line2) {
    gfx->setCursor(30, 232);
    gfx->print(line2);
  }
}

void displaySetOverlay(BandOverlay fn, bool *active) {
  overlay = fn;
  overlayActive = active;
}

void displayCaptureStart(uint16_t *dst) {
  captureDst = dst;
  captureComplete = false;
}
bool displayCaptureDone() {
  return captureComplete;
}
void displayCaptureStop() {
  captureDst = nullptr;
}

// One handheld row, scaled 3x horizontally into the band, then copied to make it 3 rows tall.
static void scaleRow(uint16_t *dst, const uint16_t *src, bool lit, bool inverted, bool bgr) {
  if (!lit) {
    memset(dst, 0, LCD_PX * 2);
  } else {
    for (int x = 0; x < PANEL_W; x++) {
      const uint16_t c = lcdToPanelColour(src[x], inverted, bgr);
      dst[3 * x] = dst[3 * x + 1] = dst[3 * x + 2] = c;
    }
  }
  memcpy(dst + LCD_PX, dst, LCD_PX * 2);
  memcpy(dst + 2 * LCD_PX, dst, LCD_PX * 2);
}

void renderLcd(bool force) {
  Lcd *lcd = &E->lcd;
  const bool lit = panelOn();
  bezelUpdate(lit);

  const bool inverted = lcd->inverted, bgr = (lcd->madctl & 0x08) != 0;
  const uint32_t flags = (lit ? 1 : 0) | (inverted ? 2 : 0) | (bgr ? 4 : 0);
  if (flags != prevFlags) {  // the colour mapping changed: everything has to be drawn again
    force = true;
    prevFlags = flags;
  }
  if (!lit && !force && !captureDst)  // dark and already painted black: nothing the game does can change the panel
    return;

  constexpr int BANDS = PANEL_H / BAND_SRC;
  for (int g = 0; g < BANDS; g++) {
    const int y0 = g * BAND_SRC;
    if (!force && !memcmp(&lcd->gram[y0][0], &prevFrame[y0][0], BAND_SRC * GRAM_W * 2))
      continue;
    memcpy(&prevFrame[y0][0], &lcd->gram[y0][0], BAND_SRC * GRAM_W * 2);

    for (int r = 0; r < BAND_SRC; r++) {
      scaleRow(displayBand + (size_t)r * SCALE * LCD_PX, &lcd->gram[y0 + r][0], lit, inverted, bgr);
    }
    if (overlay && overlayActive && *overlayActive && lit)
      overlay(displayBand, LCD_Y0 + g * BAND_DST);
    if (captureDst) {
      memcpy(captureDst + (size_t)g * BAND_DST * LCD_PX, displayBand, (size_t)BAND_DST * LCD_PX * 2);
      if (g == BANDS - 1)
        captureComplete = true;
    }
    gfx->draw16bitRGBBitmap(LCD_X0, LCD_Y0 + g * BAND_DST, displayBand, LCD_PX, BAND_DST);
  }
}
