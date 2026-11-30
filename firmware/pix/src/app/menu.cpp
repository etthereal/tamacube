#include "menu.h"

#include <Preferences.h>
#include <SD.h>
#include <TamaBoard.h>
#include <esp_heap_caps.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_sleep.h>

#include "camera.h"
#include "core.h"
#include "game.h"
#include "input.h"
#include "pixflash.h"
#include "resume.h"
#include "screen.h"
#include "sound.h"
#include "ui.h"
#include <board_menu_look.h>

extern Preferences prefs;  // pix.ino
void clocksSave();         // pix.ino

// The same menu as the Smart app's (firmware/smart/src/app/menu.cpp), which follows the Tamagotchi app's. The key loop and the rows are
// this app's own (they are tied to its rows and screen module); how they look is shared.
// The positions, colours and pieces of the menus are TamaBoard's board_menu_look.h: the same in every app.
constexpr int CACHE_Y0 = MENU_ROWS_TOP, CACHE_Y1 = MENU_KEPT_BOTTOM;  // the rows below the title: redrawn on every key press
constexpr int TITLE_TOP = MENU_KEPT_TOP;  // the kept panel starts here, so a new title (another page, the game list) needs no slow full redraw
constexpr size_t CACHE_BYTES = (size_t)(CACHE_Y1 - TITLE_TOP) * UI_W * 2;
constexpr int ROW_TOP = MENU_ROW_TOP;
constexpr int BRIGHTNESS_MIN = 1, BRIGHTNESS_MAX = 5, BRIGHTNESS_DEFAULT = 3, BRIGHTNESS_STEP = 51;
constexpr const char *BRIGHTNESS_KEY = "pxbrt";
// The game list as the Tamagotchi app's: the chosen game's picture on the left, the rows on the right.
constexpr int SWITCH_ROW_TOP = MENU_GAME_ROW_TOP, SWITCH_ROW_H = MENU_GAME_ROW_H, SWITCH_VISIBLE_ROWS = MENU_GAME_ROWS;
constexpr int SWITCH_ROW_X = MENU_GAME_BAR_X, SWITCH_ROW_W = MENU_GAME_BAR_W;
constexpr int PREVIEW_X = MENU_PICTURE_X, PREVIEW_Y = MENU_PICTURE_Y;  // BOARD_PREVIEW_SIZE square
constexpr int LIST_MOVE_BOTTOM = SWITCH_ROW_TOP + SWITCH_VISIBLE_ROWS * SWITCH_ROW_H;  // below the last row: only the key hints
constexpr uint32_t NOTE_SHOWN_MS = 1800;

// The menu as the Tamagotchi app's (the owner's layout, 19 November): Game selection, the game's own things (its version and camera
// picture), Settings (a page of its own), Power off. No Emulation settings: the Pix has none yet. "Load files via USB" above Settings,
// as in the Tamagotchi app (the owner, 28 November): seven rows now, six shown, the rest by scrolling as in that app.
enum Row { ROW_GAME, ROW_VERSION, ROW_CAMERA, ROW_USB, ROW_SETTINGS, ROW_POWER_OFF, ROW_BRIGHTNESS, ROW_VOLUME, ROW_COLOUR, ROW_BACK, ROW_COUNT };
static const char *const LABELS[ROW_COUNT] = {"Game selection", "Pix version", "Camera picture", "Load files via USB", "Settings",
                                              "Power off", "Brightness", "Volume", "Menu colour", "Back"};
enum Page { PAGE_MENU, PAGE_SETTINGS, PAGE_COUNT };
constexpr int PAGE_ROWS_MAX = 8;
constexpr int MENU_ROWS_SHOWN = 6;  // of the menu's own page, as in the Tamagotchi app
static const int8_t PAGE_ROWS[PAGE_COUNT][PAGE_ROWS_MAX] = {
    {ROW_GAME, ROW_VERSION, ROW_CAMERA, ROW_USB, ROW_SETTINGS, ROW_POWER_OFF, ROW_BACK, -1},  // Back on the menu itself, last: on with the game (the owner, 24 November)
    {ROW_BRIGHTNESS, ROW_VOLUME, ROW_COLOUR, ROW_BACK, -1},
};
static const char *const PAGE_TITLES[PAGE_COUNT] = {"Tamagotchi Pix", "Settings"};  // the menu is the game's: its name is the title
static int page = PAGE_MENU;

static int pageRowCount() {
  int n = 0;
  while (n < PAGE_ROWS_MAX && PAGE_ROWS[page][n] >= 0)
    n++;
  return n;
}

