#include "menus.h"

#include "audio.h"
#include "battery_meter.h"
#include "bezel.h"
#include "boardtime.h"
#include "calibration.h"
#include "setup_wizard.h"
#include "tutorial.h"
#include "buttons.h"
#include "console.h"
#include "display.h"
#include "dlc.h"
#include "dlc_menu.h"
#include "game.h"
#include "power.h"
#include "preview.h"
#include "romcard.h"
#include "e0c6.h"
#include <SD.h>
#include "tamago.h"
#include <TamaBoard.h>
#include <board_games.h>
#include "ui.h"
#include "lifecycle.h"
#include "usbdrive.h"
#include "shake.h"
#include "version.h"
#include <board_menu_look.h>

// ---- layout ------------------------------------------------------------------------------------------------------------------

// The positions, colours and pieces of the menus are TamaBoard's board_menu_look.h: the same in every app.
constexpr int MENU_BOTTOM_EDGE = MENU_KEPT_BOTTOM;                    // a tap above the sheet or below it closes the menu
constexpr int CACHE_Y0 = MENU_ROWS_TOP, CACHE_Y1 = MENU_KEPT_BOTTOM;  // the rows below the title: redrawn on every key press
constexpr int TITLE_TOP = MENU_KEPT_TOP;  // the kept panel starts here, so a new title (another page, a folder) is drawn without the slow full redraw
constexpr size_t CACHE_BYTES = (size_t)(CACHE_Y1 - TITLE_TOP) * UI_W * 2;

// The game list: the chosen game's picture on the left, the rows on the right (the owner picked this layout, 18 November).
constexpr int SWITCH_ROW_TOP = MENU_GAME_ROW_TOP, SWITCH_ROW_H = MENU_GAME_ROW_H, SWITCH_VISIBLE_ROWS = MENU_GAME_ROWS;
constexpr int SWITCH_ROW_X = MENU_GAME_BAR_X, SWITCH_ROW_W = MENU_GAME_BAR_W;
constexpr int PREVIEW_X = MENU_PICTURE_X, PREVIEW_Y = MENU_PICTURE_Y;  // BOARD_PREVIEW_SIZE square
constexpr int LIST_MOVE_BOTTOM = SWITCH_ROW_TOP + SWITCH_VISIBLE_ROWS * SWITCH_ROW_H;  // below the last row: only the key hints
constexpr int SETTINGS_ROW_TOP = MENU_ROW_TOP;
constexpr int FIGURE_ROWS = MENU_LIST_ROWS;

constexpr uint32_t TAP_POLL_MS = 15;  // the touch controller is read at most this often
constexpr uint32_t NOTE_SHOWN_MS = 1800;
constexpr uint32_t SERIAL_KEY_MS = 150;  // length of a key press injected over the serial port

// ---- shared pieces -------------------------------------------------------------------------------------------------------------

// The dimmed game and the sheet over it are slow to draw: it is drawn once and the lower part kept here, so a key press only
// restores that strip, draws the rows and pushes the strip.
static uint16_t *panelCache = nullptr;

