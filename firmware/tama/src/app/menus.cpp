#include "menus.h"

#include "audio.h"
#include "battery_meter.h"
#include "bezel.h"
#include "setup_wizard.h"
#include "buttons.h"
#include "display.h"
#include "dlc.h"
#include "dlc_menu.h"
#include "game.h"
#include "romcard.h"
#include <TamaBoard.h>
#include "ui.h"

// ---- layout ------------------------------------------------------------------------------------------------------------------

constexpr int MENU_X = 30, MENU_Y = 62, MENU_W = 420, MENU_H = 372, MENU_RADIUS = 30;
constexpr int MENU_BOTTOM_EDGE = 434;          // a tap above MENU_Y or below this closes the menu
constexpr int CACHE_Y0 = 120, CACHE_Y1 = 436;  // the rows below the title: redrawn on every key press
constexpr int TITLE_Y = 108;
constexpr int FOOTER_Y = 430;

constexpr int SWITCH_ROW_TOP = 166, SWITCH_ROW_H = 54, SWITCH_VISIBLE_ROWS = 4;
constexpr int SETTINGS_ROW_TOP = 138, SETTINGS_ROW_H = 34;

constexpr uint16_t COLOUR_PANEL = uiRgb(18, 14, 38);
constexpr uint16_t COLOUR_PANEL_EDGE = uiRgb(120, 100, 200);
constexpr uint16_t COLOUR_SELECTION = uiRgb(110, 84, 214);
constexpr uint16_t COLOUR_VALUE = uiRgb(150, 230, 160);
constexpr uint16_t COLOUR_TAG = uiRgb(140, 190, 230);
constexpr uint16_t COLOUR_WARNING = uiRgb(255, 150, 150);
constexpr uint16_t COLOUR_NOTE = uiRgb(255, 140, 150);

constexpr uint32_t TAP_POLL_MS = 15;  // the touch controller is read at most this often
constexpr uint32_t NOTE_SHOWN_MS = 1800;
constexpr uint32_t SERIAL_KEY_MS = 150;  // length of a key press injected over the serial port

// ---- shared pieces -------------------------------------------------------------------------------------------------------------

// The dimmed game + translucent panel is slow to draw: it is drawn once and the lower part kept here, so a key press only
// restores that strip, draws the rows and pushes the strip.
static uint16_t *panelCache = nullptr;

static void drawDimmedGame(uint16_t *canvas) {
  memset(canvas, 0, (size_t)UI_W * UI_H * 2);
  const Lcd *lcd = &E->lcd;
  const bool lit = panelOn(), inverted = lcd->inverted, bgr = (lcd->madctl & 0x08) != 0;
  if (lit) {
    for (int y = 0; y < PANEL_H; y++) {
      for (int x = 0; x < PANEL_W; x++) {
        const uint16_t c = uiBlend(lcdToPanelColour(lcd->gram[y][x], inverted, bgr), 0, 10);
        uint16_t *d = canvas + (size_t)(LCD_Y0 + y * SCALE) * UI_W + LCD_X0 + x * SCALE;
        for (int dy = 0; dy < SCALE; dy++) {
          for (int dx = 0; dx < SCALE; dx++)
            d[dy * UI_W + dx] = c;
        }
      }
    }
  }
  if (bezelTheme) {  // the bezel as chosen (a preview: the panel covers most of it), a bit softer than live
    for (int y = 0; y < UI_H; y++) {
      const bool inPictureRows = y >= LCD_Y0 && y < LCD_Y0 + LCD_PX;
      uint16_t *row = canvas + (size_t)y * UI_W;
      for (int x = 0; x < UI_W; x++) {
        if (inPictureRows && x >= LCD_X0 && x < LCD_X0 + LCD_PX) {
          x = LCD_X0 + LCD_PX - 1;
          continue;
        }
        row[x] = uiBlend(bezelDim(bezelPixel(bezelTheme, x, y)), 0, 5);
      }
    }
  }
}

bool menuCacheAcquire() {
  if (panelCache)
    return false;
  panelCache = (uint16_t *)heap_caps_malloc((size_t)(CACHE_Y1 - CACHE_Y0) * UI_W * 2, MALLOC_CAP_SPIRAM);
  return panelCache != nullptr;
}

