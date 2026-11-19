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

extern Preferences prefs;  // pix.ino
void clocksSave();         // pix.ino

// The same layout, colours and keys as the Smart app's menu (firmware/smart/src/app/menu.cpp), which follows the Tamagotchi app's. Its
// drawing and key loop are copied rather than shared: they are tied to each app's own rows and screen module, and moving them into
// TamaBoard would have meant changing the two working apps.
constexpr int MENU_X = 30, MENU_Y = 62, MENU_W = 420, MENU_H = 372, MENU_RADIUS = 30;
constexpr int CACHE_Y0 = 120, CACHE_Y1 = 436;  // the rows below the title: redrawn on every key press
constexpr int TITLE_Y = 108, FOOTER_Y = 430, HINT_Y = 388, HINT2_Y = 404;
constexpr int ROW_TOP = 138, ROW_H = 34;
constexpr int BRIGHTNESS_MIN = 1, BRIGHTNESS_MAX = 5, BRIGHTNESS_DEFAULT = 3, BRIGHTNESS_STEP = 51;
constexpr const char *BRIGHTNESS_KEY = "pxbrt";
constexpr uint16_t COLOUR_PANEL = uiRgb(18, 14, 38);
constexpr uint16_t COLOUR_PANEL_EDGE = uiRgb(120, 100, 200);
constexpr uint16_t COLOUR_SELECTION = uiRgb(110, 84, 214);
constexpr uint16_t COLOUR_VALUE = uiRgb(150, 230, 160);
constexpr uint16_t COLOUR_WARNING = uiRgb(255, 150, 150);
constexpr uint16_t COLOUR_TAG = uiRgb(140, 190, 230);
constexpr uint16_t COLOUR_NOTE = uiRgb(255, 140, 150);
// The game list as the Tamagotchi app's: the chosen game's picture on the left, the rows on the right.
constexpr int SWITCH_ROW_TOP = 150, SWITCH_ROW_H = 46, SWITCH_VISIBLE_ROWS = 5, SWITCH_ROW_X = 214, SWITCH_ROW_W = 218;
constexpr int PREVIEW_X = 61, PREVIEW_Y = 150;  // BOARD_PREVIEW_SIZE square
constexpr size_t SHORT_NAME = 12;  // longer names in the small font
constexpr uint32_t NOTE_SHOWN_MS = 1800;

enum Row { ROW_GAME, ROW_VERSION, ROW_CAMERA, ROW_BRIGHTNESS, ROW_VOLUME, ROW_POWER_OFF, ROW_COUNT };
static const char *const LABELS[ROW_COUNT] = {"Game selection", "Pix version", "Camera picture", "Brightness", "Volume", "Power off"};
static bool versionMissing = false;    // "Pix version" was pressed and the other game's file is not on the card

static int brightness = BRIGHTNESS_DEFAULT;
int menuBrightness() {
  return brightness;
}
static bool powerOffArmed = false;      // "Power off" was pressed once: B again does it
static uint16_t *panelCache = nullptr;  // the dimmed picture and the panel are slow to draw: kept, so a key press only redraws the rows

void menuBegin() {
  brightness = prefs.getUChar(BRIGHTNESS_KEY, BRIGHTNESS_DEFAULT);
  if (brightness < BRIGHTNESS_MIN || brightness > BRIGHTNESS_MAX)
    brightness = BRIGHTNESS_DEFAULT;
  gfx->setBrightness((uint8_t)(brightness * BRIGHTNESS_STEP));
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
  uiFillRound(MENU_X, MENU_Y, MENU_W, MENU_H, MENU_RADIUS, COLOUR_PANEL, 14);
  uiStrokeRound(MENU_X, MENU_Y, MENU_W, MENU_H, MENU_RADIUS, 2, COLOUR_PANEL_EDGE, 12);
  uiTextCentered(UI_FONT_HEAD, 240, TITLE_Y, title, UI_WHITE);
  memcpy(panelCache, canvas + (size_t)CACHE_Y0 * UI_W, (size_t)(CACHE_Y1 - CACHE_Y0) * UI_W * 2);
}