static void drawDimmedGame(uint16_t *canvas) {
  // Only the rows being drawn: a strip of the screen (ui.h), or the band a key press changed.
  const int clipTop = uiClipTop(), clipBottom = uiClipBottom();
  if (clipBottom <= clipTop)
    return;
  memset(canvas + (size_t)clipTop * UI_W, 0, (size_t)(clipBottom - clipTop) * UI_W * 2);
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
          if (LCD_Y0 + y * SCALE + dy < clipTop || LCD_Y0 + y * SCALE + dy >= clipBottom)
            continue;
          for (int dx = 0; dx < SCALE; dx++)
            d[dy * UI_W + dx] = c;
        }
      }
    }
  }
  if (bezelTheme) {  // the bezel as chosen (a preview: the panel covers most of it), a bit softer than live
    for (int y = clipTop; y < clipBottom; y++) {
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

// The kept panel is 369 KB (384 rows of the canvas; it was 248 KB before the title's rows joined it) and only saves drawing time: it is not taken where that would leave too little for what a list shows beside it
// (a border's picture, a game's preview) or for a border being chosen. With a big On game and a border loaded the menu runs without it.
constexpr size_t CACHE_LEAVES = 150000;
static uint16_t *cacheAlloc() {
  if (uiStrips() || heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < CACHE_BYTES + CACHE_LEAVES)
    return nullptr;
  return (uint16_t *)heap_caps_malloc(CACHE_BYTES, MALLOC_CAP_SPIRAM);
}

bool menuCacheAcquire() {
  if (panelCache)
    return false;
  panelCache = cacheAlloc();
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

static bool canvasStale = false;  // the test switch went back from strips to the whole canvas: what it holds is a strip's leftovers

static void drawPanel(uint16_t *canvas, bool full) {
  const bool wholeClip = uiClipTop() == 0 && uiClipBottom() == UI_H;
  if (uiStrips()) {  // a strip of the screen at a time (ui.h): the background of its rows again, whatever was asked for
    drawDimmedGame(canvas);
    menuLookSheet();
    return;
  }
  if (canvasStale) {
    full = true;
    canvasStale = !wholeClip;
  }
  if (full) {
    drawDimmedGame(canvas);
    menuLookSheet();
    if (panelCache && wholeClip)
      memcpy(panelCache, canvas + (size_t)TITLE_TOP * UI_W, CACHE_BYTES);
  } else if (panelCache) {  // only the rows being drawn (uiClipRows)
    const int y0 = max(TITLE_TOP, uiClipTop()), y1 = min(CACHE_Y1, uiClipBottom());
    if (y1 > y0)
      memcpy(canvas + (size_t)y0 * UI_W, panelCache + (size_t)(y0 - TITLE_TOP) * UI_W, (size_t)(y1 - y0) * UI_W * 2);
  } else {
    // No kept panel (a big On game with a border loaded leaves no room for it): the canvas still holds the last full drawing, and
    // what a key press changes is all on the sheet, so the sheet's rows go black again and the border beside them stays as it is.
    // This used to draw everything again, the dimmed game and the border included, for each of the three bands a key press
    // redraws: the menu was laggy in the Wonder Garden (the owner, 27 November).
    menuLookSheet();
  }
}

// After drawing with a new title on the kept panel (full = false): the title and everything under it.
static void pushWithTitle(uint16_t *canvas) {
  uiPush(canvas, TITLE_TOP, CACHE_Y1 - TITLE_TOP);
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
    if (ch == 'R') {  // test: strips of 64 rows although the canvas is whole, and back
      const bool strips = !uiStrips();
      uiForceStrips(strips ? 64 : 0);
      canvasStale = true;
      Serial.printf("[ui] test: the menus are drawn %s\n", strips ? "in strips of 64 rows" : "whole again");
    }
    if (ch == 'U')
      uiDumpCanvas(canvas);
    else if (ch != 'a' && ch != 'b' && ch != 'c' && ch != 'C' && ch != 'R')
      consoleServeFromMenu(ch);  // the web app's commands (console.cpp)
  }
}

// ---- keys ------------------------------------------------------------------------------------------------------------------

// The keys as TamaBoard's board_menu.h has them for every app; this app's buttons have the same bits (KEY_A, KEY_B, KEY_C).
void menuKeysBegin(MenuKeys *k) {
  menuKeysBeginWith(k, buttonsNow());
}

uint8_t menuKeysPoll(MenuKeys *k) {
  return menuKeysPollWith(k, buttonsNow());  // (the C key's hold box: board_menu.cpp, ui.cpp menuHoldRedraw)
}

// The menus' screen timer (TamaBoard board_menu.h): dim, then dark, at the chosen brightness.
void menuScreenApply() {
  gfx->setBrightness(menuScreenBrightness(displayBrightnessFull()));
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
  return ty < MENU_SHEET_Y || ty > MENU_BOTTOM_EDGE;
}

// ---- game selection --------------------------------------------------------------------------------------------------------

// The games as TamaBoard's board_games describes them (the Smart and Pix apps show the same list from the same code): a family with
// two or more games is one row, opened like a folder.
constexpr int MAX_ENTRIES = CARD_ROM_MAX + 3;  // the ROMs, the Smart, and the Pix app's two games
constexpr const char *PIX_GAME_KEY = "pxgame";  // the Pix app's note of which of its games it plays
static BoardGame entries[MAX_ENTRIES];
static uint8_t entryGroup[MAX_ENTRIES];  // where each entry is listed: its card folder's view, else its family (boardGameView)
static int entryCount = 0;
static int16_t rows[MAX_ENTRIES];        // what the list shows now: an entry's index, or -view for a family's or folder's row (boardGamesView)
static int rowCount = 0;
static uint8_t openGroup = BOARD_GROUP_NONE;  // the family or card folder whose games are shown, or none: the top level
static uint16_t *previewImage = nullptr;  // the selected game's picture, BOARD_PREVIEW_SIZE square, in PSRAM
static int previewShown = -2;              // the entry whose picture previewImage holds (-2: none read yet)
static bool previewOk = false;

static bool isRunning(const BoardGame &e) {
  return e.app == BOARD_APP_TAMA && !strcmp(e.path, game.path);
}

static bool listFromSmart = false;  // the list was opened from the Smart app: that is the game being played
static bool listFromPix = false;    // ... or from the Pix app

// The row marked "playing" and selected when the list opens.
static bool isPlaying(const BoardGame &e) {
  if (listFromSmart)
    return e.app == BOARD_APP_SMART;
  if (listFromPix)
    return e.app == BOARD_APP_PIX && (e.version == BOARD_PIX_AS_LEFT || e.version == prefs.getUChar(PIX_GAME_KEY, 0));
  return isRunning(e);
}

// A group's row is "playing" when the game being played is in it (or in a folder inside it).
static bool rowIsPlaying(int row) {
  const int16_t r = rows[row];
  if (r >= 0)
    return isPlaying(entries[r]);
  for (int i = 0; i < entryCount; i++) {
    if (boardViewHolds((uint8_t)-r, entryGroup[i]) && isPlaying(entries[i]))
      return true;
  }
  return false;
}

static bool listCardSeen = true;  // the card was there when the list was made

static void buildEntries() {
  entryCount = 0;
  for (int i = 0; i < cardRomCount && entryCount < CARD_ROM_MAX; i++) {
    const CardRom &r = cardRoms[i];
    boardGameFill(&entries[entryCount++], ROM_PROFILES[r.profile].title, r.path, r.group, r.build);
  }
  if (listCardSeen)  // (their ROMs are on the card as well: without one the list is empty)
    boardGamesAddApps(entries, &entryCount, MAX_ENTRIES, cardPixFiles);  // the Smart, and the Pix app's games, where installed
  boardGamesSort(entries, entryCount);  // each family's versions in their own order, not the card's
  for (int i = 0; i < entryCount; i++)
    entryGroup[i] = boardGameView(entries[i]);
  previewShown = -2;  // the entries are new: read the picture again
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

// The game whose picture a row shows: its own; for a family's or folder's row the one being played in it, else its first.
static int previewEntry(int row) {
  const int16_t r = rows[row];
  if (r >= 0)
    return r;
  int first = -1;
  for (int i = 0; i < entryCount; i++) {
    if (boardViewHolds((uint8_t)-r, entryGroup[i])) {
      if (isPlaying(entries[i]))
        return i;
      if (first < 0)
        first = i;
    }
  }
  return first;
}

// The running game's picture as it is now, scaled to the preview's size. False: its screen is blank.
static bool livePreview(uint16_t *out) {
  static uint16_t *live = nullptr;
  if (!live)
    live = (uint16_t *)heap_caps_malloc(GRAM_W * GRAM_H * 2, MALLOC_CAP_SPIRAM);
  int w = 0, h = 0;
  if (!live || !gameCopyPicture(live, &w, &h))
    return false;
  bool blank = true;
  for (int i = 1; i < w * h && blank; i++)
    blank = live[i] == live[0];
  for (int y = 0; y < BOARD_PREVIEW_SIZE; y++) {
    for (int x = 0; x < BOARD_PREVIEW_SIZE; x++)
      out[y * BOARD_PREVIEW_SIZE + x] = live[(y * h / BOARD_PREVIEW_SIZE) * w + x * w / BOARD_PREVIEW_SIZE];
  }
  return !blank;
}

// The picture of the selected row's game: the running game's own screen, any other's as it last saved it on the card.
static void drawPreview(uint16_t *canvas, int selected) {
  if (!previewImage)
    previewImage = (uint16_t *)heap_caps_malloc(BOARD_PREVIEW_SIZE * BOARD_PREVIEW_SIZE * 2, MALLOC_CAP_SPIRAM);
  const int e = rowCount ? previewEntry(selected) : -1;
  if (e != previewShown) {
    previewShown = e;
    previewOk = false;
    if (previewImage && e >= 0 && isRunning(entries[e]) && !listFromSmart && !listFromPix)
      previewOk = livePreview(previewImage);
    const bool mounted = SD.cardType() != CARD_NONE;  // the running game's card stays mounted; else it is mounted to look
    if (previewImage && e >= 0 && !previewOk && boardPreviewMaybe(entries[e]) && (mounted || cardMount())) {
      previewOk = boardPreviewLoad(entries[e], previewImage);
      if (!mounted)
        cardUnmount();
    }
  }
  const uint16_t *image = previewImage;
  const bool shownOk = previewOk;
  constexpr int S = BOARD_PREVIEW_SIZE;
  if (shownOk) {
    for (int y = 0; y < S; y++) {
      if (PREVIEW_Y + y >= uiClipTop() && PREVIEW_Y + y < uiClipBottom())
        memcpy(canvas + (size_t)(PREVIEW_Y + y) * UI_W + PREVIEW_X, image + (size_t)y * S, S * 2);
    }
  } else {  // never played here yet: an empty frame that says how it gets its picture
    uiStrokeRound(PREVIEW_X, PREVIEW_Y, S, S, MENU_BAR_RADIUS, 2, MENU_TRACK, 16);
    if (rowCount) {
      uiText(UI_FONT_SMALL, PREVIEW_X + 12, PREVIEW_Y + S - 42, "Play for a", MENU_QUIET);  // the owner's words, on two lines: the frame
      uiText(UI_FONT_SMALL, PREVIEW_X + 12, PREVIEW_Y + S - 20, "preview", MENU_QUIET);     // is 104 pixels wide inside, they are 140
    }
  }
  // Nothing under it (the owner, 24 November): the title and the row already say what it is, and the list opens on the game being
  // played.
}

// B's word on the game list: the same on every row (board_menu_look.h).
static const char *listKeyWord(int) {
  return MENU_CHOOSE_WORD;
}

static void drawGameList(uint16_t *canvas, int selected, int scroll, bool full) {
  UiDrawScope again([=](uint16_t *c) { drawGameList(c, selected, scroll, full); });
  uiSetTarget(canvas);
  drawPanel(canvas, full);
  menuLookTitle(openGroup ? boardViewName(openGroup) : "Game selection");  // the name of the row that opens it
  menuLookScrollBar(SWITCH_ROW_TOP, SWITCH_VISIBLE_ROWS * SWITCH_ROW_H - 8, SWITCH_VISIBLE_ROWS, rowCount, scroll);
  drawPreview(canvas, selected);
  for (int r = 0; r < SWITCH_VISIBLE_ROWS && scroll + r < rowCount; r++) {
    const int i = scroll + r, top = SWITCH_ROW_TOP + r * SWITCH_ROW_H, baseline = menuLookBaseline(top, MENU_GAME_BAR_H);
    const bool on = i == selected, folder = rows[i] < 0;
    char name[24], tag[20], cut[28];  // a family or folder (it has its mark), or a game (boardGamesRowText)
    boardGamesRowText(entries, entryCount, rows[i], openGroup, name, sizeof name, tag, sizeof tag);
    if (folder || !strcmp(tag, entries[rows[i]].tag))  // the handheld: the title says it
      tag[0] = 0;
    if (on)
      menuLookBar(top, MENU_GAME_BAR_H, false, SWITCH_ROW_X, SWITCH_ROW_W);
    const int tagW = folder ? 20 : tag[0] ? uiTextWidth(UI_FONT_SMALL, tag) + 10 : 0;
    menuLookFit(UI_FONT_BODY, name, MENU_RIGHT - MENU_GAME_TEXT_X - tagW, cut, sizeof cut);  // one size in the list: a long name is cut
    uiText(UI_FONT_BODY, MENU_GAME_TEXT_X, baseline, cut, on ? MENU_ON_ACCENT : MENU_TEXT);
    if (folder)
      menuLookChevron(MENU_RIGHT, top + MENU_GAME_BAR_H / 2, on ? MENU_ON_ACCENT : MENU_QUIET);
    else
      uiTextRight(UI_FONT_SMALL, MENU_RIGHT, baseline - 1, tag, on ? MENU_ON_ACCENT : MENU_QUIET);
  }
  menuLookHints(rowCount ? listKeyWord(selected) : nullptr);
}

// No games at all: what is missing and what to do about it. It stays until the owner goes back (it was one line, gone after 1.8 s).
static void drawNoGames(uint16_t *canvas) {
  UiDrawScope again([](uint16_t *c) { drawNoGames(c); });
  uiSetTarget(canvas);
  drawPanel(canvas, true);
  menuLookTitle("Game selection");
  if (listCardSeen)
    menuLookEmpty("No ROMs found", "on the microSD card.", "Add them with the web app", "or Load files via USB.");  // one text on both screens, the tutorial's (the owner, 5 December)
  else
    menuLookEmpty("MicroSD card is required", "Put one in to add your ROMs.");
  menuLookHints(nullptr, false);
}

// The selection sits in the middle row whenever the list is long enough to scroll, so it never ends up against the bottom edge with
// nothing to show that the list goes on (the owner, 24 November).
static int scrollFor(int selected, int) {
  return menuLookScroll(selected, SWITCH_VISIBLE_ROWS, rowCount);
}

// Returns true with `request` filled in when a game was picked; false when backed out. Draws on the menu's canvas: a ROM
// full of downloads leaves too little PSRAM for a second one.
// While the card is scanned (the game list, the figures, the downloads): a bar, so a slow scan shows it is working. Only once
// the scan has taken LOADING_AFTER_MS: a quick one goes straight to its list.
constexpr uint32_t LOADING_AFTER_MS = 150, LOADING_EVERY_MS = 50;  // each update redraws and pushes only the bar's band (~8 ms)
constexpr int LOADING_BAND_TOP = MENU_LOADING_BAND_TOP, LOADING_BAND_BOTTOM = MENU_LOADING_BAND_BOTTOM;  // the bar and the count under it
static struct {
  uint16_t *canvas;
  const char *title, *line, *one, *many;
  bool panelKept, shown;
  uint32_t startMs, drawnMs;
  int expected;  // what the last scan of the same thing passed: how far along this one is (0: not known)
} loading;

void menuLoadingBegin(uint16_t *canvas, const char *title, const char *line, const char *one, const char *many, int expected,
                      bool panelShown) {
  loading = {canvas, title, line, one, many, panelShown, false, millis(), 0, expected};
}

bool menuLoadingEnd() {
  return loading.shown;
}

static void drawLoading(uint16_t *canvas, int seen, int found, uint32_t elapsedMs, bool full) {
  UiDrawScope again([=](uint16_t *c) { drawLoading(c, seen, found, elapsedMs, full); });
  uiSetTarget(canvas);
  drawPanel(canvas, full);
  menuLookTitle(loading.title);
  char text[40] = "";
  if (loading.one)
    snprintf(text, sizeof text, "%d %s found", found, found == 1 ? loading.one : loading.many);
  menuLookLoading(loading.line, seen, loading.expected, elapsedMs, text);
}

void menuLoadingStep(int seen, int found) {
  const uint32_t ms = millis();
  if (ms - loading.startMs < LOADING_AFTER_MS || (loading.shown && ms - loading.drawnMs < LOADING_EVERY_MS))
    return;
  uint16_t *canvas = loading.canvas;
  const bool full = !loading.shown && !loading.panelKept;  // opened on its own: the panel is not on the screen yet
  if (loading.shown)
    uiClipRows(LOADING_BAND_TOP, LOADING_BAND_BOTTOM);  // the title and the line above stay as they are
  drawLoading(canvas, seen, found, ms - loading.startMs, full);
  if (loading.shown) {
    uiPush(canvas, LOADING_BAND_TOP, LOADING_BAND_BOTTOM - LOADING_BAND_TOP);
    uiClipRows(0, UI_H);
  } else if (full) {
    uiPush(canvas, 0, UI_H);
  } else {
    pushWithTitle(canvas);
  }
  loading.shown = true;
  loading.drawnMs = ms;
}

static bool runGameList(uint16_t *canvas, SwitchRequest *request, bool panelKept) {
  audioSilence();
  Serial.println("[swap] menu open");
  const uint32_t openedMs = millis();
  static int filesLastScan = 0;
  menuLoadingBegin(canvas, "Game selection", "Looking for ROMs", "ROM", "ROMs", filesLastScan, panelKept);
  filesLastScan = 0;
  listCardSeen = cardScan([](int filesSeen, int romsFound) {
    filesLastScan = filesSeen;
    menuLoadingStep(filesSeen, romsFound);
  });
  const uint32_t scannedMs = millis();
  if (menuLoadingEnd() && !panelKept)
    panelKept = true;  // the loading screen put the panel up: the list goes on it
  buildEntries();

  bool picked = false;
  if (entryCount == 0) {
    openGroup = BOARD_GROUP_NONE;
    rowCount = 0;
    drawNoGames(canvas);
    uiPush(canvas, 0, UI_H);
    MenuKeys keys;
    menuKeysBegin(&keys);
    for (;;) {  // until the owner goes back (B does too: there is nothing else to do here)
      serviceSerial(canvas);
      int tx = 0, ty = 0;
      if ((menuKeysPoll(&keys) & (MENU_BACK | MENU_CHOOSE)) || (pollTap(&tx, &ty) && tapOutsidePanel(ty)))
        break;
      delay(6);
    }
  } else {
    int selected = openView(BOARD_GROUP_NONE);
    int scroll = scrollFor(selected, 0);
    MenuKeys keys;
    menuKeysBegin(&keys);
    if (panelKept) {  // opened from the menu: its panel is kept, only the title and rows change
      drawGameList(canvas, selected, scroll, false);
      pushWithTitle(canvas);
    } else {
      drawGameList(canvas, selected, scroll, true);
      uiPush(canvas, 0, UI_H);
    }
    Serial.printf("[swap] list shown in %u ms (card scan %u ms, %d games)\n", (unsigned)(millis() - openedMs),
                  (unsigned)(scannedMs - openedMs), entryCount);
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
        if (row >= 0 && row < SWITCH_VISIBLE_ROWS && scroll + row < rowCount && tx >= SWITCH_ROW_X && tx < SWITCH_ROW_X + SWITCH_ROW_W) {
          next = scroll + row;
          choose = true;
        } else if (tapOutsidePanel(ty)) {
          back = true;
        }
      }
      if (next != selected) {
        // A move changes nothing below the rows, unless B's word does (a folder opens, a game is played): then the key hints too.
        const int bottom = listKeyWord(next) == listKeyWord(selected) ? LIST_MOVE_BOTTOM : CACHE_Y1;
        selected = next;
        scroll = scrollFor(selected, scroll);
        uiClipRows(CACHE_Y0, bottom);
        drawGameList(canvas, selected, scroll, false);
        uiPush(canvas, CACHE_Y0, bottom - CACHE_Y0);
        uiClipRows(0, UI_H);
      }
      if (back && openGroup) {  // out of a group: back to where its row is (every game, or the card folder it is in), on that row
        const int16_t groupRow = -(int16_t)openGroup;
        selected = openView(boardViewParent(openGroup));
        for (int i = 0; i < rowCount; i++) {
          if (rows[i] == groupRow)
            selected = i;
        }
        scroll = scrollFor(selected, 0);
        drawGameList(canvas, selected, scroll, false);  // the title changes: the kept panel has room for it
        pushWithTitle(canvas);
        menuKeysBegin(&keys);  // C is still held
      } else if (back) {
        done = true;
      } else if (choose && rows[selected] < 0) {  // a group: its games
        Serial.printf("[swap] %s: %d games\n", boardViewName(-rows[selected]), boardGroupSize(entryGroup, entryCount, -rows[selected]));
        selected = openView((uint8_t)-rows[selected]);
        scroll = scrollFor(selected, 0);
        drawGameList(canvas, selected, scroll, false);  // the title changes: the kept panel has room for it
        pushWithTitle(canvas);
      } else if (choose) {
        const BoardGame &e = entries[rows[selected]];
        request->kind = e.app == BOARD_APP_SMART ? SWITCH_SMART : e.app == BOARD_APP_PIX ? SWITCH_PIX : (isRunning(e) ? SWITCH_RELOAD : SWITCH_ROM);
        if (e.app == BOARD_APP_PIX && e.version != BOARD_PIX_AS_LEFT)
          prefs.putUChar(PIX_GAME_KEY, e.version);  // which of its games the Pix app starts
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

static const char *menuNote = nullptr;  // a red line under the menu's rows (a list that could not open), until the next key
constexpr const char *NO_MEMORY_NOTE = "Not enough memory.";
static FigureEntry figures[FIGURE_LIST_MAX];
static int figureCount = 0;

static bool figureOnStage(int row) {  // row 0 is "No figure"
  const char *path = tamagoFigurePath();
  return row == 0 ? !path[0] : !strcmp(figures[row - 1].path, path);
}

static void drawFigureList(uint16_t *canvas, int selected, int scroll, const char *note, bool full) {
  UiDrawScope again([=](uint16_t *c) { drawFigureList(c, selected, scroll, note, full); });
  const int total = figureCount + 1;
  uiSetTarget(canvas);
  drawPanel(canvas, full);
  menuLookTitle("Load figure");
  menuLookScrollBar(MENU_ROW_TOP, FIGURE_ROWS * MENU_LIST_ROW_H, FIGURE_ROWS, total, scroll);
  for (int r = 0; r < FIGURE_ROWS && scroll + r < total; r++) {
    const int i = scroll + r;
    const bool on = figureOnStage(i);
    menuLookRow(MENU_ROW_TOP + r * MENU_LIST_ROW_H, MENU_LIST_ROW_H, i == selected, i == 0 ? "No figure" : figures[i - 1].name,
                on ? "Loaded" : (i == 0 ? "" : figures[i - 1].tag), false, on);
  }
  if (note)
    menuLookHelp(note, nullptr, true);
  else if (!figureCount)  // nothing to pick yet: where figures come from
    menuLookHelp("No figures yet. They come from the", "figures folder on the microSD card.");
  menuLookHints("select");
}

// Returns true when the stage changed (the menu then closes so the game can react).
static bool runFigureList() {
  uint16_t *canvas = uiCanvasAlloc();
  if (!canvas) {
    menuNote = NO_MEMORY_NOTE;
    return false;
  }
  const bool ownCache = !panelCache;
  if (ownCache)
    panelCache = cacheAlloc();
  static int filesLastScan = 0;
  const uint32_t openedMs = millis();
  menuLoadingBegin(canvas, "Load figure", "Looking for figures", "figure", "figures", filesLastScan, false);
  figureCount = tamagoListFigures(figures, FIGURE_LIST_MAX, [](int seen, int found) {
    filesLastScan = seen;
    menuLoadingStep(seen, found);
  });
  Serial.printf("[figure] menu open, %d figures on the card, %u ms\n", figureCount, (unsigned)(millis() - openedMs));

  int selected = 0;
  for (int i = 0; i <= figureCount; i++) {
    if (figureOnStage(i))
      selected = i;
  }
  const int total = figureCount + 1;
  int scroll = menuLookScroll(selected, FIGURE_ROWS, total);
  MenuKeys keys;
  menuKeysBegin(&keys);
  drawFigureList(canvas, selected, scroll, nullptr, true);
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
      const int row = ty >= MENU_ROW_TOP ? (ty - MENU_ROW_TOP) / MENU_LIST_ROW_H : -1;
      if (row >= 0 && row < FIGURE_ROWS && scroll + row < total && tx >= MENU_BAR_X && tx < MENU_BAR_X + MENU_BAR_W) {
        next = scroll + row;
        choose = true;
      } else if (tapOutsidePanel(ty)) {
        back = true;
      }
    }
    if (next != selected) {
      selected = next;
      scroll = menuLookScroll(selected, FIGURE_ROWS, total);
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
        drawFigureList(canvas, selected, scroll, "That file is not a figure.", false);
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

// ---- Load files via USB: the card as a USB drive ---------------------------------------------------------------------------------
// The owner, 23 and 27 November: a row above Settings that opens the card on a PC as a folder, to copy games and downloads onto it.
// B saves the game and starts the drive (usbdrive.cpp); the screen follows what the cable and the PC do. It ends with C (or hold C), or
// 3 s after the PC ejects the drive: the USB port goes back to serial and the board restarts into the same game. The game is paused the
// whole time.
// The owner, 28 November: the same row in the Meets / On, Smart and Pix apps. Only this app has the drive, so those save their game and
// restart into this one (board_games.h): menuRunUsbFor shows these screens before any game is loaded, the drive already starting, and
// every way out restarts into the app that asked. In the Meets / On build of this file B on the first screen is that hand-over.
enum UsbScreen { USB_INTRO, USB_STARTING, USB_NO_CARD, USB_NO_APP, USB_CABLE, USB_WAITING, USB_CONNECTED, USB_EJECTED };
static bool usbForOtherApp = false;  // run for another app: its game is saved already

static void drawUsbScreen(uint16_t *canvas, UsbScreen screen) {
  UiDrawScope again([=](uint16_t *c) { drawUsbScreen(c, screen); });
  uiSetTarget(canvas);
  drawPanel(canvas, true);
  menuLookTitle("Load files via USB");
  switch (screen) {
    case USB_INTRO:
      menuLookEmpty("Use the microSD card on a PC", "Plug the device into a computer to copy", "ROMs and DLC onto the microSD card.",
                    "The game pauses until you finish.");
      // What to do next, where the screens after it say "Hold C when you are done." (the owner, 5 December: without it nothing said
      // that B starts it, and one sat waiting for the device to do something)
      menuLookHelp("Press B to connect.");
      menuLookHints(MENU_CHOOSE_WORD, false);
      break;
    case USB_STARTING:
      menuLookEmpty(usbForOtherApp ? "Starting..." : "Saving your game...", "");
      break;
    case USB_NO_CARD:
      menuLookEmpty("No microSD card found", "Put the microSD card in the device.");
      menuLookHints(MENU_CHOOSE_WORD, false);
      break;
    // Every screen that can be left has "hold: back" and its filling box, as every menu has (the owner, 30 November); a short press
    // of C does nothing here any more, so a drive in use is not ended by a brush of the key.
    case USB_NO_APP:
      menuLookEmpty("Not available", "The Tamagotchi app is not installed.");
      menuLookHints(nullptr, false);
      break;
    case USB_CABLE:
      menuLookEmpty("Plug in the USB cable", "Connect the device to your computer.");
      menuLookHelp("Hold C when you are done.");
      menuLookHints(nullptr, false);
      break;
    case USB_WAITING:
      menuLookEmpty("Waiting for the computer...", "The microSD card shows up as a drive.");
      menuLookHelp("Hold C when you are done.");
      menuLookHints(nullptr, false);
      break;
    case USB_CONNECTED:
      menuLookEmpty("Connected", "Copy your ROMs and DLC onto the drive,", "then eject it on the computer.");
      menuLookHelp("Hold C when you are done.");
      menuLookHints(nullptr, false);
      break;
    case USB_EJECTED:
      menuLookEmpty("Safe to unplug", "Back to your game in a moment.");
      break;
  }
}

static void runUsbDrive(uint16_t *canvas) {
  UsbScreen screen = usbForOtherApp ? USB_STARTING : USB_INTRO, shown = screen;
  bool driving = false, startNow = usbForOtherApp;  // for another app: no first screen, it was chosen in that app's menu
  uint32_t checkedAt = 0, ejectedAt = 0;
  MenuKeys keys;
  menuKeysBegin(&keys);
  drawUsbScreen(canvas, screen);
  pushPanel(canvas, true);
  for (;;) {
    if (!driving)
      serviceSerial(canvas);  // (the serial port is the drive's once it runs)
    const uint8_t events = menuKeysPoll(&keys);
    int tx = 0, ty = 0;
    const bool tapped = pollTap(&tx, &ty);
    const bool quit = (events & MENU_BACK) || (tapped && tapOutsidePanel(ty));  // C held, as in every menu
    if (!driving) {
      if (quit) {
#ifndef TAMA_APP_MEETS
        if (usbForOtherApp)
          lifecycleDriveEnd("C before the drive started");  // back into the app that asked; does not return
#endif
        return;
      }
      if (startNow || (events & MENU_CHOOSE)) {
        startNow = false;
        screen = USB_STARTING;
        drawUsbScreen(canvas, screen);
        pushPanel(canvas, true);
        shown = screen;
#ifdef TAMA_APP_MEETS
        lifecycleDriveHandOver();  // saves and restarts into the Tamagotchi app; back here only when that app is missing
        screen = USB_NO_APP;
#else
        if (lifecycleDriveBegin())
          driving = true;
        else
          screen = USB_NO_CARD;
#endif
      }
    } else {
#ifndef TAMA_APP_MEETS
      if (quit)
        lifecycleDriveEnd("C");  // does not return
      if (millis() - checkedAt > 300) {  // the power chip is asked a few times a second, not on every pass
        checkedAt = millis();
        const bool cable = usbDriveCablePlugged();
        screen = usbDriveEjected() ? USB_EJECTED : usbDriveHostSeen() ? USB_CONNECTED : cable ? USB_WAITING : USB_CABLE;
        // Done without C (the owner, 27 November: back to the game by itself): a few seconds after the PC ejected the drive. (Leaving when
        // the cable came out was tried and taken out the same day: it ended a session a second after the PC opened the drive.)
        if (screen == USB_EJECTED && !ejectedAt)
          ejectedAt = millis();
        if (ejectedAt && millis() - ejectedAt > 3000)
          lifecycleDriveEnd("ejected");  // does not return
      }
#endif
    }
    if (screen != shown) {
      shown = screen;
      drawUsbScreen(canvas, screen);
      pushPanel(canvas, true);
    }
    delay(6);
  }
}

#ifndef TAMA_APP_MEETS
void menuRunUsbFor(uint8_t from) {
  if (!lifecycleDriveFor(from)) {  // the app that asked is gone from the chip: this app starts as usual
    Serial.printf("[usb] the drive was asked for by app %u, which is not on the chip\n", (unsigned)from);
    return;
  }
  uint16_t *canvas = uiCanvasAlloc();
  if (!canvas)
    lifecycleDriveEnd("no memory for the screen");  // back into the app that asked
  Serial.printf("[usb] Load files via USB for the %s app\n",
                from == BOARD_USB_FROM_MEETS ? "Meets / On" : from == BOARD_USB_FROM_SMART ? "Smart" : "Pix");
  usbForOtherApp = true;
  runUsbDrive(canvas);  // every way out restarts the board
  lifecycleDriveEnd("left");
}
#endif

// The menu is short (the owner's layout, 19 November): Game selection, then the running game's own things (its pierces and
// downloads, figures, test mode: none for a game without any), then Settings, Power off and Back. Settings is a page of its own
// with the board's settings. It has no "Time" and no "Manually select time" any more (the owner, 24 November: every game keeps the
// time set in it, boardtime.cpp; "Manually select time" had been a page of its own, "Emulation settings").
enum SettingsRow {
  ROW_GAME,
  ROW_DOWNLOADS,  // P's (VDP pierces are among them), iD L, iD and 4U, from the card only
  ROW_FIGURE,     // Tama-Go only: the figure stage
  ROW_USB,        // "Load files via USB": the card as a drive on a PC (above Settings: the owner, 27 November)
  ROW_SETTINGS,   // opens the settings page
  ROW_POWER_OFF,
  ROW_CLOSE,      // "Back": on with the game, as holding C does (the owner, 24 November: a row for it in every app's menu, the last one)
  // the settings page
  ROW_SCREEN,  // the toy's own screen sleep; the Tama-Go and first-generation games get the board's one-minute timer
  ROW_BRIGHTNESS,
  ROW_VOLUME,  // for every game (one setting for the board, as in the Smart and Pix apps)
  ROW_LANGUAGE,  // the Japanese classic games with English words only (e0c6_text.h): English or the game's own Japanese (the owner, 1 December)
  ROW_CPU_SPEED,  // the Angel only: the toy's processor at its own speed, or fast menus (the owner, 2 December)
  ROW_TOUCH_OFF,  // the 4U and 4U+ only: "Disable touch screen", no store point from a finger on the screen (the owner, 28 November)
  ROW_BEZEL,
  ROW_BEZEL_LEVEL,
  ROW_BEZEL_SHARED,  // the border and its brightness for this game only, or one for every game
  ROW_MENU_COLOUR,   // the selection's colour in every app's menus (board_menu_look.h; the owner, 29 November)
  ROW_SHAKE_SHOT,    // shake twice for a screenshot, on or off (shake.h; the owner, 30 November); only on a board with the motion sensor
  ROW_DIRECTION,  // the screen's direction (the first-run setup's first step again)
  ROW_TOUCH_CAL,  // the touch calibration, under it (the owner, 30 November); only while the touch screen is in use (TOUCH_FEATURE)
  ROW_TUTORIAL,   // the short tour of the first start again (tutorial.h)
  ROW_BACK,
  ROW_COUNT
};
constexpr int FIRST_SETTINGS_ROW = ROW_SCREEN;
static bool onSettingsPage = false;
static int scrollTop = 0;  // the first row shown when the page has more rows than fit
static bool powerOffArmed = false;  // "Power off" was pressed once: B again does it
static bool downloadsAvailable = false;  // looked up once each time the menu opens: it asks the card

// The rows of the page shown.
static int visibleRows[ROW_COUNT];
static int visibleCount = 0;
static void buildVisibleRows() {
  visibleCount = 0;
  const int first = onSettingsPage ? FIRST_SETTINGS_ROW : 0, end = onSettingsPage ? ROW_COUNT : FIRST_SETTINGS_ROW;
  for (int r = first; r < end; r++) {
    if (r == ROW_FIGURE && !(game.isTamago && tamagoHasFigures()))
      continue;
    if (r == ROW_DOWNLOADS && !downloadsAvailable)
      continue;
    if (r == ROW_TOUCH_OFF && !gameIs4U())
      continue;
    if (r == ROW_LANGUAGE && !(game.isE0c6 && e0c6HasEnglish()))
      continue;
    if (r == ROW_CPU_SPEED && !(game.isE0c6 && e0c6HasFastMenus()))
      continue;
    if (r == ROW_TOUCH_CAL && !TOUCH_FEATURE)
      continue;
    if (r == ROW_SHAKE_SHOT && !shakeAvailable())
      continue;
    visibleRows[visibleCount++] = r;
  }
}

// Shows the settings page, or the menu again with "Settings" selected.
static void openPage(bool settings, int *selected) {
  onSettingsPage = settings;
  buildVisibleRows();
  scrollTop = 0;
  powerOffArmed = false;
  *selected = 0;
  for (int i = 0; i < visibleCount && !settings; i++) {
    if (visibleRows[i] == ROW_SETTINGS)
      *selected = i;
  }
}

// The P's downloads hold its VDP pierces: the row says so.
static bool downloadsHavePierces() {
  return gameIsPs();
}

// The menu's own page has room for all its rows; the settings page shows MENU_LIST_ROWS and scrolls, the selection in the middle.
static int settingsRowH() {
  return onSettingsPage ? MENU_LIST_ROW_H : MENU_PAGE_ROW_H;
}
static int shownRows() {
  return min(visibleCount, onSettingsPage ? MENU_LIST_ROWS : 6);
}
static void keepSelectionShown(int selected) {
  scrollTop = menuLookScroll(selected, shownRows(), visibleCount);
}

// The word over the B key: the same on every row (board_menu_look.h).
static const char *rowKeyWord(int) {
  return MENU_CHOOSE_WORD;
}

// The game's name as the game list gives it on a row of its own ("P's", "iD L 15th", "ON Fairy"), not its file's ("ps_en"): the
// owner, 24 November. A game the list knows by its file alone (a classic, a Meets build it has no name for) keeps that.
static const char *gameTitle() {
  static BoardGame named;
  static uint32_t namedHash = 0;
  static bool isNamed = false;
  if (game.profile < 0)
    return gameName();
  if (!isNamed || namedHash != game.hash) {
    const char *title = ROM_PROFILES[game.profile].title;
    uint32_t build = 0;  // which Meets or On it is: the word the card scan reads from the file, here from the loaded ROM
    if (game.isMeets && E && E->ovl[0])
      memcpy(&build, E->ovl[0] + BOARD_MEETS_BUILD_OFFSET, sizeof build);
    boardGameFill(&named, title, game.path, boardGameGroup(title, game.path, nullptr, build), build);
    namedHash = game.hash;
    isNamed = true;
  }
  return named.full[0] ? named.full : gameName();
}

static void drawSettings(uint16_t *canvas, int selected, bool full) {
  UiDrawScope again([=](uint16_t *c) { drawSettings(c, selected, full); });
  uiSetTarget(canvas);
  drawPanel(canvas, full);
  menuLookTitle(onSettingsPage ? "Settings" : gameTitle());  // the menu is the game's: its name is the title, and is said once
  if (onSettingsPage)
    menuLookTitleNote("V" TAMA_EMU32_VERSION);  // version.h: it follows every published build

  static const char *const LABELS[ROW_COUNT] = {
      "Game selection", "DLC", "Load figure", "Load files via USB", "Settings", "Power off", "Back",
      "Screen", "Brightness", "Volume", "Language", "Processor speed", "Disable touch screen", "Border", "Border brightness", "Border for", "Menu colour",
      "Shake screenshot", "Screen direction", "Touch calibration", "Tutorial", "Back"};
  keepSelectionShown(selected);
  const int rowH = settingsRowH();
  menuLookScrollBar(SETTINGS_ROW_TOP, shownRows() * rowH, shownRows(), visibleCount, scrollTop);
  for (int i = scrollTop; i < scrollTop + shownRows(); i++) {
    const int row = visibleRows[i];
    char value[24] = "";
    const char *label = row == ROW_DOWNLOADS && downloadsHavePierces() ? "Pierces & DLC" : LABELS[row];
    switch (row) {
      case ROW_FIGURE: {
        const char *path = tamagoFigurePath();
        if (!path[0]) {
          snprintf(value, sizeof value, "None");
        } else {
          char figure[FIGURE_NAME_MAX];
          romLabelOf(path, figure, sizeof figure);
          snprintf(value, sizeof value, "%.20s", figure);
        }
        break;
      }
      case ROW_SCREEN:
        snprintf(value, sizeof value, "%s", gameSettings.screenMode == SCREEN_ALWAYS_ON ? "Always on" : "Timer");
        break;
      case ROW_BRIGHTNESS:
        snprintf(value, sizeof value, "%d%%", gameSettings.brightness * 20);
        break;
      case ROW_VOLUME:
        snprintf(value, sizeof value, "%s", audioVolumeName());
        break;
      case ROW_TOUCH_OFF:
        snprintf(value, sizeof value, "%s", gameSettings.touchOff ? "Yes" : "No");
        break;
      case ROW_LANGUAGE:
        snprintf(value, sizeof value, "%s", e0c6English() ? "English" : "Japanese");
        break;
      case ROW_CPU_SPEED:
        snprintf(value, sizeof value, "%s", e0c6FastMenus() ? "Fast menus" : "Normal");
        break;
      case ROW_BEZEL:
        snprintf(value, sizeof value, "%s", bezelName());
        break;
      case ROW_BEZEL_LEVEL:
        snprintf(value, sizeof value, "%d%%", BEZEL_LEVELS[bezelLevel]);
        break;
      case ROW_BEZEL_SHARED:
        snprintf(value, sizeof value, "%s", gameBorderShared() ? "All games" : "This game");
        break;
      case ROW_MENU_COLOUR:
        snprintf(value, sizeof value, "%s", menuLookAccentName());
        break;
      case ROW_SHAKE_SHOT:
        snprintf(value, sizeof value, "%s", shakeEnabled() ? "On" : "Off");
        break;
      case ROW_DIRECTION:
        snprintf(value, sizeof value, "%s", boardRotationFlipped() ? "Flipped" : "Normal");
        break;
      case ROW_POWER_OFF:
        if (powerOffArmed)
          snprintf(value, sizeof value, "Press B again");
        break;
    }
    // (a long value, a figure's file name, is cut to the room right of the label: menuLookRow)
    menuLookRow(SETTINGS_ROW_TOP + (i - scrollTop) * rowH, rowH, i == selected, label, value, row == ROW_POWER_OFF && powerOffArmed);
  }
  // nothing under the rows: a row's name and value say what it is (the owner, 24 November: no describing lines); only a warning
  if (menuNote)
    menuLookHelp(menuNote, nullptr, true);
  menuLookHints(rowKeyWord(visibleRows[selected]));
}

// Changes the setting of a row; returns true when the frame behind the panel has to be redrawn (the bezel preview).
// ---- Border: a list like Game selection, with the selected border's picture (the owner, 26 November) -----------------------------
// "None", then the borders on the card (/borders/*.bdr, put there by the web app). The picture is the whole panel drawn small, the game's
// square dark in the middle, at the chosen border brightness.
static char borderNames[BEZEL_CARD_MAX][BEZEL_CARD_NAME];
static int borderCount = 0;

static void drawBorderPicture(uint16_t *canvas, int selected) {
  constexpr int S = BOARD_PREVIEW_SIZE;
  const bool have = selected > 0 && bezelPeek(borderNames[selected - 1]);
  for (int y = 0; y < S; y++) {
    if (PREVIEW_Y + y < uiClipTop() || PREVIEW_Y + y >= uiClipBottom())
      continue;
    uint16_t *row = canvas + (size_t)(PREVIEW_Y + y) * UI_W + PREVIEW_X;
    const int py = y * LCD_HEIGHT / S;
    for (int x = 0; x < S; x++) {
      const int px = x * LCD_WIDTH / S;
      const bool game = px >= LCD_X0 && px < LCD_X0 + LCD_PX && py >= LCD_Y0 && py < LCD_Y0 + LCD_PX;
      row[x] = game ? 0x2104 : have ? bezelDim(bezelPeekPixel(px, py)) : 0;
    }
  }
  uiStrokeRound(PREVIEW_X, PREVIEW_Y, S, S, MENU_BAR_RADIUS, 2, MENU_TRACK, 16);
  if (!have)
    uiText(UI_FONT_SMALL, PREVIEW_X + 12, PREVIEW_Y + S - 20, selected ? "Can't read" : "No border", MENU_QUIET);
}

static void drawBorderList(uint16_t *canvas, int selected, int scroll, bool full) {
  UiDrawScope again([=](uint16_t *c) { drawBorderList(c, selected, scroll, full); });
  const int total = borderCount + 1;
  uiSetTarget(canvas);
  drawPanel(canvas, full);
  menuLookTitle("Border");
  menuLookScrollBar(SWITCH_ROW_TOP, SWITCH_VISIBLE_ROWS * SWITCH_ROW_H - 8, SWITCH_VISIBLE_ROWS, total, scroll);
  drawBorderPicture(canvas, selected);
  for (int r = 0; r < SWITCH_VISIBLE_ROWS && scroll + r < total; r++) {
    const int i = scroll + r, top = SWITCH_ROW_TOP + r * SWITCH_ROW_H, baseline = menuLookBaseline(top, MENU_GAME_BAR_H);
    const bool on = i == selected;
    const char *name = i == 0 ? "None" : borderNames[i - 1];
    const bool inUse = i == 0 ? bezelTheme == 0 : (bezelTheme == BEZEL_CARD && !strcmp(name, bezelCardName()));
    const char *tag = inUse ? "In use" : "";
    if (on)
      menuLookBar(top, MENU_GAME_BAR_H, false, SWITCH_ROW_X, SWITCH_ROW_W);
    const int tagW = tag[0] ? uiTextWidth(UI_FONT_SMALL, tag) + 10 : 0;
    char cut[BEZEL_CARD_NAME + 4];
    menuLookFit(UI_FONT_BODY, name, MENU_RIGHT - MENU_GAME_TEXT_X - tagW, cut, sizeof cut);
    uiText(UI_FONT_BODY, MENU_GAME_TEXT_X, baseline, cut, on ? MENU_ON_ACCENT : MENU_TEXT);
    uiTextRight(UI_FONT_SMALL, MENU_RIGHT, baseline - 1, tag, on ? MENU_ON_ACCENT : MENU_QUIET);
  }
  menuLookHints(MENU_CHOOSE_WORD);
}

// Returns true when another border was chosen (it is saved: this game's, or every game's, as the Border for setting says).
static bool runBorderList(uint16_t *canvas) {
  borderCount = bezelCardList(borderNames, BEZEL_CARD_MAX);
  const int total = borderCount + 1;
  int selected = 0;
  for (int i = 0; i < borderCount; i++)
    if (bezelTheme == BEZEL_CARD && !strcmp(borderNames[i], bezelCardName()))
      selected = i + 1;
  int scroll = menuLookScroll(selected, SWITCH_VISIBLE_ROWS, total);
  MenuKeys keys;
  menuKeysBegin(&keys);
  drawBorderList(canvas, selected, scroll, false);
  pushWithTitle(canvas);
  Serial.printf("[settings] border list: %d on the card\n", borderCount);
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
      if (row >= 0 && row < SWITCH_VISIBLE_ROWS && scroll + row < total && tx >= SWITCH_ROW_X && tx < SWITCH_ROW_X + SWITCH_ROW_W) {
        next = scroll + row;
        choose = true;
      } else if (tapOutsidePanel(ty)) {
        back = true;
      }
    }
    if (next != selected) {
      selected = next;
      scroll = menuLookScroll(selected, SWITCH_VISIBLE_ROWS, total);
      drawBorderList(canvas, selected, scroll, false);
      pushPanel(canvas, false);
    }
    if (back) {
      done = true;
    } else if (choose) {
      const uint8_t before = bezelTheme;
      const String nameBefore = bezelCardName();
      if (selected == 0) {
        bezelTheme = 0;
      } else {
        // A border is 166 KB: the kept panel gives its memory up for it first, and comes back afterwards if there is room.
        const bool hadCache = panelCache != nullptr;
        free(panelCache);
        panelCache = nullptr;
        const bool loaded = bezelLoadCard(borderNames[selected - 1]);
        if (hadCache)
          panelCache = cacheAlloc();
        if (!loaded) {
          drawBorderList(canvas, selected, scroll, true);  // (the kept panel went: drawn in full)
          pushPanel(canvas, true);
          continue;  // not a border file: the picture already says so
        }
      }
      changed = bezelTheme != before || nameBefore != bezelCardName();
      bezelDirty = true;
      gameSaveBorder("bez", bezelTheme);
      gameSaveBorderName(bezelCardName());
      Serial.printf("[settings] border: %s\n", bezelName());
      done = true;
    }
    delay(6);
  }
  return changed;
}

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
      gfx->setBrightness(displayBrightnessFull());
      gameSaveSetting("brt", gameSettings.brightness);
      Serial.printf("[settings] brightness: %d%%\n", gameSettings.brightness * 20);
      return false;
    case ROW_VOLUME:
      audioNextVolume();
      return false;
    case ROW_LANGUAGE:
      e0c6SetEnglish(!e0c6English());
      return true;  // the game behind the sheet shows the other words now
    case ROW_CPU_SPEED:
      e0c6SetFastMenus(!e0c6FastMenus());
      return false;
    case ROW_TOUCH_OFF:
      gameSettings.touchOff = gameSettings.touchOff ? 0 : 1;
      gameSaveSetting("tch", gameSettings.touchOff);
      Serial.printf("[settings] touch screen: %s\n", gameSettings.touchOff ? "disabled" : "on (default)");
      return false;
    case ROW_BEZEL_LEVEL:
      bezelLevel = (uint8_t)((bezelLevel + 1) % BEZEL_LEVEL_COUNT);
      bezelDirty = true;
      gameSaveBorder("bzl", bezelLevel);
      Serial.printf("[settings] border brightness: %d%%\n", BEZEL_LEVELS[bezelLevel]);
      return true;
    case ROW_BEZEL_SHARED:
      gameSetBorderShared(!gameBorderShared());
      Serial.printf("[settings] border for: %s\n", gameBorderShared() ? "all games" : "this game");
      return false;
    case ROW_MENU_COLOUR:
      menuLookSetAccent((menuAccentIndex + 1) % MENU_ACCENT_COUNT);
      prefs.putUChar(MENU_ACCENT_KEY, menuAccentIndex);
      Serial.printf("[settings] menu colour: %s\n", menuLookAccentName());
      return true;  // everything in the new colour
    case ROW_SHAKE_SHOT:
      shakeSetEnabled(!shakeEnabled());
      Serial.printf("[settings] shake screenshot: %s\n", shakeEnabled() ? "on" : "off");
      return false;
    default:
      return false;
  }
}

// A key that moves the selection or changes a value: only the row left, the row selected and the foot (the help text and the key
// hints: B's word goes with the row) are drawn and pushed.
// The whole strip took 70 ms a press (25 ms drawing, 44 ms pushing 316 rows), and the menu felt laggy (the owner, 19 November).
static void redrawChangedRows(uint16_t *canvas, int before, int selected) {
  constexpr int HELP_TOP = MENU_FOOT_TOP, HELP_BOTTOM = MENU_KEPT_BOTTOM;
  const int bands[3][2] = {
      {SETTINGS_ROW_TOP + (before - scrollTop) * settingsRowH(), SETTINGS_ROW_TOP + (before - scrollTop + 1) * settingsRowH()},
      {SETTINGS_ROW_TOP + (selected - scrollTop) * settingsRowH(), SETTINGS_ROW_TOP + (selected - scrollTop + 1) * settingsRowH()},
      {HELP_TOP, HELP_BOTTOM},
  };
  for (int k = 0; k < 3; k++) {
    if (k == 1 && selected == before)
      continue;
    uiClipRows(bands[k][0], bands[k][1]);
    drawSettings(canvas, selected, false);
    uiPush(canvas, bands[k][0], bands[k][1] - bands[k][0]);
  }
  uiClipRows(0, UI_H);
}

bool menuRunGameList(SwitchRequest *request, bool openedFromSmart, bool openedFromPix) {
  uint16_t *canvas = uiCanvasAlloc();
  if (!canvas)
    return false;
  panelCache = cacheAlloc();
  listFromSmart = openedFromSmart;
  listFromPix = openedFromPix && !openedFromSmart;
  const bool picked = runGameList(canvas, request, false);
  listFromSmart = listFromPix = false;
  menuScreenWake();  // (a game list left without a key: not dark over the game)
  uiCanvasFree(canvas);
  free(panelCache);
  panelCache = nullptr;
  return picked;
}

bool menuRun(SwitchRequest *request) {
  uint16_t *canvas = uiCanvasAlloc();
  if (!canvas)
    return false;
  panelCache = cacheAlloc();
  audioSilence();
  powerOffArmed = false;
  menuNote = nullptr;
  downloadsAvailable = dlcAvailable();  // before the rows are chosen: the Downloads row needs it
  onSettingsPage = false;
  buildVisibleRows();
  scrollTop = 0;
  Serial.printf("[settings] menu open, PSRAM free %u, largest block %u\n",
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));

  int selected = 0, shownSelected = 0;  // the row selected on the panel as last pushed
  bool done = false, picked = false, redrawAll = false, newTitle = false;
  const uint8_t screenModeBefore = gameSettings.screenMode;
  MenuKeys keys;
  menuKeysBegin(&keys);  // the opening key may still be held
  powerWakePanel();  // opened over serial while the screen timer had the panel asleep
  drawSettings(canvas, selected, true);
  displayHideMenuPush(true);  // the sheet appears whole over the game, not wiped down it
  uiPush(canvas, 0, UI_H);
  displayHideMenuPush(false);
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
      menuNote = nullptr;
    }
    if (tapped) {
      if (ty >= SETTINGS_ROW_TOP && ty < SETTINGS_ROW_TOP + settingsRowH() * shownRows() && tx >= MENU_BAR_X && tx < MENU_BAR_X + MENU_BAR_W) {
        selected = scrollTop + (ty - SETTINGS_ROW_TOP) / settingsRowH();
        change = redraw = true;
      } else if (tapOutsidePanel(ty)) {
        back = true;
      }
    }
    if (change) {
      const int row = visibleRows[selected];
      menuNote = nullptr;
      if (row == ROW_FIGURE) {
        if (runFigureList())
          done = true;  // the game goes on with the figure on the stage
        menuKeysBegin(&keys);
        redrawAll = true;
      } else if (row == ROW_USB) {
        runUsbDrive(canvas);  // backing out returns here (finishing restarts the board)
        menuKeysBegin(&keys);
        redrawAll = true;
      } else if (row == ROW_CLOSE) {
        back = true;  // the menu's own Back: closes it
      } else if (row == ROW_SETTINGS || row == ROW_BACK) {
        openPage(row == ROW_SETTINGS, &selected);
        newTitle = true;
      } else if (row == ROW_GAME) {
        picked = runGameList(canvas, request, true);  // backing out of the list returns here
        if (picked && request->kind == SWITCH_RELOAD) {
          // The game being played, picked again: back to it as it was. This used to restart it from its reset and drop its saved game
          // (the snapshot, a classic's or Tama-Go's .sav) with no question, and the list opens on that row, so one B press did it
          // (the owner, 22 November: "fix the game reloading").
          Serial.println("[swap] the running game picked: back to it");
          picked = false;
          done = true;
        } else if (picked) {
          done = true;
        }
        menuKeysBegin(&keys);
        newTitle = true;  // the list drew on the kept panel
      } else if (row == ROW_POWER_OFF) {
        if (!powerOffArmed)
          powerOffArmed = true;  // the first press asks, the second switches off
        else
          lifecyclePowerOff();
      } else if (row == ROW_BEZEL) {
        runBorderList(canvas);  // backing out returns here
        menuKeysBegin(&keys);
        redrawAll = true;  // the border preview behind the panel may have changed
      } else if (row == ROW_DOWNLOADS) {
        if (!dlcMenuRun(canvas))  // backing out returns here
          menuNote = NO_MEMORY_NOTE;  // (it could not open: until 5 December the key press simply did nothing)
        menuKeysBegin(&keys);
        redrawAll = true;
      } else if (row == ROW_DIRECTION || row == ROW_TOUCH_CAL || row == ROW_TUTORIAL) {
        if (row == ROW_DIRECTION)
          setupDirectionRun(canvas);  // takes over the panel
        else if (row == ROW_TOUCH_CAL)
          calibrationRun(canvas);
        else
          tutorialRun(canvas);
        buttonsReloadRotation();
        bezelDirty = true;
        menuKeysBegin(&keys);
        redrawAll = true;
      } else if (changeSetting(row)) {
        redrawAll = true;  // the bezel preview behind the panel changed
      }
      redraw = true;
    }
    if (back && onSettingsPage) {  // back from the settings page goes to the menu, not out of it
      openPage(false, &selected);
      back = false;
      redraw = newTitle = true;
    }
    if (redraw) {
      const int scrollBefore = scrollTop;
      keepSelectionShown(selected);
      if (redrawAll) {
        drawSettings(canvas, selected, true);
        pushPanel(canvas, true);
      } else if (newTitle) {  // another page: the kept panel has room for its title
        drawSettings(canvas, selected, false);
        pushWithTitle(canvas);
      } else if (scrollTop != scrollBefore) {
        drawSettings(canvas, selected, false);
        pushPanel(canvas, false);
      } else {
        redrawChangedRows(canvas, shownSelected, selected);
      }
      shownSelected = selected;
      redrawAll = newTitle = false;
    }
    if (back) {
      done = true;
    }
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
  menuScreenWake();  // (closed without a key, over serial: the game is not left dark)
  Serial.println("[settings] menu closed");
  return picked;
}