bool menuCacheReady() {
  return panelCache != nullptr;
}

void menuCacheRelease(bool acquired) {
  if (acquired) {
    free(panelCache);
    panelCache = nullptr;
  }
}

static void drawPanel(uint16_t *canvas, bool full) {
  if (full || !panelCache) {
    drawDimmedGame(canvas);
    uiFillRound(MENU_X, MENU_Y, MENU_W, MENU_H, MENU_RADIUS, COLOUR_PANEL, 14);
    uiStrokeRound(MENU_X, MENU_Y, MENU_W, MENU_H, MENU_RADIUS, 2, COLOUR_PANEL_EDGE, 12);
    if (panelCache)
      memcpy(panelCache, canvas + (size_t)CACHE_Y0 * UI_W, (size_t)(CACHE_Y1 - CACHE_Y0) * UI_W * 2);
  } else {
    memcpy(canvas + (size_t)CACHE_Y0 * UI_W, panelCache, (size_t)(CACHE_Y1 - CACHE_Y0) * UI_W * 2);
  }
}

static void pushPanel(uint16_t *canvas, bool full) {
  if (full)
    uiPush(canvas, 0, UI_H);
  else
    uiPush(canvas, CACHE_Y0, CACHE_Y1 - CACHE_Y0);
}

void menuDrawPanel(uint16_t *canvas, bool full) {
  drawPanel(canvas, full);
}

void menuPushPanel(uint16_t *canvas, bool full) {
  pushPanel(canvas, full);
}

// Debugging: serial 'U' inside a menu sends "[ui]#" + the 480 x 480 RGB565 canvas.
static void dumpCanvas(const uint16_t *canvas) {
  Serial.print("[ui]#");
  const uint8_t *q = (const uint8_t *)canvas;
  for (size_t o = 0; o < (size_t)UI_W * UI_H * 2; o += 64) {
    while (Serial.availableForWrite() < 64)
      delay(1);
    Serial.write(q + o, 64);
  }
}

// Serial test input inside a menu: a / b / c press that key, U dumps the canvas.
static void serviceSerial(const uint16_t *canvas) {
  while (Serial.available()) {
    const int ch = Serial.read();
    if (ch == 'a' || ch == 'b' || ch == 'c')
      buttonsInject(ch == 'a' ? KEY_A : ch == 'b' ? KEY_B : KEY_C, SERIAL_KEY_MS);
    if (ch == 'U')
      dumpCanvas(canvas);
  }
}

void menuServiceSerial(const uint16_t *canvas) {
  serviceSerial(canvas);
}

static bool pollTap(int *x, int *y) {
  static uint32_t last = 0;
  if (millis() - last < TAP_POLL_MS)
    return false;
  last = millis();
  return TOUCH_FEATURE && touchAvailable() && touchTapEvent(x, y);
}

static bool tapOutsidePanel(int ty) {
  return ty < MENU_Y || ty > MENU_BOTTOM_EDGE;
}

// ---- game selection --------------------------------------------------------------------------------------------------------

struct GameEntry {
  char name[24];
  char tag[12];  // the handheld's name
  bool isSmart;  // the Smart app (app1), not a ROM
  bool isPix;    // the Pix app (app2), not a ROM
  char path[48];
};
constexpr int MAX_ENTRIES = CARD_ROM_MAX + 2;
static GameEntry entries[MAX_ENTRIES];
static int entryCount = 0;

static bool isRunning(const GameEntry &e) {
  return !e.isSmart && !e.isPix && !strcmp(e.path, game.path);
}

static bool listFromSmart = false;  // the list was opened from the Smart app: that is the game being played
static bool listFromPix = false;    // ... or from the Pix app

// The row marked "playing" and selected when the list opens.
static bool isPlaying(const GameEntry &e) {
  return listFromSmart ? e.isSmart : listFromPix ? e.isPix : isRunning(e);
}

