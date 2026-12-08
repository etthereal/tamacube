#include "display.h"

#include <board_panel.h>

#include "battery_meter.h"
#include "bezel.h"
#include "buttons.h"
#include "power.h"
#include "game.h"
#include "e0c6.h"
#include "tamago.h"
#include "ui.h"

#if defined(TAMA_BOARD_DEVKIT) || defined(TAMA_BOARD_LCD154)
PanelGfx *gfx = new DevkitPanel();
#else
static Arduino_DataBus *bus = new Arduino_ESP32QSPI(LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);
PanelGfx *gfx = new BoardPanel(bus, LCD_RESET, 0, LCD_WIDTH, LCD_HEIGHT, 0, 0, 0, 0);  // keeps the loading screen through a switch
#endif

// The panel out of its sleep. Arduino_CO5300::displayOn waits 120 ms after display-on and 120 more after sleep-out, and the toy stood
// still meanwhile (a Tama-Go call's first note held on: COM6, 26 November). The panel needs 5 ms after sleep-out before the next
// command; the picture is painted with the brightness at nothing (hidePainting) and that alone takes longer than its 120 ms settling.
void displayPanelWake() {
#if defined(TAMA_BOARD_DEVKIT) || defined(TAMA_BOARD_LCD154)
  gfx->displayOn();
#else
  bus->sendCommand(CO5300_C_SLPOUT);
  delay(10);
  bus->sendCommand(CO5300_C_DISPON);
#endif
}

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

void displayShowWhenLit() {
  wakeSuppressed = false;
}

// ---- the panel's brightness ---------------------------------------------------------------------------------------------------------
// The Brightness setting (1 to 5) times the game's own backlight level where it has one. The Meets / On's CONTRAST setting is a backlight
// level (four steps, 50 down to 20 % of its timer's period): with nothing listening to it, changing it in the game did nothing ("brightness
// setting doesn't work in game", 25 November). A lit screen never goes below BRIGHTNESS_FLOOR, so the lowest step of both stays readable.
constexpr int BRIGHTNESS_FLOOR = 14;
static uint8_t gameBacklight = 255;
static volatile bool backlightChanged = false;
uint8_t displayBrightnessFull() {
  const int full = gameSettings.brightness * 51 * gameBacklight / 255;
  return (uint8_t)(gameBacklight ? max(full, BRIGHTNESS_FLOOR) : 0);
}
void displaySetGameBacklight(uint8_t scale) {
  if (scale == gameBacklight)
    return;
  gameBacklight = scale;
  backlightChanged = true;
}
bool displayBacklightChanged() {
  const bool changed = backlightChanged;
  backlightChanged = false;
  return changed;
}
// The game's backlight level as it is now, and to the panel at once when it has changed on a lit screen: left to the power code it is
// written at its next look at the battery, seconds later (a setting's bar moved and the screen followed late). Not while the screen is
// coming on: that painting is done with the brightness at nothing and ends at the new level by itself. From the loop task, with no
// picture on its way to the panel.
void displayFollowGameBacklight(uint8_t scale) {
  if (scale == gameBacklight)
    return;
  displaySetGameBacklight(scale);
  if (panelOn() && !displayPaintHidden())
    gfx->setBrightness(displayBrightnessFull());
}

static BandOverlay overlay = nullptr;
static bool *overlayActive = nullptr;
static uint16_t *captureDst = nullptr;
// captureDst as it was when the picture being drawn began (renderLcd): a capture asked for halfway through a picture (the push runs on
// the other core) waits for the next one, which is drawn whole, instead of saving a half-copied picture
static uint16_t *captureNow = nullptr;
static bool captureComplete = false;

constexpr uint8_t MADCTL_REG = 0x36;
constexpr uint8_t BOOT_BRIGHTNESS = 160;

void displayApplyRotation() {
#if !defined(TAMA_BOARD_DEVKIT) && !defined(TAMA_BOARD_LCD154)
  bus->writeC8D8(MADCTL_REG, boardMadctl());
#endif
}