// The keys down now as TamaBoard's board_menu.h counts them: every menu here goes through menuKeysPollWith, as in the other apps.
static uint8_t keyBits() {
  const RawKeys k = inputKeys();
  return (k.a ? MENU_KEY_A : 0) | (k.b ? MENU_KEY_B : 0) | (k.c ? MENU_KEY_C : 0);
}

// Testing: serial 'U' inside the menu sends "[ui]#" + the 480 x 480 RGB565 canvas, as in the other apps.
static void dumpCanvas(const uint16_t *canvas) {
  Serial.print("[ui]#");
  const uint8_t *q = (const uint8_t *)canvas;
  for (size_t o = 0; o < (size_t)UI_W * UI_H * 2; o += 64) {
    while (Serial.availableForWrite() < 64)
      delay(1);
    Serial.write(q + o, 64);
  }
}

// Serial input inside the menu, as in every app (TamaBoard's board_menu.h): a / b / c / C are keys, U sends the canvas. The toy is
// paused while the menu is open, so its console waits: other bytes are dropped.
static void serviceSerial(const uint16_t *canvas) {
  while (Serial.available()) {
    const int ch = Serial.read();
    if (ch == 'U')
      dumpCanvas(canvas);
    else
      menuSerialKey(ch);
  }
}
static bool versionMissing = false;    // "Pix version" was pressed and the other game's file is not on the card

static int brightness = BRIGHTNESS_DEFAULT;
int menuBrightness() {
  return brightness;
}
static bool powerOffArmed = false;      // "Power off" was pressed once: B again does it
static bool usbArmed = false;           // the same for "Load files via USB": it saves the game and restarts the board
static uint16_t *panelCache = nullptr;  // the dimmed picture and the panel are slow to draw: kept, so a key press only redraws the rows

void menuBegin() {
  menuLookSetAccent(prefs.getUChar(MENU_ACCENT_KEY, 0));  // the Menu colour (the same in every app)
  brightness = prefs.getUChar(BRIGHTNESS_KEY, BRIGHTNESS_DEFAULT);
  if (brightness < BRIGHTNESS_MIN || brightness > BRIGHTNESS_MAX)
    brightness = BRIGHTNESS_DEFAULT;
  boardLoadingPanelTake();  // at the start the loading screen's task is still drawing its bar: one at a time on the panel
  gfx->setBrightness((uint8_t)(brightness * BRIGHTNESS_STEP));
  boardLoadingPanelGive();
}

static void drawPanel(uint16_t *canvas, const char *title) {
  memset(canvas, 0, (size_t)UI_W * UI_H * 2);
  const uint16_t *picture = screenPicture();
  for (int y = 0; y < PIX_PICTURE_H; y++) {
    for (int x = 0; x < PIX_PICTURE_W; x++) {
      const uint16_t c = uiBlend(picture[y * PIX_PICTURE_W + x], 0, 10);
      uint16_t *d = canvas + (size_t)(SCREEN_PICTURE_Y0 + y * SCREEN_SCALE) * UI_W + SCREEN_PICTURE_X0 + x * SCREEN_SCALE;
      for (int dy = 0; dy < SCREEN_SCALE; dy++) {
        for (int dx = 0; dx < SCREEN_SCALE; dx++)
          d[dy * UI_W + dx] = c;
      }
    }
  }
  menuLookSheet();
  memcpy(panelCache, canvas + (size_t)TITLE_TOP * UI_W, CACHE_BYTES);  // kept without the title: pages and the list draw their own
  menuLookTitle(title);
}

// As the Tamagotchi app's menu: a key redraws and pushes only the rows it changed, and a new title goes on the kept panel.
static int bandTop = 0, bandBottom = UI_H;  // the rows being drawn now (uiClipRows): the kept panel is put back only there
static void setBand(int y0, int y1) {
  bandTop = y0;
  bandBottom = y1;
  uiClipRows(y0, y1);
}

static void restorePanel(uint16_t *canvas, const char *title) {
  const int y0 = max(TITLE_TOP, bandTop), y1 = min(CACHE_Y1, bandBottom);
  if (y1 > y0)
    memcpy(canvas + (size_t)y0 * UI_W, panelCache + (size_t)(y0 - TITLE_TOP) * UI_W, (size_t)(y1 - y0) * UI_W * 2);
  menuLookTitle(title);
}

static void pushWithTitle(const uint16_t *canvas) {
  uiPush(canvas, TITLE_TOP, CACHE_Y1 - TITLE_TOP);
}

// The menu's own page has room for its rows; a page of settings has the lists' rows.
static int rowH() {
  return page == PAGE_MENU ? MENU_PAGE_ROW_H : MENU_LIST_ROW_H;
}

