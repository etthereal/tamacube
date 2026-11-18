#include "menus.h"

#include "audio.h"
#include "battery_meter.h"
#include "bezel.h"
#include "boardtime.h"
#include "setup_wizard.h"
#include "buttons.h"
#include "display.h"
#include "dlc.h"
#include "dlc_menu.h"
#include "game.h"
#include "romcard.h"
#include "e0c6.h"
#include "tamago.h"
#include <TamaBoard.h>
#include <board_games.h>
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
  if (game.isTamago) {
    tamagoDrawDimmed(canvas);
  } else if (game.isE0c6) {
    e0c6DrawDimmed(canvas);
  } else if (lit) {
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

// Serial test input inside a menu: a / b / c press that key, C holds C long enough to go back, U dumps the canvas.
static void serviceSerial(const uint16_t *canvas) {
  while (Serial.available()) {
    const int ch = Serial.read();
    if (ch == 'a' || ch == 'b' || ch == 'c')
      buttonsInject(ch == 'a' ? KEY_A : ch == 'b' ? KEY_B : KEY_C, SERIAL_KEY_MS);
    if (ch == 'C')
      buttonsInject(KEY_C, MENU_BACK_HOLD_MS + 200);
    if (ch == 'U')
      uiDumpCanvas(canvas);
  }
}

// ---- keys ------------------------------------------------------------------------------------------------------------------

constexpr uint32_t REPEAT_AFTER_MS = 450, REPEAT_EVERY_MS = 90;  // holding A runs down a long list

void menuKeysBegin(MenuKeys *k) {
  k->previous = buttonsNow();  // the key that got us here may still be held: no edge until it is released and pressed again
  k->upArmed = false;
  k->downSince = k->downRepeatedAt = k->upSince = 0;
}

uint8_t menuKeysPoll(MenuKeys *k) {
  const uint8_t keys = buttonsNow(), pressed = keys & (uint8_t)~k->previous, released = k->previous & (uint8_t)~keys;
  k->previous = keys;
  const uint32_t ms = millis();
  uint8_t events = (pressed & KEY_B) ? MENU_CHOOSE : 0;
  if (!(keys & KEY_A)) {
    k->downSince = 0;
  } else if (pressed & KEY_A) {
    k->downSince = k->downRepeatedAt = ms;
    events |= MENU_DOWN;
  } else if (k->downSince && ms - k->downSince > REPEAT_AFTER_MS && ms - k->downRepeatedAt > REPEAT_EVERY_MS) {
    k->downRepeatedAt = ms;
    events |= MENU_DOWN;
  }
  if (pressed & KEY_C) {
    k->upArmed = true;
    k->upSince = ms;
  } else if (k->upArmed && (released & KEY_C)) {  // let go in time: one row up
    k->upArmed = false;
    events |= MENU_UP;
  } else if (k->upArmed && ms - k->upSince >= MENU_BACK_HOLD_MS) {  // still held: back, and the release that follows means nothing
    k->upArmed = false;
    events |= MENU_BACK;
  }
  return events;
}

void menuKeysHint(int y, const char *choose, const char *back) {
  char line[72];
  snprintf(line, sizeof line, "A  down      B  %s      C  up      hold C  %s", choose, back);
  uiTextCentered(UI_FONT_SMALL, 240, y, line, UI_DIM);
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
static uint8_t entryGroup[MAX_ENTRIES];  // BoardGroup of each entry: Meets, Classic and Digimon are one row each, opened like a folder
static int entryCount = 0;
static int16_t rows[MAX_ENTRIES];        // what the list shows now: an entry's index, or -group for a group's row (boardGamesView)
static int rowCount = 0;
static uint8_t openGroup = BOARD_GROUP_NONE;  // the group whose games are shown, or none: the top level

static bool isRunning(const GameEntry &e) {
  return !e.isSmart && !e.isPix && !strcmp(e.path, game.path);
}

static bool listFromSmart = false;  // the list was opened from the Smart app: that is the game being played
static bool listFromPix = false;    // ... or from the Pix app

// The row marked "playing" and selected when the list opens.
static bool isPlaying(const GameEntry &e) {
  return listFromSmart ? e.isSmart : listFromPix ? e.isPix : isRunning(e);
}

// A group's row is "playing" when the game being played is in it.
static bool rowIsPlaying(int row) {
  const int16_t r = rows[row];
  if (r >= 0)
    return isPlaying(entries[r]);
  for (int i = 0; i < entryCount; i++) {
    if (entryGroup[i] == -r && isPlaying(entries[i]))
      return true;
  }
  return false;
}

static void buildEntries() {
  entryCount = 0;
  for (int i = 0; i < cardRomCount && entryCount < MAX_ENTRIES; i++) {
    GameEntry &e = entries[entryCount];
    memset(&e, 0, sizeof e);
    romLabelOf(cardRoms[i].path, e.name, 17);
    strcpy(e.path, cardRoms[i].path);
    strcpy(e.tag, cardRoms[i].group == BOARD_GROUP_DIGIMON ? "Digimon" : ROM_PROFILES[cardRoms[i].profile].title);
    entryGroup[entryCount++] = cardRoms[i].group;
  }
  if (entryCount < MAX_ENTRIES && smartAppInstalled()) {
    GameEntry &e = entries[entryCount];
    memset(&e, 0, sizeof e);
    strcpy(e.name, "smart");  // named and tagged like the ROMs above it (it is the other app on the chip, but that is not the owner's concern)
    strcpy(e.tag, "Smart");
    e.isSmart = true;
    entryGroup[entryCount++] = BOARD_GROUP_NONE;
  }
  if (entryCount < MAX_ENTRIES && pixAppInstalled()) {  // the same for the Pix app in app2
    GameEntry &e = entries[entryCount];
    memset(&e, 0, sizeof e);
    strcpy(e.name, "pix");
    strcpy(e.tag, "Pix");
    e.isPix = true;
    entryGroup[entryCount++] = BOARD_GROUP_NONE;
  }
}

// Shows the top level (BOARD_GROUP_NONE) or one group's games; returns the row to select: the playing one, else the first.
static int openView(uint8_t group) {
  openGroup = group;
  rowCount = boardGamesView(entryGroup, entryCount, group, rows, MAX_ENTRIES);
  for (int i = 0; i < rowCount; i++) {
    if (rowIsPlaying(i))
      return i;
  }
  return 0;
}

static void drawGameList(uint16_t *canvas, int selected, int scroll, const char *note, bool full) {
  uiSetTarget(canvas);
  drawPanel(canvas, full);
  uiTextCentered(UI_FONT_HEAD, 240, TITLE_Y, openGroup ? boardGroupName(openGroup) : "Switch Tamagotchi", UI_WHITE);
  if (rowCount > SWITCH_VISIBLE_ROWS) {
    char position[16];
    snprintf(position, sizeof position, "%d / %d", selected + 1, rowCount);
    uiTextCentered(UI_FONT_SMALL, 240, 140, position, UI_DIM);
  }
  for (int r = 0; r < SWITCH_VISIBLE_ROWS && scroll + r < rowCount; r++) {
    const int i = scroll + r, top = SWITCH_ROW_TOP + r * SWITCH_ROW_H;
    const bool playing = rowIsPlaying(i);
    char name[24], tag[16];
    if (rows[i] >= 0) {
      strlcpy(name, entries[rows[i]].name, sizeof name);
      strlcpy(tag, entries[rows[i]].tag, sizeof tag);
    } else {  // a group: its name, and how many games it holds
      strlcpy(name, boardGroupName(-rows[i]), sizeof name);
      snprintf(tag, sizeof tag, "%d games >", boardGroupSize(entryGroup, entryCount, -rows[i]));
    }
    if (i == selected)
      uiFillRound(48, top, 384, 40, 14, COLOUR_SELECTION, 16);
    uiText(UI_FONT_BODY, 76, top + 28, name, UI_WHITE);
    uiTextRight(UI_FONT_SMALL, 412, top + 27, playing ? "playing" : tag, playing ? COLOUR_VALUE : COLOUR_TAG);
  }
  if (note)
    uiTextCentered(UI_FONT_BODY, 240, 412, note, COLOUR_NOTE);
  else
    menuKeysHint(414, "choose", openGroup ? "all games" : "back");
}

static int scrollFor(int selected, int scroll) {
  if (selected < scroll)
    return selected;
  if (selected >= scroll + SWITCH_VISIBLE_ROWS)
    return selected - SWITCH_VISIBLE_ROWS + 1;
  return scroll;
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
    openGroup = BOARD_GROUP_NONE;
    rowCount = 0;
    drawGameList(canvas, 0, 0, "No ROMs on the SD card", true);
    uiPush(canvas, 0, UI_H);
    delay(NOTE_SHOWN_MS);
  } else {
    int selected = openView(BOARD_GROUP_NONE);
    int scroll = scrollFor(selected, 0);
    MenuKeys keys;
    menuKeysBegin(&keys);
    drawGameList(canvas, selected, scroll, nullptr, true);
    uiPush(canvas, 0, UI_H);
    bool done = false;
    while (!done) {
      serviceSerial(canvas);
      const uint8_t events = menuKeysPoll(&keys);
      int tx = 0, ty = 0;
      const bool tapped = pollTap(&tx, &ty);

      int next = menuStep(selected, events, rowCount);
      bool choose = (events & MENU_CHOOSE) != 0, back = (events & MENU_BACK) != 0;
      if (tapped) {
        const int row = ty >= SWITCH_ROW_TOP ? (ty - SWITCH_ROW_TOP) / SWITCH_ROW_H : -1;
        if (row >= 0 && row < SWITCH_VISIBLE_ROWS && scroll + row < rowCount && tx >= 48 && tx < 432) {
          next = scroll + row;
          choose = true;
        } else if (tapOutsidePanel(ty)) {
          back = true;
        }
      }
      if (next != selected) {
        selected = next;
        scroll = scrollFor(selected, scroll);
        drawGameList(canvas, selected, scroll, nullptr, false);
        pushPanel(canvas, false);
      }
      if (back && openGroup) {  // out of a group: back to every game, on the group's row
        const int16_t groupRow = -(int16_t)openGroup;
        selected = openView(BOARD_GROUP_NONE);
        for (int i = 0; i < rowCount; i++) {
          if (rows[i] == groupRow)
            selected = i;
        }
        scroll = scrollFor(selected, 0);
        drawGameList(canvas, selected, scroll, nullptr, true);  // the title changes: the whole panel
        uiPush(canvas, 0, UI_H);
        menuKeysBegin(&keys);  // C is still held
      } else if (back) {
        done = true;
      } else if (choose && rows[selected] < 0) {  // a group: its games
        Serial.printf("[swap] %s: %d games\n", boardGroupName(-rows[selected]), boardGroupSize(entryGroup, entryCount, -rows[selected]));
        selected = openView((uint8_t)-rows[selected]);
        scroll = scrollFor(selected, 0);
        drawGameList(canvas, selected, scroll, nullptr, true);  // the title changes: the whole panel
        uiPush(canvas, 0, UI_H);
      } else if (choose) {
        const GameEntry &e = entries[rows[selected]];
        request->kind = e.isSmart ? SWITCH_SMART : e.isPix ? SWITCH_PIX : (isRunning(e) ? SWITCH_RELOAD : SWITCH_ROM);
        strlcpy(request->path, e.path, sizeof request->path);
        picked = done = true;
      }
      delay(6);
    }
  }
  openGroup = BOARD_GROUP_NONE;
  Serial.printf("[swap] menu closed, %s\n", picked ? "game picked" : "no choice");
  return picked;
}

// ---- settings --------------------------------------------------------------------------------------------------------------

// ---- Tama-Go: load a figure ----------------------------------------------------------------------------------------------------

static FigureEntry figures[FIGURE_LIST_MAX];
static int figureCount = 0;

static bool figureOnStage(int row) {  // row 0 is "No figure"
  const char *path = tamagoFigurePath();
  return row == 0 ? !path[0] : !strcmp(figures[row - 1].path, path);
}

static void drawFigureList(uint16_t *canvas, int selected, int scroll, const char *note, bool full) {
  const int total = figureCount + 1;
  uiSetTarget(canvas);
  drawPanel(canvas, full);
  uiTextCentered(UI_FONT_HEAD, 240, TITLE_Y, "Load figure", UI_WHITE);
  if (total > SWITCH_VISIBLE_ROWS) {
    char position[16];
    snprintf(position, sizeof position, "%d / %d", selected + 1, total);
    uiTextCentered(UI_FONT_SMALL, 240, 140, position, UI_DIM);
  }
  for (int r = 0; r < SWITCH_VISIBLE_ROWS && scroll + r < total; r++) {
    const int i = scroll + r, top = SWITCH_ROW_TOP + r * SWITCH_ROW_H;
    if (i == selected)
      uiFillRound(48, top, 384, 40, 14, COLOUR_SELECTION, 16);
    char name[20];
    snprintf(name, sizeof name, "%.17s", i == 0 ? "No figure" : figures[i - 1].name);
    uiText(UI_FONT_BODY, 76, top + 28, name, UI_WHITE);
    const bool on = figureOnStage(i);
    uiTextRight(UI_FONT_SMALL, 412, top + 27, on ? "on stage" : (i == 0 ? "" : figures[i - 1].tag), on ? COLOUR_VALUE : COLOUR_TAG);
  }
  if (note)
    uiTextCentered(UI_FONT_BODY, 240, 412, note, COLOUR_NOTE);
  else
    menuKeysHint(414, "choose");
}

// Returns true when the stage changed (the menu then closes so the game can react).
static bool runFigureList() {
  uint16_t *canvas = uiCanvasAlloc();
  if (!canvas)
    return false;
  const bool ownCache = !panelCache;
  if (ownCache)
    panelCache = (uint16_t *)heap_caps_malloc((size_t)(CACHE_Y1 - CACHE_Y0) * UI_W * 2, MALLOC_CAP_SPIRAM);
  figureCount = tamagoListFigures(figures, FIGURE_LIST_MAX);
  Serial.printf("[figure] menu open, %d figures on the card\n", figureCount);

  int selected = 0;
  for (int i = 0; i <= figureCount; i++) {
    if (figureOnStage(i))
      selected = i;
  }
  const int total = figureCount + 1;
  int scroll = selected >= SWITCH_VISIBLE_ROWS ? selected - SWITCH_VISIBLE_ROWS + 1 : 0;
  MenuKeys keys;
  menuKeysBegin(&keys);
  drawFigureList(canvas, selected, scroll, figureCount ? nullptr : "No figures in /figures on the card", true);
  uiPush(canvas, 0, UI_H);
  bool changed = false, done = false;
  while (!done) {
    serviceSerial(canvas);
    const uint8_t events = menuKeysPoll(&keys);
    int tx = 0, ty = 0;
    const bool tapped = pollTap(&tx, &ty);

    int next = menuStep(selected, events, total);
    bool choose = (events & MENU_CHOOSE) != 0, back = (events & MENU_BACK) != 0;
    if (tapped) {
      const int row = ty >= SWITCH_ROW_TOP ? (ty - SWITCH_ROW_TOP) / SWITCH_ROW_H : -1;
      if (row >= 0 && row < SWITCH_VISIBLE_ROWS && scroll + row < total && tx >= 48 && tx < 432) {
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
      drawFigureList(canvas, selected, scroll, nullptr, false);
      pushPanel(canvas, false);
    }
    if (back) {
      done = true;
    } else if (choose) {
      if (selected == 0) {
        if (tamagoFigurePath()[0]) {
          tamagoRemoveFigure();
          changed = true;
        }
        done = true;
      } else if (tamagoInsertFigure(figures[selected - 1].path)) {
        changed = done = true;
      } else {
        drawFigureList(canvas, selected, scroll, "That is not a figure", false);
        pushPanel(canvas, false);
        delay(NOTE_SHOWN_MS);
        drawFigureList(canvas, selected, scroll, nullptr, false);
        pushPanel(canvas, false);
      }
    }
    delay(6);
  }
  uiCanvasFree(canvas);
  if (ownCache) {
    free(panelCache);
    panelCache = nullptr;
  }
  Serial.printf("[figure] menu closed, %s\n", changed ? "stage changed" : "no change");
  return changed;
}

enum SettingsRow {
  ROW_GAME,
  ROW_SCREEN,
  ROW_FIGURE,  // Tama-Go only: replaces ROW_SCREEN
  ROW_TEST,    // Tama-Go and Friends: the toy's factory test mode
  ROW_BRIGHTNESS,
  ROW_BEZEL,
  ROW_BEZEL_LEVEL,
  ROW_TIME,       // every game: the board's clock (the RTC), set here
  ROW_SETUP,
  ROW_EMULATION,  // every game: its own page of emulation settings (today: Manually select time)
  ROW_DOWNLOADS,  // P's from the card only
  ROW_POWER_OFF,
  ROW_COUNT
};
static int scrollTop = 0;  // the first row shown when there are more than MAX_SHOWN_ROWS
static bool powerOffArmed = false;  // "Power off" was pressed once: B again does it
static bool downloadsAvailable = false;  // looked up once each time the menu opens: it asks the card

// The rows shown: the Tama-Go has no screen sleep to set, it has the figure stage and the test mode instead.
static int visibleRows[ROW_COUNT];
static int visibleCount = 0;
static void buildVisibleRows() {
  visibleCount = 0;
  for (int r = 0; r < ROW_COUNT; r++) {
    if (r == ROW_SCREEN && (game.isTamago || game.isE0c6))
      continue;
    if (r == ROW_FIGURE && !(game.isTamago && tamagoHasFigures()))
      continue;
    if (r == ROW_TEST && !game.isTamago)
      continue;
    if (r == ROW_DOWNLOADS && !downloadsAvailable)
      continue;
    visibleRows[visibleCount++] = r;
  }
}

// Eight rows have to fit above the help text at y 388; with more, the list scrolls.
constexpr int MAX_SHOWN_ROWS = 8;
static int settingsRowH() {
  return visibleCount > 7 ? 30 : SETTINGS_ROW_H;
}
static int shownRows() {
  return min(visibleCount, MAX_SHOWN_ROWS);
}
static void keepSelectionShown(int selected) {
  if (selected < scrollTop)
    scrollTop = selected;
  if (selected >= scrollTop + shownRows())
    scrollTop = selected - shownRows() + 1;
}

static void drawSettings(uint16_t *canvas, int selected, bool full) {
  uiSetTarget(canvas);
  drawPanel(canvas, full);
  uiTextCentered(UI_FONT_HEAD, 240, TITLE_Y, "Menu", UI_WHITE);
  uiTextCentered(UI_FONT_SMALL, 240, 134, gameName(), UI_DIM);

  static const char *const LABELS[ROW_COUNT] = {
      "Game selection", "Screen", "Load figure", "Test mode", "Brightness", "Bezel", "Bezel brightness", "Time", TOUCH_FEATURE ? "Screen & touch setup" : "Screen direction", "Emulation settings", "Downloads", "Power off"};
  keepSelectionShown(selected);
  for (int i = scrollTop; i < scrollTop + shownRows(); i++) {
    const int row = visibleRows[i];
    const int top = SETTINGS_ROW_TOP + (i - scrollTop) * settingsRowH(), baseline = top + 22;
    if (i == selected)
      uiFillRound(48, top, 384, 30, 12, COLOUR_SELECTION, 16);
    char value[24] = "";
    switch (row) {
      case ROW_FIGURE: {
        const char *path = tamagoFigurePath();
        if (!path[0]) {
          snprintf(value, sizeof value, "None");
        } else {
          char label[FIGURE_NAME_MAX];
          romLabelOf(path, label, sizeof label);
          snprintf(value, sizeof value, "%.20s", label);
        }
        break;
      }
      case ROW_GAME:
        snprintf(value, sizeof value, "%s", gameName());
        break;
      case ROW_TEST:
        snprintf(value, sizeof value, "%s", tamagoInTestMode() ? "On" : "Off");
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
      case ROW_TIME:
        boardTimeText(value, sizeof value);
        break;
      case ROW_POWER_OFF:
        if (powerOffArmed)
          snprintf(value, sizeof value, "B to confirm");
        break;
    }
    uiText(UI_FONT_BODY, 76, baseline, LABELS[row], UI_WHITE);
    uiTextRight(UI_FONT_BODY, 412, baseline, value, row == ROW_POWER_OFF ? COLOUR_WARNING : COLOUR_VALUE);
  }

  switch (visibleRows[selected]) {
    case ROW_FIGURE:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "Put a figure on the stage. Figures are .bin", UI_DIM);
      uiTextCentered(UI_FONT_SMALL, 240, 404, "files in a /figures folder on the card.", UI_DIM);
      break;
    case ROW_GAME:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "Switch to another Tamagotchi.", UI_DIM);
      break;
    case ROW_TEST:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "The toy's factory test (A+B+C at power-on).", UI_DIM);
      uiTextCentered(UI_FONT_SMALL, 240, 404, "Your game is saved and comes back when you leave.", UI_DIM);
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
    case ROW_TIME:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "The board's clock. Games that follow it show this time.", UI_DIM);
      break;
    case ROW_EMULATION:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "How the game runs: the clock for now.", UI_DIM);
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
  menuKeysHint(FOOTER_Y, "change");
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