static void buildEntries() {
  entryCount = 0;
  for (int i = 0; i < cardRomCount && entryCount < MAX_ENTRIES; i++) {
    GameEntry &e = entries[entryCount++];
    memset(&e, 0, sizeof e);
    romLabelOf(cardRoms[i].path, e.name, 17);
    strcpy(e.path, cardRoms[i].path);
    strcpy(e.tag, ROM_PROFILES[cardRoms[i].profile].title);
  }
  if (entryCount < MAX_ENTRIES && smartAppInstalled()) {
    GameEntry &e = entries[entryCount++];
    memset(&e, 0, sizeof e);
    strcpy(e.name, "smart");  // named and tagged like the ROMs above it (it is the other app on the chip, but that is not the owner's concern)
    strcpy(e.tag, "Smart");
    e.isSmart = true;
  }
  if (entryCount < MAX_ENTRIES && pixAppInstalled()) {  // the same for the Pix app in app2
    GameEntry &e = entries[entryCount++];
    memset(&e, 0, sizeof e);
    strcpy(e.name, "pix");
    strcpy(e.tag, "Pix");
    e.isPix = true;
  }
}

static void drawGameList(uint16_t *canvas, int selected, int scroll, const char *note, bool full) {
  uiSetTarget(canvas);
  drawPanel(canvas, full);
  uiTextCentered(UI_FONT_HEAD, 240, TITLE_Y, "Switch Tamagotchi", UI_WHITE);
  if (entryCount > SWITCH_VISIBLE_ROWS) {
    char position[16];
    snprintf(position, sizeof position, "%d / %d", selected + 1, entryCount);
    uiTextCentered(UI_FONT_SMALL, 240, 140, position, UI_DIM);
  }
  for (int r = 0; r < SWITCH_VISIBLE_ROWS && scroll + r < entryCount; r++) {
    const int i = scroll + r, top = SWITCH_ROW_TOP + r * SWITCH_ROW_H;
    const GameEntry &e = entries[i];
    if (i == selected)
      uiFillRound(48, top, 384, 40, 14, COLOUR_SELECTION, 16);
    uiText(UI_FONT_BODY, 76, top + 28, e.name, UI_WHITE);
    uiTextRight(UI_FONT_SMALL, 412, top + 27, isPlaying(e) ? "playing" : e.tag,
                isPlaying(e) ? COLOUR_VALUE : COLOUR_TAG);
  }
  if (note)
    uiTextCentered(UI_FONT_BODY, 240, 412, note, COLOUR_NOTE);
  else
    uiTextCentered(UI_FONT_SMALL, 240, 414, "A  next        B  choose        C  back", UI_DIM);
}

// Returns true with `request` filled in when a game was picked; false when backed out. Draws on the menu's canvas: a ROM
// full of downloads leaves too little PSRAM for a second one.
static bool runGameList(uint16_t *canvas, SwitchRequest *request) {
  audioSilence();
  Serial.println("[swap] menu open");
  cardScan();
  buildEntries();

  bool picked = false;
  if (entryCount == 0) {
    drawGameList(canvas, 0, 0, "No ROMs on the SD card", true);
    uiPush(canvas, 0, UI_H);
    delay(NOTE_SHOWN_MS);
  } else {
    int selected = 0;
    for (int i = 0; i < entryCount; i++) {
      if (isPlaying(entries[i]))
        selected = i;
    }
    int scroll = selected >= SWITCH_VISIBLE_ROWS ? selected - SWITCH_VISIBLE_ROWS + 1 : 0;
    uint8_t previous =
        buttonsNow();  // the opening key may still be held: no edge until it is released and pressed again
    drawGameList(canvas, selected, scroll, nullptr, true);
    uiPush(canvas, 0, UI_H);
    bool done = false;
    while (!done) {
      serviceSerial(canvas);
      const uint8_t keys = buttonsNow(), pressed = keys & (uint8_t)~previous;
      previous = keys;
      int tx = 0, ty = 0;
      const bool tapped = pollTap(&tx, &ty);

      int next = selected;
      bool choose = false, back = false;
      if (pressed & KEY_A)
        next = (next + 1) % entryCount;
      if (pressed & KEY_C)
        back = true;
      if (pressed & KEY_B)
        choose = true;
      if (tapped) {
        const int row = ty >= SWITCH_ROW_TOP ? (ty - SWITCH_ROW_TOP) / SWITCH_ROW_H : -1;
        if (row >= 0 && row < SWITCH_VISIBLE_ROWS && scroll + row < entryCount && tx >= 48 && tx < 432) {
          next = scroll + row;
          choose = true;
        } else if (tapOutsidePanel(ty)) {
          back = true;
        }
      }
      if (next != selected) {
        selected = next;
        if (selected < scroll)
          scroll = selected;
        if (selected >= scroll + SWITCH_VISIBLE_ROWS)
          scroll = selected - SWITCH_VISIBLE_ROWS + 1;
        drawGameList(canvas, selected, scroll, nullptr, false);
        pushPanel(canvas, false);
      }
      if (back) {
        done = true;
      } else if (choose) {
        const GameEntry &e = entries[selected];
        request->kind = e.isSmart ? SWITCH_SMART : e.isPix ? SWITCH_PIX : (isRunning(e) ? SWITCH_RELOAD : SWITCH_ROM);
        strlcpy(request->path, e.path, sizeof request->path);
        picked = done = true;
      }
      delay(6);
    }
  }
  Serial.printf("[swap] menu closed, %s\n", picked ? "game picked" : "no choice");
  return picked;
}