// A page with more rows than fit scrolls, the selection in the middle (TamaBoard's menuLookScroll, as the Tamagotchi app's menu).
static int scrollTop = 0;  // the first row shown, as last drawn
static int shownRows() {
  return min(pageRowCount(), page == PAGE_MENU ? MENU_ROWS_SHOWN : MENU_LIST_ROWS);
}

static void drawRows(uint16_t *canvas, int selected) {
  restorePanel(canvas, PAGE_TITLES[page]);
  scrollTop = menuLookScroll(selected, shownRows(), pageRowCount());
  menuLookScrollBar(ROW_TOP, shownRows() * rowH(), shownRows(), pageRowCount(), scrollTop);
  for (int i = scrollTop; i < scrollTop + shownRows(); i++) {
    const int row = PAGE_ROWS[page][i];
    char value[32] = "";
    if (row == ROW_VERSION)
      snprintf(value, sizeof value, "%s", game().name);
    else if (row == ROW_CAMERA)
      snprintf(value, sizeof value, "%.14s", cameraRandom() ? "random" : *cameraName() ? cameraName() : "none");
    else if (row == ROW_BRIGHTNESS)
      snprintf(value, sizeof value, "%d%%", brightness * 20);  // 20..100%, as in the Tamagotchi app
    else if (row == ROW_VOLUME)
      snprintf(value, sizeof value, "%s", soundVolumeName());
    else if (row == ROW_COLOUR)
      snprintf(value, sizeof value, "%s", menuLookAccentName());
    else if ((row == ROW_POWER_OFF && powerOffArmed) || (row == ROW_USB && usbArmed))
      snprintf(value, sizeof value, "Press B again");
    menuLookRow(ROW_TOP + (i - scrollTop) * rowH(), rowH(), i == selected, LABELS[row], value, row == ROW_POWER_OFF && powerOffArmed);
  }
  // Under the rows: only a warning, or what to do when something is missing (the owner, 24 November: no lines that describe a
  // row); over the B key: what B does there.
  const char *word = "change";
  switch (PAGE_ROWS[page][selected]) {
    case ROW_GAME:
      word = "open";
      break;
    case ROW_VERSION: {
      const PixGame &other = gameAt((gameIndex() + 1) % gameCount());
      char hint[64];
      if (versionMissing) {
        snprintf(hint, sizeof hint, "%s is not on the card.", other.romPath);
        menuLookHelp(hint, nullptr, true);
      }
      word = "switch";
      break;
    }
    case ROW_CAMERA:
      if (!cameraCount())  // nothing to show the toy yet: where pictures go
        menuLookHelp("Add pictures to /pix_camera.");
      word = "next";
      break;
    case ROW_SETTINGS:
      word = "open";
      break;
    case ROW_USB:
      word = "start";
      break;
    case ROW_BACK:
      word = "back";
      break;
    case ROW_POWER_OFF:
      word = "turn off";
      break;
  }
  menuLookHints(word);
}

// Before the board leaves the toy: every page it changed goes into /pix_party.bin, then its state into /pix.sav (it goes on from there
// next time), and the clocks into NVS. Without the state (a card error) the toy starts again from its flash next time: what it had
// not saved to its own flash yet is lost, as when the real toy's batteries come out.
static void saveEverything() {
  if (!resumeSave())
    pixFlashWriteBack(-1);
  clocksSave();
  pixFlashRemember();
}

[[noreturn]] static void powerOff() {
  Serial.println("[pix] power off");
  boardAudioOff();  // the amplifier off before anything else stops: no pop
  gfx->fillScreen(RGB565_BLACK);
  saveEverything();
  gfx->setBrightness(0);
  delay(100);
  pmuSoftOff();  // on battery everything goes dark; B wakes it, into this app
  delay(2000);
  // Still powered (USB): deep sleep, as the Tamagotchi app does. A or C wakes it.
  Serial.println("[pix] still powered (USB): deep sleep, A or C wakes it");
  esp_sleep_enable_ext1_wakeup((1ULL << PIN_BTN_A) | (1ULL << PIN_BTN_C), ESP_EXT1_WAKEUP_ANY_LOW);
  esp_deep_sleep_start();
}