bool displayBegin() {
  const bool keep = boardLoadingSurvivedRestart();  // a switch's loading screen is on the panel: it stays (no reset, no clearing)
  const bool ok = gfx->begin();
  boardPanelReleasePins();
  if (!ok)
    Serial.println("gfx->begin() failed");
  displayApplyRotation();
  if (!keep) {
    gfx->setBrightness(BOOT_BRIGHTNESS);
    gfx->fillScreen(RGB565_BLACK);
  }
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

// A game that will not start: what is wrong, and the file where there is one. In the menus' look (ui.h); in plain text only when
// there is no memory for that.
void displayMessage(const char *line1, const char *line2) {
  boardLoadingForget();
  if (uiNotice("Can't start the game", line1, line2))
    return;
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

static bool webSession = false;

bool displayWebSession() {
  return webSession;
}

static void centredText(const char *text, int size, int y, uint16_t colour) {
  gfx->setTextSize(size);
  gfx->setTextColor(colour);
  gfx->setCursor((LCD_WIDTH - (int)strlen(text) * 6 * size) / 2, y);
  gfx->print(text);
}

void displayShowWebSession(bool on) {
  if (on == webSession)
    return;
  webSession = on;
  if (on) {
    gfx->setBrightness(BOOT_BRIGHTNESS);
    gfx->fillScreen(RGB565_BLACK);
    centredText("Connected", 4, 150, 0xFB19);
    centredText("to the website", 3, 200, 0xFFFF);
    centredText("Games and firmware are being", 2, 290, 0xBDF7);
    centredText("managed. Close the page or", 2, 316, 0xBDF7);
    centredText("unplug to go back.", 2, 342, 0xBDF7);
  } else {
    gfx->fillScreen(RGB565_BLACK);
    prevFlags = 0xFFFFFFFF;  // the next renderLcd draws everything again
    bezelDirty = true;
    batteryMeterInvalidate();
  }
}

// The thin lines between the dots of the real dot-matrix glass, laid over the rows just built into displayBand (rows firstY.. of the square).
// Every dot is a cell x cell block with the gap split between its first and last pixels; originY is where the first row of dots starts and
// heightY how many panel rows the dot matrix covers (the icons above and below it are printed on the glass, with no grid).
static void applyPixelGrid(int firstY, int cell, int gap, int originY, int heightY, uint16_t colour) {
  const int before = gap / 2, after = gap - before;
  for (int r = 0; r < BAND_DST; r++) {
    uint16_t *row = displayBand + (size_t)r * LCD_PX;
    if (firstY + r < originY || firstY + r >= originY + heightY)
      continue;
    const int fy = (firstY + r - originY) % cell;
    if (fy < before || fy >= cell - after) {
      for (int x = 0; x < LCD_PX; x++)
        row[x] = colour;
      continue;
    }
    for (int x0 = 0; x0 < LCD_PX; x0 += cell) {
      for (int k = 0; k < before; k++)
        row[x0 + k] = colour;
      for (int k = cell - after; k < cell && x0 + k < LCD_PX; k++)
        row[x0 + k] = colour;
    }
  }
}

// The Tama-Go's 48 x 31 picture (shades 0..3), drawn 8x in the middle of the square with its ten icons in a row above and a row below it,
// through the same bands, overlay and capture.
static void renderTamago(bool force) {
  static uint8_t previous[TAMAGO_W * TAMAGO_H], previousIcons[TAMAGO_ICONS];
  static bool havePrevious = false;
  constexpr int PICTURE_H = TAMAGO_H * 8, PICTURE_TOP = (LCD_PX - PICTURE_H) / 2, BANDS = LCD_PX / BAND_DST;
  bezelUpdate(true);
  uint8_t picture[TAMAGO_W * TAMAGO_H], icons[TAMAGO_ICONS];
  tamagoPicture(picture);
  tamagoIcons(icons);
  if (!havePrevious)
    force = true;
  const bool iconsChanged = memcmp(icons, previousIcons, sizeof icons) != 0;
  uint16_t palette[4], iconColour[4];
  for (int s = 0; s < 4; s++)
    palette[s] = tamagoColour(s);
  iconColour[0] = uiBlend(palette[0], palette[1], 4);  // an icon that is off: a faint print, so its place can be seen
  for (int s = 1; s < 4; s++)
    iconColour[s] = palette[s];
  const uint16_t gridColour = uiBlend(palette[0], palette[1], 3);

  // what a panel row shows: a picture row, a row of icon art (1000 + art row: top icons, 2000 + art row: bottom icons) or nothing
  // (the same key twice = copy the row above)
  constexpr int iconArt = TAMAGO_ICON_ART, iconScale = TAMAGO_ICON_SCALE;  // (the art is 48 x 48, drawn one to one)
  auto rowKey = [&](int y) {
    const int py = y - PICTURE_TOP, top = y - TAMAGO_ICON_TOP, bottom = y - TAMAGO_ICON_BOTTOM;
    if (py >= 0 && py < PICTURE_H)
      return py / 8;
    if (top >= 0 && top < TAMAGO_ICON_PX)
      return 1000 + top / iconScale;
    if (bottom >= 0 && bottom < TAMAGO_ICON_PX)
      return 2000 + bottom / iconScale;
    return -1;
  };
  for (int g = 0; g < BANDS; g++) {
    const int top = g * BAND_DST;
    bool dirty = force || captureNow;
    for (int r = 0; r < BAND_DST && !dirty; r++) {
      const int key = rowKey(top + r);
      if (key >= 1000 ? iconsChanged : key >= 0 && memcmp(&picture[key * TAMAGO_W], &previous[key * TAMAGO_W], TAMAGO_W))
        dirty = true;
    }
    if (!dirty)
      continue;
    for (int r = 0; r < BAND_DST; r++) {
      const int key = rowKey(top + r);
      uint16_t *row = displayBand + (size_t)r * LCD_PX;
      if (r > 0 && key == rowKey(top + r - 1)) {
        memcpy(row, row - LCD_PX, LCD_PX * 2);
        continue;
      }
      if (key >= 0 && key < 1000) {
        const uint8_t *source = &picture[key * TAMAGO_W];
        for (int x = 0; x < TAMAGO_W; x++) {
          const uint16_t c = palette[source[x]];
          for (int k = 0; k < 8; k++)
            row[x * 8 + k] = c;
        }
        continue;
      }
      for (int x = 0; x < LCD_PX; x++)
        row[x] = palette[0];
      if (key >= 1000) {
        const int first = key >= 2000 ? TAMAGO_ICONS_PER_ROW : 0, artRow = key % 1000;
        for (int i = 0; i < TAMAGO_ICONS_PER_ROW; i++) {
          const uint8_t *art = tamagoIconRow(first + i, artRow);
          const uint16_t c = iconColour[icons[first + i] & 3];
          // 48 x 48 art drawn one to one: full ink in the icon's colour, the two edge levels a third and two thirds of the way to it
          const uint16_t ink[4] = {palette[0], uiBlend(palette[0], c, 5), uiBlend(palette[0], c, 11), c};
          uint16_t *dst = row + TAMAGO_ICON_LEFT + i * TAMAGO_ICON_PITCH;
          for (int x = 0; x < iconArt; x++) {
            const int level = iconArtPixel(art, x);
            if (level)
              dst[x] = ink[level];
          }
        }
      }
    }
    applyPixelGrid(top, 8, 2, PICTURE_TOP, PICTURE_H, gridColour);
    if (overlay && overlayActive && *overlayActive)
      overlay(displayBand, LCD_Y0 + top);
    if (captureNow) {
      memcpy(captureNow + (size_t)g * BAND_DST * LCD_PX, displayBand, (size_t)BAND_DST * LCD_PX * 2);
      if (g == BANDS - 1)
        captureComplete = true;
    }
    gfx->draw16bitRGBBitmap(LCD_X0, LCD_Y0 + top, displayBand, LCD_PX, BAND_DST);
  }
  memcpy(previous, picture, sizeof previous);
  memcpy(previousIcons, icons, sizeof icons);
  havePrevious = true;
}

// The first-generation handhelds' 32 x 16 dot LCD (dots 0 or 3), drawn 12x in the middle of the square with the eight icons in a row above and
// a row below it, through the same bands, overlay and capture.
static void renderE0c6(bool force) {
  static uint8_t previous[E0C6_W * E0C6_H], previousIcons[E0C6_ICONS];
  static bool havePrevious = false;
  constexpr int BANDS = LCD_PX / BAND_DST;
  bezelUpdate(true);
  uint8_t picture[E0C6_W * E0C6_H], icons[E0C6_ICONS];
  e0c6Picture(picture);
  e0c6Icons(icons);
  if (!havePrevious)
    force = true;
  const bool iconsChanged = memcmp(icons, previousIcons, sizeof icons) != 0;
  uint16_t palette[4], iconColour[4];
  for (int s = 0; s < 4; s++)
    palette[s] = tamagoColour(s);
  iconColour[0] = uiBlend(palette[0], palette[1], 4);  // an icon that is off: a faint print, so its place can be seen
  for (int s = 1; s < 4; s++)
    iconColour[s] = palette[s];
  const uint16_t gridColour = uiBlend(palette[0], palette[1], 3);

  // what a panel row shows: a picture row, a row of icon art (1000 + art row: top icons, 2000 + art row: bottom icons) or nothing
  constexpr int iconArt = E0C6_ICON_ART, iconScale = E0C6_ICON_SCALE;  // (the art is 48 x 48, drawn one to one)
  auto rowKey = [&](int y) {
    const int py = y - E0C6_PICTURE_TOP, top = y - E0C6_ICON_TOP, bottom = y - E0C6_ICON_BOTTOM;
    if (py >= 0 && py < E0C6_PICTURE_H)
      return py / E0C6_SCALE;
    if (top >= 0 && top < E0C6_ICON_PX)
      return 1000 + top / iconScale;
    if (bottom >= 0 && bottom < E0C6_ICON_PX)
      return 2000 + bottom / iconScale;
    return -1;
  };
  for (int g = 0; g < BANDS; g++) {
    const int top = g * BAND_DST;
    bool dirty = force || captureNow;
    for (int r = 0; r < BAND_DST && !dirty; r++) {
      const int key = rowKey(top + r);
      if (key >= 1000 ? iconsChanged : key >= 0 && memcmp(&picture[key * E0C6_W], &previous[key * E0C6_W], E0C6_W))
        dirty = true;
    }
    if (!dirty)
      continue;
    for (int r = 0; r < BAND_DST; r++) {
      const int key = rowKey(top + r);
      uint16_t *row = displayBand + (size_t)r * LCD_PX;
      if (r > 0 && key == rowKey(top + r - 1)) {
        memcpy(row, row - LCD_PX, LCD_PX * 2);
        continue;
      }
      if (key >= 0 && key < 1000) {
        const uint8_t *source = &picture[key * E0C6_W];
        for (int x = 0; x < E0C6_W; x++) {
          const uint16_t c = palette[source[x]];
          for (int k = 0; k < E0C6_SCALE; k++)
            row[x * E0C6_SCALE + k] = c;
        }
        continue;
      }
      for (int x = 0; x < LCD_PX; x++)
        row[x] = palette[0];
      if (key >= 1000) {
        const int first = key >= 2000 ? E0C6_ICONS_PER_ROW : 0, artRow = key % 1000;
        for (int i = 0; i < E0C6_ICONS_PER_ROW; i++) {
          const uint8_t *art = e0c6IconRow(first + i, artRow);
          const uint16_t c = iconColour[icons[first + i] & 3];
          // 48 x 48 art drawn one to one: full ink in the icon's colour, the two edge levels a third and two thirds of the way to it
          const uint16_t ink[4] = {palette[0], uiBlend(palette[0], c, 5), uiBlend(palette[0], c, 11), c};
          uint16_t *dst = row + E0C6_ICON_LEFT + i * E0C6_ICON_PITCH;
          for (int x = 0; x < iconArt; x++) {
            const int level = iconArtPixel(art, x);
            if (level)
              dst[x] = ink[level];
          }
        }
      }
    }
    applyPixelGrid(top, E0C6_SCALE, 3, E0C6_PICTURE_TOP, E0C6_PICTURE_H, gridColour);
    if (overlay && overlayActive && *overlayActive)
      overlay(displayBand, LCD_Y0 + top);
    if (captureNow) {
      memcpy(captureNow + (size_t)g * BAND_DST * LCD_PX, displayBand, (size_t)BAND_DST * LCD_PX * 2);
      if (g == BANDS - 1)
        captureComplete = true;
    }
    gfx->draw16bitRGBBitmap(LCD_X0, LCD_Y0 + top, displayBand, LCD_PX, BAND_DST);
  }
  memcpy(previous, picture, sizeof previous);
  memcpy(previousIcons, icons, sizeof icons);
  havePrevious = true;
}

// ---- the screen timer of the monochrome games -----------------------------------------------------------------------------------------
// The real Tama-Go, Friends and first-generation toys have an LCD that never goes off, and on this AMOLED a picture lit all day and night
// is the biggest drain on the battery. Paramix's T7Emu (Paramix-Studio/t7/src/app/main.c) turns its screen off after a set time without a
// key, and on with a key (which only wakes it) or when the bell icon comes on; this does the same. "Always on" keeps the toy's own way.
constexpr uint32_t MONO_SCREEN_OFF_MS = 60000;
static bool monoDark = false, monoPaintedDark = false;

bool displayMonoScreenTick() {
  static bool callBefore = false;
  static uint32_t litSince = 0;
  const uint32_t ms = millis();
  bool call;  // the attention icon (the last one on both toys) is on
  if (game.isTamago) {
    uint8_t icons[TAMAGO_ICONS];
    tamagoIcons(icons);
    call = icons[TAMAGO_ICONS - 1] != 0;
  } else {
    uint8_t icons[E0C6_ICONS];
    e0c6Icons(icons);
    call = icons[E0C6_ICONS - 1] != 0;
  }
  const bool calling = call && !callBefore;
  callBefore = call;
  // Any sound wakes it too, and keeps it lit a minute: a call whose icon was already on (an earlier one not seen to) beeped with the screen
  // left dark (the P2, 20 November).
  static uint32_t tonesSeen = E->tone_ev_w;
  const bool sound = E->tone_ev_w != tonesSeen;
  tonesSeen = E->tone_ev_w;
  const bool alwaysOn = gameSettings.screenMode == SCREEN_ALWAYS_ON;
  if (!litSince)
    litSince = ms ? ms : 1;
  bool wokeNow = false;
  if (monoDark) {
    const bool key = !buttonsIdle();
    if (key || calling || sound || alwaysOn) {
      monoDark = false;
      wokeNow = true;
      litSince = ms ? ms : 1;
      if (key) {  // the key only wakes the screen: the game does not see it
        buttonsClear();
        buttonsSwallowUntilReleased(KEY_A | KEY_B | KEY_C);
      }
      Serial.printf("[screen] on: %s\n", key ? "a key" : calling ? "the Tamagotchi calls" : sound ? "a sound" : "always on");
    }
  } else if (!alwaysOn) {
    if (sound || calling)
      litSince = ms ? ms : 1;
    const uint32_t keyMs = buttonsLastActivityMs();
    const uint32_t since = keyMs && (int32_t)(keyMs - litSince) > 0 ? keyMs : litSince;
    if (ms - since > MONO_SCREEN_OFF_MS) {
      monoDark = true;
      Serial.println("[screen] no key for a minute: off until a key or a call");
    }
  }
  E->stay_awake = !monoDark;  // what panelOn() looks at
  E->lcd.sleep_out = true;
  E->lcd.disp_on = !monoDark;
  // The panel itself on at once, and painted once. Left to the power step after the game's pass, the screen was painted while the panel
  // was still switched off (lost), then all again: two frames (2 x 200 ms) that stopped the toy at the first note of a call, which held on
  // for most of a second and the next three came out in a rush (the user's "notification too slow", COM6, 26 November).
  if (wokeNow)
    powerWakePanel();
  return monoDark;
}

// ---- the screen coming on, painted out of sight -------------------------------------------------------------------------------------
// The frame's four strips and then the picture take about 160 ms to paint, and on a lit panel that was seen piece by piece: the shell's
// strips around a black middle for eight camera frames, then the picture filling in from the top (the user's video of the P's leaving
// idle, 23 November). So for that one painting the panel's brightness goes to nothing and comes back when the whole screen is there. The
// screen coming on counts as a key for the dimming (power.cpp updateDimming, which leaves the brightness alone meanwhile), so it comes
// back at the chosen brightness.
// Two things showed before the rest in the first build of this (the user's second video, same day): the battery meter, which the main
// loop drew as soon as the game lit its screen, one pass before this painting began, and the first rows of the shell's top strip, painted
// before the panel had taken the new brightness (it takes it a frame or two after the command). So the meter waits until the picture is
// there (displayPictureLit) and is painted here with the rest, and the painting waits BRIGHTNESS_TAKES_MS after the brightness command.
constexpr uint32_t BRIGHTNESS_TAKES_MS = 34;  // two of the panel's 60 Hz frames
static volatile bool paintHidden = false;
bool displayPaintHidden() {
  return paintHidden;
}
static void hidePainting(bool hide) {
  if (hide == paintHidden)
    return;
  if (hide) {
    paintHidden = true;
    gfx->setBrightness(0);
    delay(BRIGHTNESS_TAKES_MS);
    return;
  }
  batteryMeterPaint();
  gfx->setBrightness(displayBrightnessFull());
  paintHidden = false;
}

// A menu closing over a classic game or the Tama-Go: the screen is cleared and the shell and the picture painted again, and on the lit
// panel that was seen being drawn (the user, 3 December, leaving a menu over the Angel). It is painted out of sight as a screen coming
// on is: the brightness to nothing now, before the clearing, and back once the whole picture is there (renderLcd, comingOn).
void displayResumeOutOfSight() {
  if (!(game.isTamago || game.isE0c6) || !panelOn() || webSession)
    return;
  monoPaintedDark = true;
  hidePainting(true);
}

// A whole screen of the menus pushed over the game: at 8 rows a push it was seen wiping down the lit panel (the user, 3 December: the
// menu "comes down diagonally from the top"). The brightness goes to nothing for the push and comes back when it is all there. Unlike
// hidePainting the battery meter is not painted: the menu's sheet covers it.
void displayHideMenuPush(bool hide) {
  if (hide == paintHidden)
    return;
  if (hide) {
    paintHidden = true;
    gfx->setBrightness(0);
    delay(BRIGHTNESS_TAKES_MS);
    return;
  }
  gfx->setBrightness(displayBrightnessFull());
  paintHidden = false;
}

// The game's screen is lit and its picture is on the panel (not: lit, and the painting still to come or under way).
bool displayPictureLit() {
  if (paintHidden)
    return false;
  if (game.isTamago || game.isE0c6)
    return !monoPaintedDark;
  return prevFlags == 0xFFFFFFFF || (prevFlags & 1);
}

void renderLcd(bool force) {
  if (webSession)  // the notice is up: the picture waits behind it
    return;
  captureNow = captureDst;
  if (game.isTamago || game.isE0c6) {
    if (!panelOn() && !captureNow) {  // the screen timer turned it off: black once, then nothing to draw
      bezelUpdate(false);
      if (!monoPaintedDark || force)
        gfx->fillRect(LCD_X0, LCD_Y0, LCD_PX, LCD_PX, RGB565_BLACK);
      monoPaintedDark = true;
      return;
    }
    const bool comingOn = monoPaintedDark;
    if (monoPaintedDark) {  // back on: the whole picture again
      monoPaintedDark = false;
      force = true;
    }
    hidePainting(comingOn);
    if (game.isTamago)
      renderTamago(force);
    else
      renderE0c6(force);
    hidePainting(false);
    return;
  }
  Lcd *lcd = &E->lcd;
  const bool lit = panelOn();
  hidePainting(lit && prevFlags != 0xFFFFFFFF && !(prevFlags & 1));  // lit now, dark at the last painting
  bezelUpdate(lit);

  const bool inverted = lcd->inverted, bgr = (lcd->madctl & 0x08) != 0;
  const uint32_t flags = (lit ? 1 : 0) | (inverted ? 2 : 0) | (bgr ? 4 : 0);
  if (flags != prevFlags) {  // the colour mapping changed: everything has to be drawn again
    force = true;
    prevFlags = flags;
  }
  if (captureNow)  // a capture takes every band: drawing only the changed ones never reached the last on a still picture (30 November)
    force = true;
  if (!lit && !force && !captureNow)  // dark and already painted black: nothing the game does can change the panel
    return;

  constexpr int BANDS = PANEL_H / BAND_SRC;
  for (int g = 0; g < BANDS; g++) {
    const int y0 = g * BAND_SRC;
    if (!force && !memcmp(&lcd->gram[y0][0], &prevFrame[y0][0], BAND_SRC * GRAM_W * 2))
      continue;
    memcpy(&prevFrame[y0][0], &lcd->gram[y0][0], BAND_SRC * GRAM_W * 2);

    for (int r = 0; r < BAND_SRC; r++) {
      // from the copy just taken, not from the game's picture: the game may be drawing on its core at this moment
      scaleRow(displayBand + (size_t)r * SCALE * LCD_PX, &prevFrame[y0 + r][0], lit, inverted, bgr);
    }
    if (overlay && overlayActive && *overlayActive && lit)
      overlay(displayBand, LCD_Y0 + g * BAND_DST);
    if (captureNow) {
      memcpy(captureNow + (size_t)g * BAND_DST * LCD_PX, displayBand, (size_t)BAND_DST * LCD_PX * 2);
      if (g == BANDS - 1)
        captureComplete = true;
    }
    gfx->draw16bitRGBBitmap(LCD_X0, LCD_Y0 + g * BAND_DST, displayBand, LCD_PX, BAND_DST);
  }
  hidePainting(false);
}

// ---- the picture on the other core ---------------------------------------------------------------------------------------------

static TaskHandle_t pushTask = nullptr;
static volatile bool pushBusy = false, pushForce = false;
static volatile uint32_t pushUs = 0, pushLongestUs = 0;

static void pushTimed(bool force) {
  const uint64_t t0 = esp_timer_get_time();
  renderLcd(force);
  const uint32_t took = (uint32_t)(esp_timer_get_time() - t0);
  pushUs = pushUs + took;
  if (took > pushLongestUs)
    pushLongestUs = took;
}

static void pushTaskMain(void *) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    pushTimed(pushForce);
    pushBusy = false;
  }
}

void displayPushStart(bool force) {
  constexpr BaseType_t OTHER_CORE = 0;  // the Arduino loop (the emulator) is on core 1; the sound task shares core 0 and has priority
  if (!pushTask && xTaskCreatePinnedToCore(pushTaskMain, "panel", 8192, NULL, 1, &pushTask, OTHER_CORE) != pdPASS)
    pushTask = nullptr;
  if (!pushTask) {  // no memory for the task: on this core, as it always was
    pushTimed(force);
    return;
  }
  pushForce = force;
  pushBusy = true;
  xTaskNotifyGive(pushTask);
}

bool displayPushBusy() {
  return pushBusy;
}

uint32_t displayPushTakeUs(uint32_t *longest) {
  const uint32_t us = pushUs;
  *longest = pushLongestUs;
  pushUs = 0;
  pushLongestUs = 0;
  return us;
}