// ---- emulation settings: a page of tick boxes, one row per setting -----------------------------------------------------------------

struct EmulationRow {
  const char *label;
  bool (*isOn)();
  void (*toggle)();
  const char *help1, *help2;  // shown under the list for the selected row
};

static bool manualTimeOn() {
  return !gameSettings.followTime;
}
static void manualTimeToggle() {
  gameSettings.followTime = gameSettings.followTime ? 0 : 1;
  gameSaveSetting("mts", gameSettings.followTime ? 0 : 1);
  boardTimeResyncRequest();
  Serial.printf("[settings] manually select time: %s\n", gameSettings.followTime ? "off (the board's clock sets the game)" : "on");
}

static const EmulationRow EMULATION_ROWS[] = {
    {"Manually select time", manualTimeOn, manualTimeToggle, "Off: the game's clock is set from the board's clock.",
     "On: you set it in the game and the board leaves it."},
};
constexpr int EMULATION_ROW_COUNT = sizeof EMULATION_ROWS / sizeof EMULATION_ROWS[0];  // the Back row follows them

static void drawEmulationSettings(uint16_t *canvas, int selected, bool full) {
  uiSetTarget(canvas);
  drawPanel(canvas, full);
  uiTextCentered(UI_FONT_HEAD, 240, TITLE_Y, "Emulation settings", UI_WHITE);
  uiTextCentered(UI_FONT_SMALL, 240, 134, gameName(), UI_DIM);
  for (int i = 0; i <= EMULATION_ROW_COUNT; i++) {
    const int top = SETTINGS_ROW_TOP + i * SETTINGS_ROW_H, baseline = top + 22;
    if (i == selected)
      uiFillRound(48, top, 384, 30, 12, COLOUR_SELECTION, 16);
    if (i == EMULATION_ROW_COUNT) {
      uiText(UI_FONT_BODY, 76, baseline, "Back", UI_WHITE);
      continue;
    }
    uiText(UI_FONT_BODY, 76, baseline, EMULATION_ROWS[i].label, UI_WHITE);
    uiStrokeRound(390, top + 4, 22, 22, 5, 2, UI_WHITE, 16);  // the tick box
    if (EMULATION_ROWS[i].isOn())
      uiFillRound(395, top + 9, 12, 12, 3, COLOUR_VALUE, 16);
  }
  if (selected < EMULATION_ROW_COUNT) {
    uiTextCentered(UI_FONT_SMALL, 240, 388, EMULATION_ROWS[selected].help1, UI_DIM);
    uiTextCentered(UI_FONT_SMALL, 240, 404, EMULATION_ROWS[selected].help2, UI_DIM);
  }
  menuKeysHint(FOOTER_Y, "change");
}