// "Load files via USB" (the owner, 28 November: the row every app's menu has). Only the Tamagotchi app has the USB drive (TamaBoard's
// board_games.h says why): this game is saved as before any leaving, and the board restarts into that app, which runs the drive and
// restarts into this one when it ends; the Pix then goes on where it was. Returns only when the Tamagotchi app is not on the chip.
static void loadFilesViaUsb() {
  if (!boardUsbHandOver(prefs, BOARD_USB_FROM_PIX)) {
    Serial.println("[pix] Load files via USB: the Tamagotchi app is not installed");
    gfx->setTextSize(3);
    gfx->setTextColor(0xFFFF);
    gfx->fillScreen(RGB565_BLACK);
    gfx->setCursor(30, 220);
    gfx->print("Tamagotchi app missing");
    delay(2500);
    return;
  }
  Serial.println("[pix] Load files via USB: saving, then the Tamagotchi app runs the drive");
  gfx->fillScreen(RGB565_BLACK);  // black while it saves, as for a game switch
  saveEverything();
  boardAudioOff();  // the speaker amplifier off before the restart: no pop
  delay(100);
  ESP.restart();
}

// The other Pix (game.h): this game saved as before any leaving, the choice kept, and a restart into this app, which opens the other
// game's file. False (nothing changed): that file is not on the card.
static bool switchVersion() {
  const int next = (gameIndex() + 1) % gameCount();
  pixFlashLock();
  const bool there = SD.exists(gameAt(next).romPath);
  pixFlashUnlock();
  if (!there)
    return false;
  Serial.printf("[pix] switching to %s\n", gameAt(next).name);
  gfx->fillScreen(RGB565_BLACK);
  saveEverything();
  gameChoose(next);
  boardAudioOff();  // the speaker amplifier off before the restart: no pop
  delay(100);
  ESP.restart();
  return true;
}

// ---- game selection ----------------------------------------------------------------------------------------------------------------
// The Tamagotchi app's game list, shown here over this game the moment "Game selection" is pressed (until 15 November
// this app saved and restarted into the Tamagotchi app to show it: three seconds of black panel, which the owner's videos set
// beside the Tamagotchi app's own instant list). The games come from TamaBoard's boardGamesList, the layout, colours and keys from
// the Tamagotchi app's menus.cpp. Nothing is saved or restarted until another game is chosen; then it is as in that app: a black
// panel while this game is saved, a restart, and the chosen game's own start.
// The list as boardGamesList gives it and as it is shown: a family with two or more games is one row, opened like a folder
// (boardGamesView). In PSRAM while the list is open, as in the Smart app.
struct GameList {
  BoardGame games[BOARD_GAMES_MAX];
  uint8_t group[BOARD_GAMES_MAX];
  int16_t rows[BOARD_GAMES_MAX];  // a game's index, or -view for a family's or card folder's row
  int rowCount;
  uint8_t open;  // the family or card folder whose games are shown, or BOARD_GROUP_NONE: every game
};
static GameList *list = nullptr;
static int listedCount = 0;
static uint16_t *previewImage = nullptr;  // the selected game's picture (TamaBoard's board_games), in PSRAM
static int previewShown = -2;              // the game whose picture it holds (-2: none read yet)
static bool previewOk = false;

// While the card is scanned for the list: the bar of the Tamagotchi app's menus (its menus.cpp, menuLoadingStep), so a slow scan
// shows it is working. Only once the scan has taken LOADING_AFTER_MS: a quick one goes straight to the list.
constexpr uint32_t LOADING_AFTER_MS = 150, LOADING_EVERY_MS = 50;  // each update redraws and pushes only the bar's band
constexpr int LOADING_BAND_TOP = MENU_LOADING_BAND_TOP, LOADING_BAND_BOTTOM = MENU_LOADING_BAND_BOTTOM;  // the bar and the count under it
static struct {
  uint16_t *canvas;
  bool shown;
  uint32_t startMs, drawnMs;
  int expected, seen;  // expected: the files the last scan looked at (how far along this one is; 0: not known)
} loading;

static void loadingStep(int seen, int found) {
  loading.seen = seen;
  const uint32_t ms = millis();
  if (ms - loading.startMs < LOADING_AFTER_MS || (loading.shown && ms - loading.drawnMs < LOADING_EVERY_MS))
    return;
  uint16_t *canvas = loading.canvas;
  uiSetTarget(canvas);
  setBand(loading.shown ? LOADING_BAND_TOP : 0, loading.shown ? LOADING_BAND_BOTTOM : UI_H);  // the title and the line stay
  restorePanel(canvas, "Game selection");
  char text[32];
  snprintf(text, sizeof text, "%d %s found", found, found == 1 ? "game" : "games");
  menuLookLoading("Looking for games on the card", seen, loading.expected, ms - loading.startMs, text);
  if (loading.shown)
    uiPush(canvas, LOADING_BAND_TOP, LOADING_BAND_BOTTOM - LOADING_BAND_TOP);
  else
    pushWithTitle(canvas);
  setBand(0, UI_H);
  loading.shown = true;
  loading.drawnMs = ms;
}