// ---- settings --------------------------------------------------------------------------------------------------------------

enum SettingsRow {
  ROW_GAME,
  ROW_SCREEN,
  ROW_BRIGHTNESS,
  ROW_BEZEL,
  ROW_BEZEL_LEVEL,
  ROW_SETUP,
  ROW_DOWNLOADS,  // P's from the card only
  ROW_POWER_OFF,
  ROW_COUNT
};
static bool powerOffArmed = false;  // "Power off" was pressed once: B again does it
constexpr int SETTINGS_ROW_H_WITH_DOWNLOADS = 30;

static bool downloadsAvailable = false;  // looked up once each time the menu opens: it asks the card

static bool rowShown(int row) {
  return row != ROW_DOWNLOADS || downloadsAvailable;
}

static void drawSettings(uint16_t *canvas, int selected, bool full) {
  uiSetTarget(canvas);
  drawPanel(canvas, full);
  uiTextCentered(UI_FONT_HEAD, 240, TITLE_Y, "Menu", UI_WHITE);
  uiTextCentered(UI_FONT_SMALL, 240, 134, gameName(), UI_DIM);

  static const char *const LABELS[ROW_COUNT] = {
      "Game selection", "Screen", "Brightness", "Bezel", "Bezel brightness", TOUCH_FEATURE ? "Screen & touch setup" : "Screen direction", "Downloads", "Power off"};
  const bool downloads = rowShown(ROW_DOWNLOADS);
  const int rowH = downloads ? SETTINGS_ROW_H_WITH_DOWNLOADS : SETTINGS_ROW_H;
  int shown = 0;
  for (int i = 0; i < ROW_COUNT; i++) {
    if (!rowShown(i))
      continue;
    const int top = SETTINGS_ROW_TOP + shown++ * rowH, baseline = top + 22;
    if (i == selected)
      uiFillRound(48, top, 384, rowH - 2 > 30 ? 30 : rowH - 2, 12, COLOUR_SELECTION, 16);
    char value[24] = "";
    switch (i) {
      case ROW_GAME:
        snprintf(value, sizeof value, "%s", gameName());
        break;
      case ROW_SCREEN:
        snprintf(value, sizeof value, "%s", gameSettings.screenMode == SCREEN_ALWAYS_ON ? "Always on" : "Timer");
        break;
      case ROW_BRIGHTNESS:
        snprintf(value, sizeof value, "%d / 5", gameSettings.brightness);
        break;
      case ROW_BEZEL:
        snprintf(value, sizeof value, "%s", BEZEL_NAMES[bezelTheme]);
        break;
      case ROW_BEZEL_LEVEL:
        snprintf(value, sizeof value, "%d%%", BEZEL_LEVELS[bezelLevel]);
        break;
      case ROW_POWER_OFF:
        if (powerOffArmed)
          snprintf(value, sizeof value, "B to confirm");
        break;
    }
    uiText(UI_FONT_BODY, 76, baseline, LABELS[i], UI_WHITE);
    uiTextRight(UI_FONT_BODY, 412, baseline, value, i == ROW_POWER_OFF ? COLOUR_WARNING : COLOUR_VALUE);
  }

  switch (selected) {
    case ROW_GAME:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "Switch to another Tamagotchi.", UI_DIM);
      break;
    case ROW_SCREEN:
      if (gameSettings.screenMode == SCREEN_ALWAYS_ON) {
        uiTextCentered(UI_FONT_SMALL, 240, 388, "The Tamagotchi's screen never sleeps.", UI_DIM);
      } else {
        uiTextCentered(UI_FONT_SMALL, 240, 388, "The Tamagotchi's screen sleeps by itself and wakes", UI_DIM);
        uiTextCentered(UI_FONT_SMALL, 240, 404, "for an attention call.", UI_DIM);
      }
      break;
    case ROW_BRIGHTNESS:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "Panel brightness for this game.", UI_DIM);
      break;
    case ROW_BEZEL:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "Decoration around the picture.", UI_DIM);
      break;
    case ROW_BEZEL_LEVEL:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "How bright the bezel is: 60, 80 or 100%.", UI_DIM);
      break;
    case ROW_SETUP:
      uiTextCentered(UI_FONT_SMALL, 240, 388,
                     TOUCH_FEATURE ? "Screen direction, then four crosses to tap for touch." : "Which way up the picture is.", UI_DIM);
      break;
    case ROW_DOWNLOADS:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "Install downloads from the card.", UI_DIM);
      break;
    default:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "Saves the game and switches everything off.", UI_DIM);
      uiTextCentered(UI_FONT_SMALL, 240, 404, "Press B (the power key) to wake it.", UI_DIM);
  }
  uiTextCentered(UI_FONT_SMALL, 240, FOOTER_Y, "A  next        B  change        C  back", UI_DIM);
}