constexpr uint32_t LOOK_AGAIN_MS = 4000;  // how often the card is looked at while there is no game

static void drawNoGame(uint16_t *canvas, bool cardReadable) {
  UiDrawScope again([=](uint16_t *c) { drawNoGame(c, cardReadable); });
  uiSetTarget(canvas);
  drawPanel(canvas, true);
  menuLookTitle("Game selection");
  if (cardReadable)
    menuLookEmpty("No ROMs found", "on the microSD card.", "Add them with the web app", "or Load files via USB.");  // one text on both screens, the tutorial's (the owner, 5 December)
  else
    menuLookEmpty("MicroSD card is required", "Put one in to add your ROMs.");
  uiTextCentered(UI_FONT_SMALL, MENU_KEY_B_X, MENU_HINT_Y, "menu", MENU_QUIET);
}

bool menuRunNoGame(SwitchRequest *request, bool cardReadable) {
  static int shown = -1;  // what is on the panel: drawn again only when it changes
  static bool keysReady = false;
  static MenuKeys keys;
  if (!keysReady) {
    menuKeysBegin(&keys);
    keysReady = true;
  }
  listCardSeen = cardReadable;
  if (shown != (int)cardReadable) {
    uint16_t *canvas = uiCanvasAlloc();
    if (canvas) {
      boardLoadingForget();
      drawNoGame(canvas, cardReadable);
      uiPush(canvas, 0, UI_H);
      uiCanvasFree(canvas);
      shown = (int)cardReadable;
      Serial.printf("[launcher] no game: %s\n", cardReadable ? "no ROM on the card" : "no card");
    }
  }
  const uint32_t t0 = millis();
  while (millis() - t0 < LOOK_AGAIN_MS) {
    consolePollWhileWaitingForRom();
    if (menuKeysPoll(&keys) & (MENU_CHOOSE | MENU_BACK)) {
      const bool picked = menuRun(request);
      shown = -1;
      keysReady = false;
      return picked && request->kind != SWITCH_RELOAD;
    }
    delay(6);
  }
  return false;
}

constexpr uint32_t HOLD_TO_OPEN_MS = MENU_OPEN_HOLD_MS;  // 1.5 s (board_menu.h)

void menuLoadLook() {
  menuLookSetAccent(prefs.getUChar(MENU_ACCENT_KEY, 0));
}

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