// False: no memory for the list.
static bool listGames(uint32_t *took = nullptr, void (*progress)(int filesSeen, int gamesFound) = nullptr) {
  listedCount = 0;
  if (!list)
    list = (GameList *)heap_caps_malloc(sizeof(GameList), MALLOC_CAP_SPIRAM);
  if (!list)
    return false;
  pixFlashLock();
  const uint32_t t0 = millis();
  listedCount = boardGamesList(list->games, BOARD_GAMES_MAX, progress);
  if (took)
    *took = millis() - t0;
  pixFlashUnlock();
  for (int i = 0; i < listedCount; i++)
    list->group[i] = boardGameView(list->games[i]);  // its card folder, else its family
  previewShown = -2;
  return true;
}

static void forgetGames() {
  free(list);
  list = nullptr;
  listedCount = 0;
  free(previewImage);
  previewImage = nullptr;
}

// The Pix game this app is running (a card without either file lists one "Pix": that is it).
static bool gameIsPlaying(const BoardGame &g) {
  return g.app == BOARD_APP_PIX && (g.version == BOARD_PIX_AS_LEFT || g.version == gameIndex());
}

// A family's row is "playing" when the game being played is in it.
static bool rowIsPlaying(int row) {
  const int16_t r = list->rows[row];
  if (r >= 0)
    return gameIsPlaying(list->games[r]);
  for (int i = 0; i < listedCount; i++) {
    if (boardViewHolds((uint8_t)-r, list->group[i]) && gameIsPlaying(list->games[i]))
      return true;
  }
  return false;
}

// Shows the top level (BOARD_GROUP_NONE) or one family's games; returns the row to select: the playing one, else the first.
static int openView(uint8_t group) {
  list->open = group;
  list->rowCount = boardGamesView(list->group, listedCount, group, list->rows, BOARD_GAMES_MAX);
  for (int i = 0; i < list->rowCount; i++) {
    if (rowIsPlaying(i))
      return i;
  }
  return 0;
}

// The selection sits in the middle row whenever the list is long enough to scroll, so it never ends up against the bottom edge with
// nothing to show that the list goes on (the owner, 24 November).
static int scrollFor(int selected, int) {
  return menuLookScroll(selected, SWITCH_VISIBLE_ROWS, list ? list->rowCount : 0);
}

static const char *listTitle() {
  return list && list->open ? boardViewName(list->open) : "Game selection";  // the name of the row that opens it
}

// The game whose picture a row shows: its own; for a family's or folder's row the one being played in it, else its first.
static int previewGame(int row) {
  const int16_t r = list->rows[row];
  if (r >= 0)
    return r;
  int first = -1;
  for (int i = 0; i < listedCount; i++) {
    if (boardViewHolds((uint8_t)-r, list->group[i])) {
      if (gameIsPlaying(list->games[i]))
        return i;
      if (first < 0)
        first = i;
    }
  }
  return first;
}

static void drawPreview(uint16_t *canvas, int selected) {
  constexpr int S = BOARD_PREVIEW_SIZE;
  const int rowCount = list ? list->rowCount : 0;
  if (!previewImage)
    previewImage = (uint16_t *)heap_caps_malloc(S * S * 2, MALLOC_CAP_SPIRAM);
  const int g = rowCount ? previewGame(selected) : -1;
  if (g != previewShown) {
    previewShown = g;
    previewOk = false;
    if (previewImage && g >= 0 && boardPreviewMaybe(list->games[g])) {
      pixFlashLock();
      previewOk = boardPreviewLoad(list->games[g], previewImage);
      pixFlashUnlock();
    }
  }
  if (previewOk) {
    for (int y = 0; y < S; y++)
      memcpy(canvas + (size_t)(PREVIEW_Y + y) * UI_W + PREVIEW_X, previewImage + (size_t)y * S, S * 2);
  } else {  // never played here yet: an empty frame that says how it gets its picture
    uiStrokeRound(PREVIEW_X, PREVIEW_Y, S, S, MENU_BAR_RADIUS, 2, MENU_TRACK, 16);
    if (rowCount) {
      uiText(UI_FONT_SMALL, PREVIEW_X + 12, PREVIEW_Y + S - 42, "Play for a", MENU_QUIET);  // the owner's words, on two lines: the frame
      uiText(UI_FONT_SMALL, PREVIEW_X + 12, PREVIEW_Y + S - 20, "preview", MENU_QUIET);     // is 104 pixels wide inside, they are 140
    }
  }
  // Nothing under it (the owner, 24 November): the row already says what it is, and the list opens on the game being played.
}

static const char *listTitle();