static void drawRows(uint16_t *canvas, int selected) {
  memcpy(canvas + (size_t)CACHE_Y0 * UI_W, panelCache, (size_t)(CACHE_Y1 - CACHE_Y0) * UI_W * 2);
  uiTextCentered(UI_FONT_SMALL, 240, 134, "Tamagotchi Pix", UI_DIM);
  for (int i = 0; i < ROW_COUNT; i++) {
    const int top = ROW_TOP + i * ROW_H, baseline = top + 22;
    if (i == selected)
      uiFillRound(48, top, 384, 30, 12, COLOUR_SELECTION, 16);
    char value[32] = "";
    if (i == ROW_GAME)
      snprintf(value, sizeof value, "Pix");
    else if (i == ROW_VERSION)
      snprintf(value, sizeof value, "%s", game().name);
    else if (i == ROW_CAMERA)
      snprintf(value, sizeof value, "%.14s", cameraRandom() ? "random" : *cameraName() ? cameraName() : "none");
    else if (i == ROW_BRIGHTNESS)
      snprintf(value, sizeof value, "%d / 5", brightness);
    else if (i == ROW_VOLUME)
      snprintf(value, sizeof value, "%s", soundVolumeName());
    else if (powerOffArmed)
      snprintf(value, sizeof value, "B to confirm");
    uiText(UI_FONT_BODY, 76, baseline, LABELS[i], UI_WHITE);
    uiTextRight(UI_FONT_BODY, 412, baseline, value, i == ROW_POWER_OFF ? COLOUR_WARNING : COLOUR_VALUE);
  }
  switch (selected) {
    case ROW_GAME:
      uiTextCentered(UI_FONT_SMALL, 240, HINT_Y, "Switch to another Tamagotchi.", UI_DIM);  // the Tamagotchi app's words
      break;
    case ROW_VERSION: {
      const PixGame &other = gameAt((gameIndex() + 1) % gameCount());
      char hint[64];
      if (versionMissing) {
        snprintf(hint, sizeof hint, "%s is not on the card.", other.romPath);
        uiTextCentered(UI_FONT_SMALL, 240, HINT_Y, hint, COLOUR_WARNING);
      } else {
        snprintf(hint, sizeof hint, "B: saves this game and starts %s,", other.name);
        uiTextCentered(UI_FONT_SMALL, 240, HINT_Y, hint, UI_DIM);
        uiTextCentered(UI_FONT_SMALL, 240, HINT2_Y, "a game of its own with its own save.", UI_DIM);
      }
      break;
    }
    case ROW_CAMERA:
      uiTextCentered(UI_FONT_SMALL, 240, HINT_Y, "What the toy's camera sees: a picture from", UI_DIM);
      uiTextCentered(UI_FONT_SMALL, 240, HINT2_Y, cameraCount() ? "the card, a random one, or a flat colour. B: next." : "/pix_camera (empty), or a flat colour. B: next.", UI_DIM);
      break;
    case ROW_BRIGHTNESS:
      uiTextCentered(UI_FONT_SMALL, 240, HINT_Y, "Panel brightness for this game.", UI_DIM);
      break;
    case ROW_VOLUME:
      uiTextCentered(UI_FONT_SMALL, 240, HINT_Y, "How loud this game is.", UI_DIM);
      break;
    default:
      uiTextCentered(UI_FONT_SMALL, 240, HINT_Y, "Saves the game and switches everything off.", UI_DIM);
      uiTextCentered(UI_FONT_SMALL, 240, HINT2_Y, "Press B (the power key) to wake it.", UI_DIM);
  }
  uiTextCentered(UI_FONT_SMALL, 240, FOOTER_Y, "A  next        B  change        C  back", UI_DIM);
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
// The Tamagotchi app's "Switch Tamagotchi" list, shown here over this game the moment "Game selection" is pressed (until 15 November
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

// False: no memory for the list.
static bool listGames(uint32_t *took = nullptr) {
  listedCount = 0;
  if (!list)
    list = (GameList *)heap_caps_malloc(sizeof(GameList), MALLOC_CAP_SPIRAM);
  if (!list)
    return false;
  pixFlashLock();
  const uint32_t t0 = millis();
  listedCount = boardGamesList(list->games, BOARD_GAMES_MAX);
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

static int scrollFor(int selected, int scroll) {
  if (selected < scroll)
    return selected;
  if (selected >= scroll + SWITCH_VISIBLE_ROWS)
    return selected - SWITCH_VISIBLE_ROWS + 1;
  return scroll;
}

static const char *listTitle() {
  return list && list->open ? boardViewName(list->open) : "Switch Tamagotchi";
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
    if (previewImage && g >= 0) {
      pixFlashLock();
      previewOk = boardPreviewLoad(list->games[g], previewImage);
      pixFlashUnlock();
    }
  }
  if (previewOk) {
    for (int y = 0; y < S; y++)
      memcpy(canvas + (size_t)(PREVIEW_Y + y) * UI_W + PREVIEW_X, previewImage + (size_t)y * S, S * 2);
  } else {  // never played here yet
    uiFillRound(PREVIEW_X, PREVIEW_Y, S, S, 12, uiRgb(34, 30, 54), 16);
    uiTextCentered(UI_FONT_SMALL, PREVIEW_X + S / 2, PREVIEW_Y + S / 2 - 4, "Launch to", UI_DIM);
    uiTextCentered(UI_FONT_SMALL, PREVIEW_X + S / 2, PREVIEW_Y + S / 2 + 16, "preview", UI_DIM);
  }
  uiStrokeRound(PREVIEW_X - 3, PREVIEW_Y - 3, S + 6, S + 6, 12, 2, COLOUR_PANEL_EDGE, 12);
  if (!rowCount)
    return;
  const int16_t r = list->rows[selected];
  char what[24] = "";
  if (r < 0)
    snprintf(what, sizeof what, "%d games", boardGroupSize(list->group, listedCount, (uint8_t)-r));
  else
    strlcpy(what, list->games[r].build[0] ? list->games[r].build : list->games[r].tag, sizeof what);
  uiTextCentered(UI_FONT_SMALL, PREVIEW_X + S / 2, PREVIEW_Y + S + 26, what, COLOUR_TAG);
  if (rowIsPlaying(selected))
    uiTextCentered(UI_FONT_SMALL, PREVIEW_X + S / 2, PREVIEW_Y + S + 48, "playing", COLOUR_VALUE);
}

static void drawGameList(uint16_t *canvas, int selected, int scroll, const char *note) {
  memcpy(canvas + (size_t)CACHE_Y0 * UI_W, panelCache, (size_t)(CACHE_Y1 - CACHE_Y0) * UI_W * 2);
  const int rowCount = list ? list->rowCount : 0;
  if (rowCount > SWITCH_VISIBLE_ROWS) {
    char position[16];
    snprintf(position, sizeof position, "%d / %d", selected + 1, rowCount);
    uiTextCentered(UI_FONT_SMALL, 240, 136, position, UI_DIM);
  }
  drawPreview(canvas, selected);
  for (int r = 0; r < SWITCH_VISIBLE_ROWS && scroll + r < rowCount; r++) {
    const int i = scroll + r, top = SWITCH_ROW_TOP + r * SWITCH_ROW_H;
    char name[24], tag[20];  // a family or folder and how many games it holds, or a game (boardGamesRowText)
    boardGamesRowText(list->games, listedCount, list->rows[i], list->open, name, sizeof name, tag, sizeof tag);
    if (list->rows[i] < 0)
      snprintf(tag, sizeof tag, "%d >", boardGroupSize(list->group, listedCount, (uint8_t)-list->rows[i]));
    else if (!strcmp(tag, list->games[list->rows[i]].tag))  // the handheld: said under the picture
      tag[0] = 0;
    if (i == selected)
      uiFillRound(SWITCH_ROW_X, top, SWITCH_ROW_W, 38, 12, COLOUR_SELECTION, 16);
    uiText(strlen(name) + strlen(tag) / 2 > SHORT_NAME ? UI_FONT_SMALL : UI_FONT_BODY, SWITCH_ROW_X + 14, top + 26, name, UI_WHITE);
    uiTextRight(UI_FONT_SMALL, SWITCH_ROW_X + SWITCH_ROW_W - 12, top + 25, tag, COLOUR_TAG);
  }
  if (note)
    uiTextCentered(UI_FONT_BODY, 240, 412, note, COLOUR_NOTE);
  else
    uiTextCentered(UI_FONT_SMALL, 240, 414, list && list->open && !boardViewParent(list->open) ? "A  next        B  choose        C  all games" : "A  next        B  choose        C  back",
                   UI_DIM);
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
    Serial.printf("[pix] %s:\n", view ? boardViewName(view) : "Switch Tamagotchi");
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
  listGames();
  Serial.printf("[pix] game list: %d games\n", listedCount);
  int selected = list ? openView(BOARD_GROUP_NONE) : 0;
  int scroll = scrollFor(selected, 0);
  uiSetTarget(canvas);
  drawPanel(canvas, listTitle());
  drawGameList(canvas, selected, scroll, nullptr);
  uiPush(canvas, 0, UI_H);
  RawKeys previous = inputKeys();  // B is still held from the menu: no edge until it is released and pressed again
  for (;;) {
    const RawKeys keys = inputKeys();
    const bool next = keys.a && !previous.a, choose = keys.b && !previous.b, back = keys.c && !previous.c;
    previous = keys;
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
      drawPanel(canvas, listTitle());
      drawGameList(canvas, selected, scroll, nullptr);
      uiPush(canvas, 0, UI_H);
    }
    if (next) {
      selected = (selected + 1) % list->rowCount;
      scroll = scrollFor(selected, scroll);
      drawGameList(canvas, selected, scroll, nullptr);
      uiPush(canvas, CACHE_Y0, CACHE_Y1 - CACHE_Y0);
    }
    if (choose && list->rows[selected] < 0) {  // a group: its games
      selected = openView((uint8_t)-list->rows[selected]);
      scroll = scrollFor(selected, 0);
      drawPanel(canvas, listTitle());
      drawGameList(canvas, selected, scroll, nullptr);
      uiPush(canvas, 0, UI_H);
    } else if (choose) {
      const BoardGame &g = list->games[list->rows[selected]];
      if (gameIsPlaying(g)) {
        forgetGames();
        return true;
      }
      startGame(g);  // returns only when its app is missing (the other Pix game: saved, chosen, and a restart into this app)
      uiSetTarget(canvas);
      drawPanel(canvas, listTitle());
      drawGameList(canvas, selected, scroll, g.app == BOARD_APP_SMART ? "Smart app not installed" : "Tamagotchi app not installed");
      uiPush(canvas, 0, UI_H);
      delay(NOTE_SHOWN_MS);
      drawGameList(canvas, selected, scroll, nullptr);
      uiPush(canvas, CACHE_Y0, CACHE_Y1 - CACHE_Y0);
      previous = inputKeys();
    }
    delay(15);
  }
}

