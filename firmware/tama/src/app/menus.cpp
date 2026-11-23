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
#include "power.h"
#include "preview.h"
#include "romcard.h"
#include "e0c6.h"
#include <SD.h>
#include "tamago.h"
#include <TamaBoard.h>
#include <board_games.h>
#include "ui.h"

// ---- layout ------------------------------------------------------------------------------------------------------------------

constexpr int MENU_X = 30, MENU_Y = 62, MENU_W = 420, MENU_H = 372, MENU_RADIUS = 30;
constexpr int MENU_BOTTOM_EDGE = 434;          // a tap above MENU_Y or below this closes the menu
constexpr int CACHE_Y0 = 120, CACHE_Y1 = 436;  // the rows below the title: redrawn on every key press
constexpr int TITLE_TOP = 70;  // the kept panel starts here, so a new title (another page, a folder) is drawn without the slow full redraw
constexpr size_t CACHE_BYTES = (size_t)(CACHE_Y1 - TITLE_TOP) * UI_W * 2;
constexpr int TITLE_Y = 108;
constexpr int FOOTER_Y = 430;

// The game list: the chosen game's picture on the left, the rows on the right (the owner picked this layout, 18 November).
constexpr int SWITCH_ROW_TOP = 150, SWITCH_ROW_H = 46, SWITCH_VISIBLE_ROWS = 5, SWITCH_ROW_X = 214, SWITCH_ROW_W = 218;
constexpr int PREVIEW_X = 61, PREVIEW_Y = 150;  // BOARD_PREVIEW_SIZE square
constexpr int LIST_MOVE_BOTTOM = SWITCH_ROW_TOP + SWITCH_VISIBLE_ROWS * SWITCH_ROW_H;  // below the last row: only the key hint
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
  panelCache = (uint16_t *)heap_caps_malloc(CACHE_BYTES, MALLOC_CAP_SPIRAM);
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
      memcpy(panelCache, canvas + (size_t)TITLE_TOP * UI_W, CACHE_BYTES);
  } else {  // only the rows being drawn (uiClipRows)
    const int y0 = max(TITLE_TOP, uiClipTop()), y1 = min(CACHE_Y1, uiClipBottom());
    if (y1 > y0)
      memcpy(canvas + (size_t)y0 * UI_W, panelCache + (size_t)(y0 - TITLE_TOP) * UI_W, (size_t)(y1 - y0) * UI_W * 2);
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
    if (ch == 'U')
      uiDumpCanvas(canvas);
  }
}

// ---- keys ------------------------------------------------------------------------------------------------------------------

// The keys as TamaBoard's board_menu.h has them for every app; this app's buttons have the same bits (KEY_A, KEY_B, KEY_C).
void menuKeysBegin(MenuKeys *k) {
  menuKeysBeginWith(k, buttonsNow());
}

uint8_t menuKeysPoll(MenuKeys *k) {
  return menuKeysPollWith(k, buttonsNow());
}

void menuKeysHint(int y, const char *choose, const char *back) {
  char line[72];
  menuKeysHintText(line, sizeof line, choose, back);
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

static void buildEntries() {
  entryCount = 0;
  for (int i = 0; i < cardRomCount && entryCount < CARD_ROM_MAX; i++) {
    const CardRom &r = cardRoms[i];
    boardGameFill(&entries[entryCount++], ROM_PROFILES[r.profile].title, r.path, r.group, r.build);
  }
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
    for (int y = 0; y < S; y++)
      memcpy(canvas + (size_t)(PREVIEW_Y + y) * UI_W + PREVIEW_X, image + (size_t)y * S, S * 2);
  } else {  // never played here yet
    uiFillRound(PREVIEW_X, PREVIEW_Y, S, S, 12, uiRgb(34, 30, 54), 16);
    uiTextCentered(UI_FONT_SMALL, PREVIEW_X + S / 2, PREVIEW_Y + S / 2 - 4, "Launch to", UI_DIM);
    uiTextCentered(UI_FONT_SMALL, PREVIEW_X + S / 2, PREVIEW_Y + S / 2 + 16, "preview", UI_DIM);
  }
  uiStrokeRound(PREVIEW_X - 3, PREVIEW_Y - 3, S + 6, S + 6, 12, 2, COLOUR_PANEL_EDGE, 12);
  if (!rowCount)
    return;
  // Under it: what it is (a Meets build, the handheld, how many games a folder holds), and whether it is the one being played.
  const int16_t r = rows[selected];
  char what[24] = "";
  if (r < 0)
    snprintf(what, sizeof what, "%d games", boardGroupSize(entryGroup, entryCount, (uint8_t)-r));
  else
    strlcpy(what, entries[r].build[0] ? entries[r].build : entries[r].tag, sizeof what);
  uiTextCentered(UI_FONT_SMALL, PREVIEW_X + S / 2, PREVIEW_Y + S + 26, what, COLOUR_TAG);
  if (rowIsPlaying(selected))
    uiTextCentered(UI_FONT_SMALL, PREVIEW_X + S / 2, PREVIEW_Y + S + 48, "playing", COLOUR_VALUE);
}