// Changes the setting of a row; returns true when the frame behind the panel has to be redrawn (the bezel preview).
static bool changeSetting(int row) {
  switch (row) {
    case ROW_SCREEN:
      gameSettings.screenMode = gameSettings.screenMode ? SCREEN_TIMER : SCREEN_ALWAYS_ON;
      E->stay_awake = gameSettings.screenMode == SCREEN_ALWAYS_ON;
      gameSaveSetting("scr", gameSettings.screenMode);
      Serial.printf("[settings] screen: %s\n", gameSettings.screenMode ? "always on" : "timer (default)");
      return false;
    case ROW_BRIGHTNESS:
      gameSettings.brightness =
          gameSettings.brightness >= BRIGHTNESS_MAX ? BRIGHTNESS_MIN : gameSettings.brightness + 1;
      gfx->setBrightness((uint8_t)(gameSettings.brightness * 51));
      gameSaveSetting("brt", gameSettings.brightness);
      Serial.printf("[settings] brightness: %d / 5\n", gameSettings.brightness);
      return false;
    case ROW_BEZEL:
      bezelTheme = (uint8_t)((bezelTheme + 1) % BEZEL_COUNT);
      bezelDirty = true;
      gameSaveSetting("bez", bezelTheme);
      Serial.printf("[settings] bezel: %s\n", BEZEL_NAMES[bezelTheme]);
      return true;
    case ROW_BEZEL_LEVEL:
      bezelLevel = (uint8_t)((bezelLevel + 1) % BEZEL_LEVEL_COUNT);
      bezelDirty = true;
      gameSaveSetting("bzd", bezelLevel);
      Serial.printf("[settings] bezel brightness: %d%%\n", BEZEL_LEVELS[bezelLevel]);
      return true;
    default:
      return false;
  }
}

bool menuRunGameList(SwitchRequest *request, bool openedFromSmart, bool openedFromPix) {
  uint16_t *canvas = uiCanvasAlloc();
  if (!canvas)
    return false;
  panelCache = (uint16_t *)heap_caps_malloc((size_t)(CACHE_Y1 - CACHE_Y0) * UI_W * 2, MALLOC_CAP_SPIRAM);
  listFromSmart = openedFromSmart;
  listFromPix = openedFromPix && !openedFromSmart;
  const bool picked = runGameList(canvas, request);
  listFromSmart = listFromPix = false;
  uiCanvasFree(canvas);
  free(panelCache);
  panelCache = nullptr;
  return picked;
}