// What B does on the selected row of the game list: a family or folder opens, a game is played.
static const char *listKeyWord(int selected) {
  return list && list->rowCount && list->rows[selected] < 0 ? "open" : "play";
}

static void drawGameList(uint16_t *canvas, int selected, int scroll, const char *note) {
  restorePanel(canvas, listTitle());
  const int rowCount = list ? list->rowCount : 0;
  menuLookScrollBar(SWITCH_ROW_TOP, SWITCH_VISIBLE_ROWS * SWITCH_ROW_H - 8, SWITCH_VISIBLE_ROWS, rowCount, scroll);
  drawPreview(canvas, selected);
  for (int r = 0; r < SWITCH_VISIBLE_ROWS && scroll + r < rowCount; r++) {
    const int i = scroll + r, top = SWITCH_ROW_TOP + r * SWITCH_ROW_H, baseline = menuLookBaseline(top, MENU_GAME_BAR_H);
    const bool on = i == selected, folder = list->rows[i] < 0;
    char name[24], tag[20], cut[28];  // a family or folder (it has its mark), or a game (boardGamesRowText)
    boardGamesRowText(list->games, listedCount, list->rows[i], list->open, name, sizeof name, tag, sizeof tag);
    if (folder || !strcmp(tag, list->games[list->rows[i]].tag))  // the handheld: the title says it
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
  if (note)
    menuLookHelp(note, nullptr, true);
  menuLookHints(rowCount ? listKeyWord(selected) : nullptr);
}

void menuPrintGames() {  // serial G: the list as "Game selection" would show it
  uint32_t took = 0;
  if (!listGames(&took)) {
    Serial.println("[pix] no memory for the game list");
    return;
  }
  Serial.setTxTimeoutMs(50);  // asked for: every line, where the USB buffer would drop the second half of the list
  Serial.printf("[pix] game list: %d games, read in %u ms\n", listedCount, (unsigned)took);
  for (int i = 0; i < listedCount; i++) {
    const BoardGame &g = list->games[i];
    Serial.printf("[pix]   %2d %-18s %-14s %-11s %-10s %s\n", i + 1, g.full, g.name, gameIsPlaying(g) ? "playing" : g.tag,
                  g.group ? boardGroupName(g.group) : "-", g.path);
  }
  for (int k = 0; k < BOARD_GROUP_COUNT + boardFolderCount(); k++) {  // what is shown: the top level, each family's folder, each card folder
    const uint8_t view = (uint8_t)(k < BOARD_GROUP_COUNT ? k : BOARD_VIEW_FOLDER + 1 + k - BOARD_GROUP_COUNT);
    const int count = boardGamesView(list->group, listedCount, view, list->rows, BOARD_GAMES_MAX);
    if (view && boardGroupSize(list->group, listedCount, view) < 2)
      continue;
    Serial.printf("[pix] %s:\n", view ? boardViewName(view) : "Game selection");
    list->rowCount = count;
    list->open = (uint8_t)view;
    for (int r = 0; r < count; r++) {
      char name[24], tag[20];
      boardGamesRowText(list->games, listedCount, list->rows[r], (uint8_t)view, name, sizeof name, tag, sizeof tag);
      Serial.printf("[pix]     %-18s %s\n", name, rowIsPlaying(r) ? "playing" : tag);
    }
  }
  Serial.setTxTimeoutMs(0);
  forgetGames();
}

// Saves this game and starts the chosen one. Returns only when that could not be done (its app is not on the chip).
static void startGame(const BoardGame &g) {
  if (!boardGamesInstalled(g))
    return;
  Serial.printf("[pix] switching to %s (%s)\n", g.name, g.tag);
  gfx->fillScreen(RGB565_BLACK);
  saveEverything();
  if (!boardGamesStart(g, prefs)) {
    resumeDrop();  // the toy goes on here
    return;
  }
  boardAudioOff();  // the speaker amplifier off before the restart: no pop
  delay(100);
  ESP.restart();
}

// The list, on the menu's canvas. True: the Pix itself was chosen, the menu closes and the game goes on. False: back to the menu.
// Choosing any other game does not return.
static bool runGameList(uint16_t *canvas) {
  static int filesLastScan = 0;
  loading = {canvas, false, millis(), 0, filesLastScan, 0};
  listGames(nullptr, loadingStep);
  filesLastScan = loading.seen;
  Serial.printf("[pix] game list: %d games in %lu ms\n", listedCount, (unsigned long)(millis() - loading.startMs));
  int selected = list ? openView(BOARD_GROUP_NONE) : 0;
  int scroll = scrollFor(selected, 0);
  uiSetTarget(canvas);
  drawGameList(canvas, selected, scroll, nullptr);  // on the menu's kept panel, with the list's title
  pushWithTitle(canvas);
  MenuKeys keys;
  menuKeysBeginWith(&keys, keyBits());  // B is still held from the menu: no edge until it is released and pressed again
  for (;;) {
    serviceSerial(canvas);
    const uint8_t events = menuKeysPollWith(&keys, keyBits());
    const bool move = (events & (MENU_DOWN | MENU_UP)) != 0, choose = (events & MENU_CHOOSE) != 0, back = (events & MENU_BACK) != 0;
    if (!listedCount || (back && !list->open)) {
      forgetGames();
      return false;
    }
    if (back) {  // out of a group: back to where its row is (every game, or the card folder it is in), on that row
      const int16_t groupRow = -(int16_t)list->open;
      selected = openView(boardViewParent(list->open));
      for (int i = 0; i < list->rowCount; i++) {
        if (list->rows[i] == groupRow)
          selected = i;
      }
      scroll = scrollFor(selected, 0);
      drawGameList(canvas, selected, scroll, nullptr);  // a new title on the kept panel
      pushWithTitle(canvas);
    }
    if (move) {
      const char *wordBefore = listKeyWord(selected);
      selected = menuStep(selected, events, list->rowCount);
      scroll = scrollFor(selected, scroll);
      // A move changes nothing below the rows, unless B's word does (a folder opens, a game is played): then the key hints too.
      const int bottom = listKeyWord(selected) == wordBefore ? LIST_MOVE_BOTTOM : CACHE_Y1;
      setBand(CACHE_Y0, bottom);
      drawGameList(canvas, selected, scroll, nullptr);
      setBand(0, UI_H);
      uiPush(canvas, CACHE_Y0, bottom - CACHE_Y0);
    }
    if (choose && list->rows[selected] < 0) {  // a group: its games
      selected = openView((uint8_t)-list->rows[selected]);
      scroll = scrollFor(selected, 0);
      drawGameList(canvas, selected, scroll, nullptr);  // a new title on the kept panel
      pushWithTitle(canvas);
    } else if (choose) {
      const BoardGame &g = list->games[list->rows[selected]];
      if (gameIsPlaying(g)) {
        forgetGames();
        return true;
      }
      startGame(g);  // returns only when its app is missing (the other Pix game: saved, chosen, and a restart into this app)
      uiSetTarget(canvas);
      drawPanel(canvas, listTitle());
      drawGameList(canvas, selected, scroll, g.app == BOARD_APP_SMART ? "The Smart app is not on this board." : "The Tamagotchi app is not on this board.");
      uiPush(canvas, 0, UI_H);
      delay(NOTE_SHOWN_MS);
      drawGameList(canvas, selected, scroll, nullptr);
      uiPush(canvas, CACHE_Y0, CACHE_Y1 - CACHE_Y0);
      menuKeysBeginWith(&keys, keyBits());
    }
    delay(15);
  }
}

// A key that moves the selection or changes a value: only the row left, the row selected and the help text are drawn and pushed.
// When the page scrolls with it, every row moves: all of them.
static void redrawChangedRows(uint16_t *canvas, int before, int selected) {
  if (menuLookScroll(selected, shownRows(), pageRowCount()) != scrollTop) {
    drawRows(canvas, selected);
    uiPush(canvas, CACHE_Y0, CACHE_Y1 - CACHE_Y0);
    return;
  }
  const int bands[3][2] = {
      {ROW_TOP + (before - scrollTop) * rowH(), ROW_TOP + (before - scrollTop + 1) * rowH()},
      {ROW_TOP + (selected - scrollTop) * rowH(), ROW_TOP + (selected - scrollTop + 1) * rowH()},
      {MENU_FOOT_TOP, MENU_KEPT_BOTTOM},  // the help lines and the key hints: B's word goes with the row
  };
  for (int k = 0; k < 3; k++) {
    if (k == 1 && selected == before)
      continue;
    setBand(bands[k][0], bands[k][1]);
    drawRows(canvas, selected);
    uiPush(canvas, bands[k][0], bands[k][1] - bands[k][0]);
  }
  setBand(0, UI_H);
}

void menuRun() {
  screenSetMenuOpen(true);
  delay(60);
  uint16_t *canvas = uiCanvasAlloc();
  panelCache = (uint16_t *)heap_caps_malloc(CACHE_BYTES, MALLOC_CAP_SPIRAM);
  if (!canvas || !panelCache) {
    Serial.println("[pix] no memory for the menu");
    uiCanvasFree(canvas);
    free(panelCache);
    panelCache = nullptr;
    screenSetMenuOpen(false);
    return;
  }
  Serial.println("[pix] menu open");
  uiSetTarget(canvas);
  int selected = 0;
  powerOffArmed = usbArmed = false;
  page = PAGE_MENU;
  // Shows another page; back on the menu, "Settings" is selected.
  auto showPage = [&](int newPage) {
    page = newPage;
    selected = 0;
    for (int i = 0; i < pageRowCount() && newPage == PAGE_MENU; i++) {
      if (PAGE_ROWS[page][i] == ROW_SETTINGS)
        selected = i;
    }
    powerOffArmed = usbArmed = false;
    drawRows(canvas, selected);  // the kept panel has room for the page's title
    pushWithTitle(canvas);
  };
  drawPanel(canvas, PAGE_TITLES[PAGE_MENU]);
  drawRows(canvas, selected);
  uiPush(canvas, 0, UI_H);
  MenuKeys keys;
  menuKeysBeginWith(&keys, keyBits());  // the opening key may still be held: no edge until it is released and pressed again
  for (bool done = false; !done;) {
    serviceSerial(canvas);
    const uint8_t events = menuKeysPollWith(&keys, keyBits());
    const int before = selected;
    bool redraw = false, whole = false;  // whole: something drew over the rows (the card list)
    if (events & (MENU_DOWN | MENU_UP)) {
      selected = menuStep(selected, events, pageRowCount());
      powerOffArmed = usbArmed = false;
      versionMissing = false;
      redraw = true;
    }
    const int row = PAGE_ROWS[page][selected];
    if (events & MENU_CHOOSE) {
      redraw = true;
      if (row == ROW_BACK && page == PAGE_MENU) {  // the menu's own Back: closes it, as holding C does
        break;
      } else if (row == ROW_SETTINGS || row == ROW_BACK) {
        showPage(row == ROW_SETTINGS ? PAGE_SETTINGS : PAGE_MENU);
        redraw = false;
      } else if (row == ROW_GAME) {
        if (runGameList(canvas))  // the Pix itself was chosen: on with the game
          break;
        uiSetTarget(canvas);  // back out of the list: back to this menu, on the kept panel
        drawRows(canvas, selected);
        pushWithTitle(canvas);
        menuKeysBeginWith(&keys, keyBits());  // C is still held from the list: not this menu's "back"
        delay(15);
        continue;
      } else if (row == ROW_VERSION) {
        versionMissing = !switchVersion();  // returns only when the other file is missing
      } else if (row == ROW_CAMERA) {
        cameraNext();
      } else if (row == ROW_BRIGHTNESS) {
        brightness = brightness >= BRIGHTNESS_MAX ? BRIGHTNESS_MIN : brightness + 1;
        gfx->setBrightness((uint8_t)(brightness * BRIGHTNESS_STEP));
        prefs.putUChar(BRIGHTNESS_KEY, (uint8_t)brightness);
      } else if (row == ROW_VOLUME) {
        soundNextVolume();
      } else if (row == ROW_COLOUR) {  // the selection's colour in every app (board_menu_look.h)
        menuLookSetAccent((menuAccentIndex + 1) % MENU_ACCENT_COUNT);
        prefs.putUChar(MENU_ACCENT_KEY, menuAccentIndex);
      } else if (row == ROW_USB) {
        if (!usbArmed) {
          usbArmed = true;  // the first press asks, the second saves and restarts into the Tamagotchi app's USB drive
        } else {
          usbArmed = false;
          loadFilesViaUsb();  // back here only when that app is missing: it wrote so on the panel
          uiSetTarget(canvas);
          drawPanel(canvas, PAGE_TITLES[PAGE_MENU]);
          drawRows(canvas, selected);
          uiPush(canvas, 0, UI_H);
          menuKeysBeginWith(&keys, keyBits());
          redraw = false;
        }
      } else if (!powerOffArmed) {
        powerOffArmed = true;  // the first press asks, the second switches off
      } else {
        powerOff();
      }
    }
    if (events & MENU_BACK) {
      if (page != PAGE_MENU)  // back from the settings page goes to the menu, not out of it
        showPage(PAGE_MENU);
      else
        done = true;
    }
    if (redraw && whole) {
      drawRows(canvas, selected);
      pushWithTitle(canvas);  // the title too: the list that was open had its own
    } else if (redraw) {
      redrawChangedRows(canvas, before, selected);
    }
    delay(15);
  }
  uiCanvasFree(canvas);  // closes at once, C perhaps still held: checkMenuHold waits for it to be let go before it can reopen
  free(panelCache);
  panelCache = nullptr;
  gfx->fillScreen(RGB565_BLACK);
  screenSetMenuOpen(false);  // the renderer draws the picture and both strips anew
  Serial.println("[pix] menu closed");
}