// Shares the menu's canvas and panel cache; the caller redraws everything afterwards.
static void runEmulationSettings(uint16_t *canvas) {
  int selected = 0;
  MenuKeys keys;
  menuKeysBegin(&keys);
  drawEmulationSettings(canvas, selected, true);
  uiPush(canvas, 0, UI_H);
  bool done = false;
  while (!done) {
    serviceSerial(canvas);
    const uint8_t events = menuKeysPoll(&keys);
    int tx = 0, ty = 0;
    const bool tapped = pollTap(&tx, &ty);

    bool change = (events & MENU_CHOOSE) != 0, back = (events & MENU_BACK) != 0, redraw = false;
    if (events & (MENU_DOWN | MENU_UP)) {
      selected = menuStep(selected, events, EMULATION_ROW_COUNT + 1);
      redraw = true;
    }
    if (tapped) {
      const int row = ty >= SETTINGS_ROW_TOP ? (ty - SETTINGS_ROW_TOP) / SETTINGS_ROW_H : -1;
      if (row >= 0 && row <= EMULATION_ROW_COUNT && tx >= 48 && tx < 432) {
        selected = row;
        change = redraw = true;
      } else if (tapOutsidePanel(ty)) {
        back = true;
      }
    }
    if (change) {
      if (selected < EMULATION_ROW_COUNT)
        EMULATION_ROWS[selected].toggle();
      else
        back = true;
      redraw = true;
    }
    if (back) {
      done = true;
    } else if (redraw) {
      drawEmulationSettings(canvas, selected, false);
      pushPanel(canvas, false);
    }
    delay(6);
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
  downloadsAvailable = dlcAvailable();  // before the rows are chosen: the Downloads row needs it
  buildVisibleRows();
  scrollTop = 0;
  Serial.printf("[settings] menu open, PSRAM free %u, largest block %u\n",
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));

  int selected = 0;
  bool done = false, picked = false, redrawAll = false;
  const uint8_t screenModeBefore = gameSettings.screenMode;
  MenuKeys keys;
  menuKeysBegin(&keys);  // the opening key may still be held
  drawSettings(canvas, selected, true);
  uiPush(canvas, 0, UI_H);
  while (!done) {
    serviceSerial(canvas);
    const uint8_t events = menuKeysPoll(&keys);
    int tx = 0, ty = 0;
    const bool tapped = pollTap(&tx, &ty);

    bool change = (events & MENU_CHOOSE) != 0, back = (events & MENU_BACK) != 0, redraw = false;
    if (events & (MENU_DOWN | MENU_UP)) {
      selected = menuStep(selected, events, visibleCount);
      redraw = true;
      powerOffArmed = false;
    }
    if (tapped) {
      if (ty >= SETTINGS_ROW_TOP && ty < SETTINGS_ROW_TOP + settingsRowH() * shownRows() && tx >= 48 && tx < 432) {
        selected = scrollTop + (ty - SETTINGS_ROW_TOP) / settingsRowH();
        change = redraw = true;
      } else if (tapOutsidePanel(ty)) {
        back = true;
      }
    }
    if (change) {
      const int row = visibleRows[selected];
      if (row == ROW_FIGURE) {
        if (runFigureList())
          done = true;  // the game goes on with the figure on the stage
        menuKeysBegin(&keys);
        redrawAll = true;
      } else if (row == ROW_TEST) {
        if (tamagoInTestMode())
          tamagoLeaveTestMode();
        else
          tamagoEnterTestMode();
        done = true;  // close the menu: the test starts (or the game comes back) at once
      } else if (row == ROW_GAME) {
        picked = runGameList(canvas, request);  // backing out of the list returns here
        if (picked)
          done = true;
        menuKeysBegin(&keys);
        redrawAll = true;
      } else if (row == ROW_POWER_OFF) {
        if (!powerOffArmed)
          powerOffArmed = true;  // the first press asks, the second switches off
        else
          lifecyclePowerOff();
      } else if (row == ROW_TIME) {
        if (timeSetRun(canvas, false))
          boardTimeResyncRequest();
        menuKeysBegin(&keys);
        redrawAll = true;
      } else if (row == ROW_EMULATION) {
        runEmulationSettings(canvas);
        menuKeysBegin(&keys);
        redrawAll = true;
      } else if (row == ROW_DOWNLOADS) {
        dlcMenuRun(canvas);  // backing out returns here
        menuKeysBegin(&keys);
        redrawAll = true;
      } else if (row == ROW_SETUP) {
        setupWizardRun(canvas);  // takes over the panel
        buttonsReloadRotation();
        bezelDirty = true;
        menuKeysBegin(&keys);
        redrawAll = true;
      } else if (changeSetting(row)) {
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