bool menuRun(SwitchRequest *request) {
  uint16_t *canvas = uiCanvasAlloc();
  if (!canvas)
    return false;
  panelCache = (uint16_t *)heap_caps_malloc((size_t)(CACHE_Y1 - CACHE_Y0) * UI_W * 2, MALLOC_CAP_SPIRAM);
  audioSilence();
  powerOffArmed = false;
  downloadsAvailable = dlcAvailable();
  Serial.printf("[settings] menu open, PSRAM free %u, largest block %u\n",
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));

  int selected = 0;
  bool done = false, picked = false, redrawAll = false;
  const uint8_t screenModeBefore = gameSettings.screenMode;
  uint8_t previous = buttonsNow();  // the opening key may still be held
  drawSettings(canvas, selected, true);
  uiPush(canvas, 0, UI_H);
  while (!done) {
    serviceSerial(canvas);
    const uint8_t keys = buttonsNow(), pressed = keys & (uint8_t)~previous;
    previous = keys;
    int tx = 0, ty = 0;
    const bool tapped = pollTap(&tx, &ty);

    bool change = (pressed & KEY_B) != 0, back = (pressed & KEY_C) != 0, redraw = false;
    if (pressed & KEY_A) {
      do
        selected = (selected + 1) % ROW_COUNT;
      while (!rowShown(selected));
      redraw = true;
      powerOffArmed = false;
    }
    if (tapped) {
      if (ty >= SETTINGS_ROW_TOP && ty < SETTINGS_ROW_TOP + SETTINGS_ROW_H * ROW_COUNT && tx >= 48 && tx < 432) {
        selected = (ty - SETTINGS_ROW_TOP) / SETTINGS_ROW_H;
        change = redraw = true;
      } else if (tapOutsidePanel(ty)) {
        back = true;
      }
    }
    if (change) {
      if (selected == ROW_GAME) {
        picked = runGameList(canvas, request);  // backing out of the list returns here
        if (picked)
          done = true;
        previous = buttonsNow();
        redrawAll = true;
      } else if (selected == ROW_POWER_OFF) {
        if (!powerOffArmed)
          powerOffArmed = true;  // the first press asks, the second switches off
        else
          lifecyclePowerOff();
      } else if (selected == ROW_DOWNLOADS) {
        dlcMenuRun(canvas);  // backing out returns here
        previous = buttonsNow();
        redrawAll = true;
      } else if (selected == ROW_SETUP) {
        setupWizardRun(canvas);  // takes over the panel
        buttonsReloadRotation();
        bezelDirty = true;
        previous = buttonsNow();
        redrawAll = true;
      } else if (changeSetting(selected)) {
        redrawAll = true;  // the bezel preview behind the panel changed
      }
      redraw = true;
    }
    if (redraw) {
      drawSettings(canvas, selected, redrawAll);
      pushPanel(canvas, redrawAll);
      redrawAll = false;
    }
    if (back)
      done = true;
    delay(6);
  }
  uiCanvasFree(canvas);
  free(panelCache);
  panelCache = nullptr;
  // The screen was set to "always on" while the handheld was asleep: wake it.
  if (gameSettings.screenMode == SCREEN_ALWAYS_ON && screenModeBefore == SCREEN_TIMER &&
      !(E->lcd.sleep_out && E->lcd.disp_on)) {
    buttonsInject(KEY_C, SERIAL_KEY_MS);
  }
  Serial.println("[settings] menu closed");
  return picked;
}

constexpr uint32_t HOLD_TO_OPEN_MS = 2000;

bool menuCheckHold() {
  static uint32_t heldSince = 0;
  if ((buttonsHeld() & (KEY_A | KEY_B | KEY_C)) != KEY_C) {
    heldSince = 0;
    return false;
  }
  if (!heldSince) {
    heldSince = millis();
    return false;
  }
  if (millis() - heldSince <= HOLD_TO_OPEN_MS)
    return false;
  heldSince = 0;
  SwitchRequest request;
  if (menuRun(&request))
    lifecycleSwitch(request);  // does not return
  lifecycleResume();
  return true;
}