static void drawGameList(uint16_t *canvas, int selected, int scroll, const char *note, bool full) {
  uiSetTarget(canvas);
  drawPanel(canvas, full);
  uiTextCentered(UI_FONT_HEAD, 240, TITLE_Y, openGroup ? boardViewName(openGroup) : "Switch Tamagotchi", UI_WHITE);
  if (rowCount > SWITCH_VISIBLE_ROWS) {
    char position[16];
    snprintf(position, sizeof position, "%d / %d", selected + 1, rowCount);
    uiTextCentered(UI_FONT_SMALL, 240, 136, position, UI_DIM);
  }
  drawPreview(canvas, selected);
  for (int r = 0; r < SWITCH_VISIBLE_ROWS && scroll + r < rowCount; r++) {
    const int i = scroll + r, top = SWITCH_ROW_TOP + r * SWITCH_ROW_H;
    char name[24], tag[20];  // a family or folder and how many games it holds, or a game (boardGamesRowText)
    boardGamesRowText(entries, entryCount, rows[i], openGroup, name, sizeof name, tag, sizeof tag);
    if (rows[i] < 0)
      snprintf(tag, sizeof tag, "%d >", boardGroupSize(entryGroup, entryCount, (uint8_t)-rows[i]));
    else if (!strcmp(tag, entries[rows[i]].tag))  // the handheld: said under the picture
      tag[0] = 0;
    if (i == selected)
      uiFillRound(SWITCH_ROW_X, top, SWITCH_ROW_W, 38, 12, COLOUR_SELECTION, 16);
    const int tagW = tag[0] ? uiTextWidth(UI_FONT_SMALL, tag) + 10 : 0;
    const bool fits = uiTextWidth(UI_FONT_BODY, name) <= SWITCH_ROW_W - 26 - tagW;
    uiText(fits ? UI_FONT_BODY : UI_FONT_SMALL, SWITCH_ROW_X + 14, top + 26, name, UI_WHITE);
    uiTextRight(UI_FONT_SMALL, SWITCH_ROW_X + SWITCH_ROW_W - 12, top + 25, tag, COLOUR_TAG);
  }
  if (note)
    uiTextCentered(UI_FONT_BODY, 240, 412, note, COLOUR_NOTE);
  else
    menuKeysHint(414, "choose", openGroup && !boardViewParent(openGroup) ? "all games" : "back");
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
// While the card is scanned (the game list, the figures, the downloads): a bar, so a slow scan shows it is working. Only once
// the scan has taken LOADING_AFTER_MS: a quick one goes straight to its list.
constexpr uint32_t LOADING_AFTER_MS = 150, LOADING_EVERY_MS = 50;  // each update redraws and pushes only the bar's band (~8 ms)
constexpr int LOADING_BAR_X = 100, LOADING_BAR_Y = 262, LOADING_BAR_W = 280, LOADING_BAR_H = 14;
constexpr int LOADING_BAND_TOP = 256, LOADING_BAND_BOTTOM = 314;  // the bar and the count under it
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

void menuLoadingStep(int seen, int found) {
  const uint32_t ms = millis();
  if (ms - loading.startMs < LOADING_AFTER_MS || (loading.shown && ms - loading.drawnMs < LOADING_EVERY_MS))
    return;
  uint16_t *canvas = loading.canvas;
  const bool full = !loading.shown && !loading.panelKept;  // opened on its own: the panel is not on the screen yet
  uiSetTarget(canvas);
  if (loading.shown)
    uiClipRows(LOADING_BAND_TOP, LOADING_BAND_BOTTOM);  // the title and the line above stay as they are
  drawPanel(canvas, full);
  uiTextCentered(UI_FONT_HEAD, 240, TITLE_Y, loading.title, UI_WHITE);
  uiTextCentered(UI_FONT_BODY, 240, 230, loading.line, UI_WHITE);
  uiFillRound(LOADING_BAR_X, LOADING_BAR_Y, LOADING_BAR_W, LOADING_BAR_H, LOADING_BAR_H / 2, uiRgb(46, 38, 84), 8);
  if (loading.expected > 0) {  // as far along as the last scan's count of files
    const int w = LOADING_BAR_W * min(seen, loading.expected) / loading.expected;
    if (w >= LOADING_BAR_H)
      uiFillRound(LOADING_BAR_X, LOADING_BAR_Y, w, LOADING_BAR_H, LOADING_BAR_H / 2, COLOUR_SELECTION, 8);
  } else {  // no count yet (the first scan): a block that slides along with the time
    const int w = LOADING_BAR_W / 4, x = LOADING_BAR_X + (int)((ms - loading.startMs) / 4) % (LOADING_BAR_W - w);
    uiFillRound(x, LOADING_BAR_Y, w, LOADING_BAR_H, LOADING_BAR_H / 2, COLOUR_SELECTION, 8);
  }
  if (loading.one) {
    char text[40];
    snprintf(text, sizeof text, "%d %s found", found, found == 1 ? loading.one : loading.many);
    uiTextCentered(UI_FONT_SMALL, 240, 306, text, UI_DIM);
  }
  if (loading.shown) {
    uiClipRows(0, UI_H);
    uiPush(canvas, LOADING_BAND_TOP, LOADING_BAND_BOTTOM - LOADING_BAND_TOP);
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
  menuLoadingBegin(canvas, "Switch Tamagotchi", "Looking for games on the card", "game", "games", filesLastScan, panelKept);
  filesLastScan = 0;
  cardScan([](int filesSeen, int romsFound) {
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
    drawGameList(canvas, 0, 0, "No ROMs on the SD card", true);
    uiPush(canvas, 0, UI_H);
    delay(NOTE_SHOWN_MS);
  } else {
    int selected = openView(BOARD_GROUP_NONE);
    int scroll = scrollFor(selected, 0);
    MenuKeys keys;
    menuKeysBegin(&keys);
    if (panelKept) {  // opened from the menu: its panel is kept, only the title and rows change
      drawGameList(canvas, selected, scroll, nullptr, false);
      pushWithTitle(canvas);
    } else {
      drawGameList(canvas, selected, scroll, nullptr, true);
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
        selected = next;
        scroll = scrollFor(selected, scroll);
        uiClipRows(CACHE_Y0, LIST_MOVE_BOTTOM);  // a move changes nothing below the rows: the key hint stays
        drawGameList(canvas, selected, scroll, nullptr, false);
        uiClipRows(0, UI_H);
        uiPush(canvas, CACHE_Y0, LIST_MOVE_BOTTOM - CACHE_Y0);
      }
      if (back && openGroup) {  // out of a group: back to where its row is (every game, or the card folder it is in), on that row
        const int16_t groupRow = -(int16_t)openGroup;
        selected = openView(boardViewParent(openGroup));
        for (int i = 0; i < rowCount; i++) {
          if (rows[i] == groupRow)
            selected = i;
        }
        scroll = scrollFor(selected, 0);
        drawGameList(canvas, selected, scroll, nullptr, false);  // the title changes: the kept panel has room for it
        pushWithTitle(canvas);
        menuKeysBegin(&keys);  // C is still held
      } else if (back) {
        done = true;
      } else if (choose && rows[selected] < 0) {  // a group: its games
        Serial.printf("[swap] %s: %d games\n", boardViewName(-rows[selected]), boardGroupSize(entryGroup, entryCount, -rows[selected]));
        selected = openView((uint8_t)-rows[selected]);
        scroll = scrollFor(selected, 0);
        drawGameList(canvas, selected, scroll, nullptr, false);  // the title changes: the kept panel has room for it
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
    panelCache = (uint16_t *)heap_caps_malloc(CACHE_BYTES, MALLOC_CAP_SPIRAM);
  static int filesLastScan = 0;
  const uint32_t openedMs = millis();
  menuLoadingBegin(canvas, "Load figure", "Looking for figures on the card", "figure", "figures", filesLastScan, false);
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

// The menu is short (the owner's layout, 19 November): Game selection, then the running game's own things (its pierces and
// downloads, figures, test mode: none for a game without any), then Settings, Emulation settings and Power off. Settings is a
// page of its own with the board's settings.
enum SettingsRow {
  ROW_GAME,
  ROW_DOWNLOADS,  // P's (VDP pierces are among them), iD L, iD and 4U, from the card only
  ROW_FIGURE,     // Tama-Go only: the figure stage
  ROW_SETTINGS,   // opens the settings page
  ROW_EMULATION,  // every game: its own page of emulation settings (today: Manually select time)
  ROW_POWER_OFF,
  // the settings page
  ROW_SCREEN,  // the toy's own screen sleep; the Tama-Go and first-generation games get the board's one-minute timer
  ROW_BRIGHTNESS,
  ROW_VOLUME,  // for every game (one setting for the board, as in the Smart and Pix apps)
  ROW_BEZEL,
  ROW_BEZEL_LEVEL,
  ROW_BEZEL_SHARED,  // the border and its brightness for this game only, or one for every game
  ROW_TIME,  // every game: the board's clock (the RTC), set here
  ROW_SETUP,
  ROW_BACK,
  ROW_COUNT
};
constexpr int FIRST_SETTINGS_ROW = ROW_SCREEN;
static bool onSettingsPage = false;
static int scrollTop = 0;  // the first row shown when there are more than MAX_SHOWN_ROWS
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

// Eight rows have to fit above the help text at y 388; with more, the list scrolls.
constexpr int MAX_SHOWN_ROWS = 8;
static int settingsRowH() {
  return visibleCount > 6 ? 30 : SETTINGS_ROW_H;  // seven rows at 34 reach the help text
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
  uiTextCentered(UI_FONT_HEAD, 240, TITLE_Y, onSettingsPage ? "Settings" : "Menu", UI_WHITE);
  uiTextCentered(UI_FONT_SMALL, 240, 134, gameName(), UI_DIM);

  static const char *const LABELS[ROW_COUNT] = {
      "Game selection", "Downloads", "Load figure", "Settings", "Emulation settings", "Power off",
      "Screen", "Brightness", "Volume", "Border", "Border brightness", "Border for", "Time", TOUCH_FEATURE ? "Screen & touch setup" : "Screen direction", "Back"};
  keepSelectionShown(selected);
  for (int i = scrollTop; i < scrollTop + shownRows(); i++) {
    const int row = visibleRows[i];
    const int top = SETTINGS_ROW_TOP + (i - scrollTop) * settingsRowH(), baseline = top + 22;
    if (i == selected)
      uiFillRound(48, top, 384, 30, 12, COLOUR_SELECTION, 16);
    char value[24] = "";
    const char *label = row == ROW_DOWNLOADS && downloadsHavePierces() ? "Pierces & downloads" : LABELS[row];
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
      case ROW_SCREEN:
        snprintf(value, sizeof value, "%s", gameSettings.screenMode == SCREEN_ALWAYS_ON ? "Always on" : "Timer");
        break;
      case ROW_BRIGHTNESS:
        snprintf(value, sizeof value, "%d%%", gameSettings.brightness * 20);
        break;
      case ROW_VOLUME:
        snprintf(value, sizeof value, "%s", audioVolumeName());
        break;
      case ROW_BEZEL:
        snprintf(value, sizeof value, "%s", BEZEL_NAMES[bezelTheme]);
        break;
      case ROW_BEZEL_LEVEL:
        snprintf(value, sizeof value, "%d%%", BEZEL_LEVELS[bezelLevel]);
        break;
      case ROW_BEZEL_SHARED:
        snprintf(value, sizeof value, "%s", gameBorderShared() ? "All games" : "This game");
        break;
      case ROW_TIME:
        boardTimeText(value, sizeof value);
        break;
      case ROW_POWER_OFF:
        if (powerOffArmed)
          snprintf(value, sizeof value, "B to confirm");
        break;
    }
    // a long value (a game's file name) is cut to the room right of the label, never drawn over it
    const int room = 412 - (76 + uiTextWidth(UI_FONT_BODY, label) + 16);
    size_t length = strlen(value);
    if (uiTextWidth(UI_FONT_BODY, value) > room) {
      while (length > 0) {
        snprintf(value + length - 1, sizeof value - (length - 1), "...");
        length--;
        if (uiTextWidth(UI_FONT_BODY, value) <= room)
          break;
      }
    }
    uiText(UI_FONT_BODY, 76, baseline, label, UI_WHITE);
    uiTextRight(UI_FONT_BODY, 412, baseline, value, row == ROW_POWER_OFF ? COLOUR_WARNING : COLOUR_VALUE);
  }

  switch (visibleRows[selected]) {
    case ROW_FIGURE:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "Pick a figure from /figures.", UI_DIM);
      break;
    case ROW_GAME:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "Pick another Tamagotchi.", UI_DIM);
      break;
    case ROW_SCREEN:
      uiTextCentered(UI_FONT_SMALL, 240, 388,
                     gameSettings.screenMode == SCREEN_ALWAYS_ON ? "Screen stays on."
                     : (game.isTamago || game.isE0c6)            ? "Off after a minute with no key."
                                                                 : "Screen turns off on its own.",
                     UI_DIM);
      break;
    case ROW_BRIGHTNESS:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "Screen brightness.", UI_DIM);
      break;
    case ROW_VOLUME:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "Volume.", UI_DIM);
      break;
    case ROW_BEZEL:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "The border around the screen.", UI_DIM);
      break;
    case ROW_BEZEL_LEVEL:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "Border brightness.", UI_DIM);
      break;
    case ROW_BEZEL_SHARED:
      uiTextCentered(UI_FONT_SMALL, 240, 388, gameBorderShared() ? "Same border on every game." : "Each game keeps its own border.", UI_DIM);
      break;
    case ROW_TIME:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "Set the clock.", UI_DIM);
      break;
    case ROW_EMULATION:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "Clock options.", UI_DIM);
      break;
    case ROW_SETUP:
      uiTextCentered(UI_FONT_SMALL, 240, 388, TOUCH_FEATURE ? "Screen direction and touch." : "Flip the screen.", UI_DIM);
      break;
    case ROW_DOWNLOADS:
      uiTextCentered(UI_FONT_SMALL, 240, 388, downloadsHavePierces() ? "Add pierces and downloads." : "Add downloads.", UI_DIM);
      break;
    case ROW_SETTINGS:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "Screen, volume, border and clock.", UI_DIM);
      break;
    case ROW_BACK:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "Go back.", UI_DIM);
      break;
    default:
      uiTextCentered(UI_FONT_SMALL, 240, 388, "Save and turn off. B turns it back on.", UI_DIM);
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
      Serial.printf("[settings] brightness: %d%%\n", gameSettings.brightness * 20);
      return false;
    case ROW_VOLUME:
      audioNextVolume();
      return false;
    case ROW_BEZEL:
      bezelTheme = (uint8_t)((bezelTheme + 1) % BEZEL_COUNT);
      bezelDirty = true;
      gameSaveBorder("bez", bezelTheme);
      Serial.printf("[settings] border: %s\n", BEZEL_NAMES[bezelTheme]);
      return true;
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
    default:
      return false;
  }
}