void menuRun() {
  screenSetMenuOpen(true);
  delay(60);
  uint16_t *canvas = uiCanvasAlloc();
  panelCache = (uint16_t *)heap_caps_malloc((size_t)(CACHE_Y1 - CACHE_Y0) * UI_W * 2, MALLOC_CAP_SPIRAM);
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
  powerOffArmed = false;
  drawPanel(canvas, "Menu");
  drawRows(canvas, selected);
  uiPush(canvas, 0, UI_H);
  RawKeys previous = inputKeys();  // the opening key may still be held: no edge until it is released and pressed again
  for (bool done = false; !done;) {
    const RawKeys keys = inputKeys();
    bool redraw = false;
    if (keys.a && !previous.a) {
      selected = (selected + 1) % ROW_COUNT;
      powerOffArmed = false;
      versionMissing = false;
      redraw = true;
    }
    if (keys.b && !previous.b) {
      redraw = true;
      if (selected == ROW_GAME) {
        if (runGameList(canvas))  // the Pix itself was chosen: on with the game
          break;
        uiSetTarget(canvas);  // C: back to this menu
        drawPanel(canvas, "Menu");
        drawRows(canvas, selected);
        uiPush(canvas, 0, UI_H);
        previous = inputKeys();  // C is still held from the list: not this menu's "back"
        delay(15);
        continue;
      } else if (selected == ROW_VERSION) {
        versionMissing = !switchVersion();  // returns only when the other file is missing
      } else if (selected == ROW_CAMERA) {
        cameraNext();
      } else if (selected == ROW_BRIGHTNESS) {
        brightness = brightness >= BRIGHTNESS_MAX ? BRIGHTNESS_MIN : brightness + 1;
        gfx->setBrightness((uint8_t)(brightness * BRIGHTNESS_STEP));
        prefs.putUChar(BRIGHTNESS_KEY, (uint8_t)brightness);
      } else if (selected == ROW_VOLUME) {
        soundNextVolume();
      } else if (!powerOffArmed) {
        powerOffArmed = true;  // the first press asks, the second switches off
      } else {
        powerOff();
      }
    }
    if (keys.c && !previous.c)
      done = true;
    previous = keys;
    if (redraw) {
      drawRows(canvas, selected);
      uiPush(canvas, CACHE_Y0, CACHE_Y1 - CACHE_Y0);
    }
    delay(15);
  }
  while (inputKeys().c)
    delay(10);
  uiCanvasFree(canvas);
  free(panelCache);
  panelCache = nullptr;
  gfx->fillScreen(RGB565_BLACK);
  screenSetMenuOpen(false);  // the renderer draws the picture and both strips anew
  Serial.println("[pix] menu closed");
}