// A key that moves the selection or changes a value: only the row left, the row selected and the help text are drawn and pushed.
// The whole strip took 70 ms a press (25 ms drawing, 44 ms pushing 316 rows), and the menu felt laggy (the owner, 19 November).
static void redrawChangedRows(uint16_t *canvas, int before, int selected) {
  constexpr int HELP_TOP = 370, HELP_BOTTOM = 414;  // the help lines at 388 and 404; the key hint under them never changes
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
    {"Manually select time", manualTimeOn, manualTimeToggle, "Off: uses the board's clock.", "On: set the time in the game."},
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
  drawEmulationSettings(canvas, selected, false);  // on the menu's kept panel: only the title and rows change
  pushWithTitle(canvas);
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
  panelCache = (uint16_t *)heap_caps_malloc(CACHE_BYTES, MALLOC_CAP_SPIRAM);
  listFromSmart = openedFromSmart;
  listFromPix = openedFromPix && !openedFromSmart;
  const bool picked = runGameList(canvas, request, false);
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
  panelCache = (uint16_t *)heap_caps_malloc(CACHE_BYTES, MALLOC_CAP_SPIRAM);
  audioSilence();
  powerOffArmed = false;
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
      } else if (row == ROW_TIME) {
        if (timeSetRun(canvas, false))
          boardTimeResyncRequest();
        menuKeysBegin(&keys);
        redrawAll = true;
      } else if (row == ROW_EMULATION) {
        runEmulationSettings(canvas);
        menuKeysBegin(&keys);
        newTitle = true;  // the page drew on the kept panel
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
