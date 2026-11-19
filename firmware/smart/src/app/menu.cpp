#include "menu.h"

#include <Preferences.h>
#include <TamaBoard.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>

#include "../core/smart_if.h"
#include "cardslot.h"
#include "console.h"
#include "input.h"
#include "resume.h"
#include "romcache.h"
#include "screen.h"
#include "sound.h"
#include "ui.h"

extern Preferences prefs;  // smart.ino
void clocksSave();         // smart.ino

// The same layout, colours and keys as the Tamagotchi app's menu (firmware/tama/src/app/menus.cpp).
constexpr int MENU_X = 30, MENU_Y = 62, MENU_W = 420, MENU_H = 372, MENU_RADIUS = 30;
constexpr int CACHE_Y0 = 120, CACHE_Y1 = 436;  // the rows below the title: redrawn on every key press
constexpr int TITLE_Y = 108, FOOTER_Y = 430, HINT_Y = 388, HINT2_Y = 404;
constexpr int ROW_TOP = 138, ROW_H = 34;
constexpr int PICTURE_SIZE = 128, PICTURE_SCALE = 3, PICTURE_X0 = 48, PICTURE_Y0 = 48;
constexpr int BRIGHTNESS_MIN = 1, BRIGHTNESS_MAX = 5, BRIGHTNESS_DEFAULT = 3, BRIGHTNESS_STEP = 51;
constexpr const char *BRIGHTNESS_KEY = "smbrt";
constexpr const char *FAST_KEY = "smfast";
constexpr double TOY_STEPS_PER_SECOND = 34.6, FAST_STEPS_PER_SECOND = 60.0;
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
constexpr uint8_t IMAGE_MAGIC = 0xE9;

enum Row { ROW_GAME, ROW_CARD, ROW_SPEED, ROW_BRIGHTNESS, ROW_VOLUME, ROW_POWER_OFF, ROW_COUNT };
static const char *const LABELS[ROW_COUNT] = {"Game selection", "TamaSma Card", "Speed", "Brightness", "Volume", "Power off"};
constexpr int CARD_LIST_ROWS = 6;        // cards shown at once in the card list

static int brightness = BRIGHTNESS_DEFAULT;
static bool fast = false;  // the game takes 60 steps a second instead of the toy's 34.6
static bool powerOffArmed = false;  // "Power off" was pressed once: B again does it
constexpr size_t CARD_NOTE_BYTES = 48;
static char *cardNote = nullptr;  // why the last card could not be put in, shown under the rows; in PSRAM while the menu is open
static uint16_t *panelCache = nullptr;  // the dimmed game and the panel are slow to draw: kept, so a key press only redraws the rows

void menuBegin() {
  brightness = prefs.getUChar(BRIGHTNESS_KEY, BRIGHTNESS_DEFAULT);
  if (brightness < BRIGHTNESS_MIN || brightness > BRIGHTNESS_MAX)
    brightness = BRIGHTNESS_DEFAULT;
  gfx->setBrightness((uint8_t)(brightness * BRIGHTNESS_STEP));
  fast = prefs.getBool(FAST_KEY, false);
  sm_set_frame_hz(fast ? FAST_STEPS_PER_SECOND : TOY_STEPS_PER_SECOND);
}

static void drawPanel(uint16_t *canvas, const char *title = "Menu") {
  memset(canvas, 0, (size_t)UI_W * UI_H * 2);
  const uint16_t *picture = screenPicture();
  for (int y = 0; y < PICTURE_SIZE; y++) {
    for (int x = 0; x < PICTURE_SIZE; x++) {
      const uint16_t c = uiBlend(picture[y * PICTURE_SIZE + x], 0, 10);
      uint16_t *d = canvas + (size_t)(PICTURE_Y0 + y * PICTURE_SCALE) * UI_W + PICTURE_X0 + x * PICTURE_SCALE;
      for (int dy = 0; dy < PICTURE_SCALE; dy++) {
        for (int dx = 0; dx < PICTURE_SCALE; dx++)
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
  uiTextCentered(UI_FONT_SMALL, 240, 134, "Tamagotchi Smart", UI_DIM);
  for (int i = 0; i < ROW_COUNT; i++) {
    const int top = ROW_TOP + i * ROW_H, baseline = top + 22;
    if (i == selected)
      uiFillRound(48, top, 384, 30, 12, COLOUR_SELECTION, 16);
    char value[32] = "";
    if (i == ROW_GAME)
      snprintf(value, sizeof value, "Smart");
    else if (i == ROW_CARD)
      value[0] = 0;  // nothing beside it: a card's name ran into the label (the card list marks the one that is in)
    else if (i == ROW_SPEED)
      snprintf(value, sizeof value, "%s", fast ? "Fast" : "Toy");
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
    case ROW_CARD:
      if (cardNote[0]) {
        uiTextCentered(UI_FONT_SMALL, 240, HINT_Y, cardNote, COLOUR_WARNING);
      } else if (*cardSlotName()) {
        uiTextCentered(UI_FONT_SMALL, 240, HINT_Y, "The card is in. In the game: Connect,", UI_DIM);
        uiTextCentered(UI_FONT_SMALL, 240, HINT2_Y, "TamaSma Card, Download. B: another card.", UI_DIM);
      } else {
        uiTextCentered(UI_FONT_SMALL, 240, HINT_Y, "Puts a card from /dlc_smart on the microSD", UI_DIM);
        uiTextCentered(UI_FONT_SMALL, 240, HINT2_Y, "card into the game, to download from.", UI_DIM);
      }
      break;
    case ROW_SPEED:
      uiTextCentered(UI_FONT_SMALL, 240, HINT_Y, fast ? "Quicker animations and taps; the pet's" : "As fast as the real toy. Fast: quicker", UI_DIM);
      uiTextCentered(UI_FONT_SMALL, 240, HINT2_Y, fast ? "needs and the clock keep real time." : "animations and taps, same pet timing.", UI_DIM);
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

// Testing: serial 'U' inside the menu sends "[ui]#" + the 480 x 480 RGB565 canvas.
static void dumpCanvas(const uint16_t *canvas) {
  Serial.print("[ui]#");
  const uint8_t *q = (const uint8_t *)canvas;
  for (size_t o = 0; o < (size_t)UI_W * UI_H * 2; o += 64) {
    while (Serial.availableForWrite() < 64)
      delay(1);
    Serial.write(q + o, 64);
  }
}

// The cards on the microSD card, and "No card" first: A next, B selects: that card goes into the game's slot (or it is emptied), C back.
// Draws on the menu's canvas, in the rows' area.
static void drawCardList(uint16_t *canvas, char (*names)[CARD_SLOT_NAME_BYTES], int count, int selected, int scroll) {
  memcpy(canvas + (size_t)CACHE_Y0 * UI_W, panelCache, (size_t)(CACHE_Y1 - CACHE_Y0) * UI_W * 2);
  char head[40];
  if (count)
    snprintf(head, sizeof head, "TamaSma Card   %d / %d", selected + 1, count + 1);
  else
    snprintf(head, sizeof head, "TamaSma Card");
  uiTextCentered(UI_FONT_SMALL, 240, 134, head, UI_DIM);
  for (int r = 0; r < CARD_LIST_ROWS && scroll + r <= count; r++) {
    const int i = scroll + r, top = ROW_TOP + r * ROW_H, baseline = top + 22;
    const char *name = i ? names[i - 1] : "No card";
    const bool inSlot = i ? !strcmp(cardSlotName(), name) : !*cardSlotName();
    if (i == selected)
      uiFillRound(48, top, 384, 30, 12, COLOUR_SELECTION, 16);
    uiText(UI_FONT_BODY, 76, baseline, name, UI_WHITE);
    if (inSlot)
      uiTextRight(UI_FONT_SMALL, 412, baseline, i ? "in" : "empty", COLOUR_VALUE);
  }
  if (!count) {
    uiTextCentered(UI_FONT_SMALL, 240, HINT_Y, "No cards in /dlc_smart on the microSD card:", UI_DIM);
    uiTextCentered(UI_FONT_SMALL, 240, HINT2_Y, "tools/smart_cards.py copies them there.", UI_DIM);
  }
  uiTextCentered(UI_FONT_SMALL, 240, FOOTER_Y, "A  next        B  select        C  back", UI_DIM);
}

static void runCardList(uint16_t *canvas) {
  char (*names)[CARD_SLOT_NAME_BYTES] =
      (char (*)[CARD_SLOT_NAME_BYTES])heap_caps_malloc((size_t)CARD_SLOT_MAX_FILES * CARD_SLOT_NAME_BYTES, MALLOC_CAP_SPIRAM);
  if (!names) {
    snprintf(cardNote, CARD_NOTE_BYTES, "No memory for the list.");
    return;
  }
  const int count = cardSlotScan(names, CARD_SLOT_MAX_FILES);
  int selected = 0, scroll = 0;
  for (int i = 0; i < count; i++) {
    if (!strcmp(cardSlotName(), names[i]))
      selected = i + 1;
  }
  if (selected >= CARD_LIST_ROWS)
    scroll = selected - CARD_LIST_ROWS + 1;
  drawCardList(canvas, names, count, selected, scroll);
  uiPush(canvas, CACHE_Y0, CACHE_Y1 - CACHE_Y0);
  RawKeys previous = inputKeys();
  previous.b = true;  // the B that opened the list
  for (bool done = false; !done;) {
    while (Serial.available()) {
      if (Serial.peek() == 'U') {
        Serial.readStringUntil('\n');
        dumpCanvas(canvas);
      } else {
        consoleHandleLine(true);
      }
    }
    const RawKeys keys = inputKeys();
    if (keys.a && !previous.a) {
      selected = (selected + 1) % (count + 1);
      scroll = selected < scroll ? selected : selected >= scroll + CARD_LIST_ROWS ? selected - CARD_LIST_ROWS + 1 : scroll;
      drawCardList(canvas, names, count, selected, scroll);
      uiPush(canvas, CACHE_Y0, CACHE_Y1 - CACHE_Y0);
    }
    if (keys.b && !previous.b) {
      if (selected)
        cardSlotInsert(names[selected - 1], cardNote, CARD_NOTE_BYTES);
      else
        cardSlotRemove();
      done = true;
    }
    if (keys.c && !previous.c)
      done = true;
    previous = keys;
    delay(15);
  }
  while (inputKeys().c)  // this C closes the list, not the menu
    delay(10);
  free(names);
}

[[noreturn]] static void powerOff() {
  Serial.println("[smart] power off");
  boardAudioOff();
  gfx->fillScreen(RGB565_BLACK);
  if (!resumeSave())  // B wakes it where it was
    romCacheSaveAll();
  clocksSave();
  gfx->setBrightness(0);
  pmuSoftOff();  // B wakes it
  for (;;)
    delay(1000);
}

void switchToTamagotchiApp() {
  Serial.println("[smart] switching to the Tamagotchi app");
  const bool menuWasOpen = screenMenuOpen();
  screenSetMenuOpen(true);  // the renderer task stops drawing: two tasks must not use the display bus at once
  delay(80);
  gfx->fillScreen(RGB565_BLACK);  // black while it saves, as when the Tamagotchi app switches games
  if (!resumeSave())  // coming back, the Smart goes on where it was
    romCacheSaveAll();
  clocksSave();
  prefs.putBool("pickgame", true);  // the Tamagotchi app opens its game list first (the same "tama" namespace)
  prefs.putBool("fromsmart", true);  // ... with the Smart marked as the game being played
  const esp_partition_t *app = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
  uint8_t first = 0;
  if (!app || esp_partition_read(app, 0, &first, 1) != ESP_OK || first != IMAGE_MAGIC ||
      esp_ota_set_boot_partition(app) != ESP_OK) {
    Serial.println("[smart] the Tamagotchi app is not installed");
    resumeDrop();  // the game goes on here: the state just saved would soon be out of date
    prefs.putBool("pickgame", false);
    prefs.putBool("fromsmart", false);
    gfx->setTextSize(3);
    gfx->setTextColor(0xFFFF);
    gfx->fillScreen(RGB565_BLACK);
    gfx->setCursor(30, 220);
    gfx->print("Tamagotchi app missing");
    delay(2500);
    gfx->fillScreen(RGB565_BLACK);
    if (!menuWasOpen)
      screenSetMenuOpen(false);
    return;
  }
  boardAudioOff();  // the speaker amplifier off before the restart: no pop
  delay(100);
  ESP.restart();
}

// ---- game selection ----------------------------------------------------------------------------------------------------------------
// The Tamagotchi app's "Switch Tamagotchi" list, shown here over this game the moment "Game selection" is pressed (until 15 November
// this app saved and restarted into the Tamagotchi app to show it: seconds of black panel, where that app's own list is instant;
// the owner asked for the same feel in every emulator). The games come from TamaBoard's boardGamesList, the layout, colours and
// keys from the Tamagotchi app's menus.cpp; the Pix app has the same. Nothing is saved or restarted until another game is chosen;
// then it is as in the Tamagotchi app: a black panel while this game is saved, a restart, and the chosen game's own start.
// The list as boardGamesList gives it and as it is shown: a family with two or more games is one row, opened like a folder
// (boardGamesView). All of it in PSRAM while the list is open: this app's internal RAM has no 1.4 KB to spare (the linker said so).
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

static void listGames() {
  listedCount = 0;
  if (!list)
    list = (GameList *)heap_caps_malloc(sizeof(GameList), MALLOC_CAP_SPIRAM);
  if (!list)
    return;
  const bool card = romCacheOnCard();  // the card is mounted only while the game runs from it; without it, the games on the chip
  if (card)
    romCacheLock();
  listedCount = boardGamesList(list->games, BOARD_GAMES_MAX);
  if (card)
    romCacheUnlock();
  for (int i = 0; i < listedCount; i++)
    list->group[i] = boardGameView(list->games[i]);  // its card folder, else its family
  previewShown = -2;
}

static void forgetGames() {
  free(list);
  list = nullptr;
  listedCount = 0;
  free(previewImage);
  previewImage = nullptr;
}

static bool rowIsPlaying(int row) {
  const int16_t r = list->rows[row];
  if (r >= 0)
    return list->games[r].app == BOARD_APP_SMART;
  return false;  // the Smart is a family of one: never behind a folder's row
}

// Shows every game (BOARD_GROUP_NONE) or one group's; returns the row to select: the Smart's, else the first.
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

// The game whose picture a row shows: its own; for a family's or folder's row the Smart if it is in it, else its first.
static int previewGame(int row) {
  const int16_t r = list->rows[row];
  if (r >= 0)
    return r;
  int first = -1;
  for (int i = 0; i < listedCount; i++) {
    if (boardViewHolds((uint8_t)-r, list->group[i])) {
      if (list->games[i].app == BOARD_APP_SMART)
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
    if (previewImage && g >= 0 && romCacheOnCard()) {  // the pictures are on the card: mounted while the Smart plays from it
      romCacheLock();
      previewOk = boardPreviewLoad(list->games[g], previewImage);
      romCacheUnlock();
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

static const char *listTitle() {
  return list && list->open ? boardViewName(list->open) : "Switch Tamagotchi";
}

// Saves this game and starts the chosen one. Returns only when that could not be done (its app is not on the chip).
static void startGame(const BoardGame &g) {
  if (!boardGamesInstalled(g))
    return;
  Serial.printf("[smart] switching to %s (%s)\n", g.name, g.tag);
  if (romCacheOnCard() && previewImage) {  // the Smart's picture in the game list: as it was left
    screenCapturePicture(previewImage);
    romCacheLock();
    boardPreviewSave("/smart.bin", previewImage, BOARD_PREVIEW_SIZE, BOARD_PREVIEW_SIZE);
    romCacheUnlock();
  }
  gfx->fillScreen(RGB565_BLACK);  // black while it saves, as when the Tamagotchi app switches games
  if (!resumeSave())              // coming back, the Smart goes on where it was
    romCacheSaveAll();
  clocksSave();
  if (!boardGamesStart(g, prefs)) {
    resumeDrop();  // the game goes on here: the state just saved would soon be out of date
    return;
  }
  boardAudioOff();  // the speaker amplifier off before the restart: no pop
  delay(100);
  ESP.restart();
}

// The list, on the menu's canvas. True: the Smart itself was chosen, the menu closes and the game goes on. False: back to the menu.
// Choosing any other game does not return.
static bool runGameList(uint16_t *canvas) {
  listGames();
  Serial.printf("[smart] game list: %d games\n", listedCount);
  int selected = list ? openView(BOARD_GROUP_NONE) : 0;
  int scroll = scrollFor(selected, 0);
  uiSetTarget(canvas);
  drawPanel(canvas, listTitle());
  drawGameList(canvas, selected, scroll, nullptr);
  uiPush(canvas, 0, UI_H);
  RawKeys previous = inputKeys();
  previous.b = true;  // the B that opened the list
  for (;;) {
    while (Serial.available()) {
      if (Serial.peek() == 'U') {
        Serial.readStringUntil('\n');
        dumpCanvas(canvas);
      } else {
        consoleHandleLine(true);
      }
    }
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
      if (g.app == BOARD_APP_SMART) {
        forgetGames();
        return true;
      }
      startGame(g);  // returns only when its app is missing
      uiSetTarget(canvas);
      drawPanel(canvas, listTitle());
      drawGameList(canvas, selected, scroll, g.app == BOARD_APP_PIX ? "Pix app not installed" : "Tamagotchi app not installed");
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
  cardNote = (char *)heap_caps_calloc(1, CARD_NOTE_BYTES, MALLOC_CAP_SPIRAM);
  if (!canvas || !panelCache || !cardNote) {
    Serial.println("[smart] no memory for the menu");
    uiCanvasFree(canvas);
    free(panelCache);
    free(cardNote);
    cardNote = nullptr;
    panelCache = nullptr;
    screenSetMenuOpen(false);
    return;
  }
  Serial.println("[smart] menu open");
  uiSetTarget(canvas);
  int selected = 0;
  powerOffArmed = false;
  drawPanel(canvas);
  drawRows(canvas, selected);
  uiPush(canvas, 0, UI_H);
  RawKeys previous = inputKeys();  // the opening key may still be held: no edge until it is released and pressed again
  for (bool done = false; !done;) {
    while (Serial.available()) {
      if (Serial.peek() == 'U') {
        Serial.readStringUntil('\n');
        dumpCanvas(canvas);
      } else {
        consoleHandleLine(true);
      }
    }
    const RawKeys keys = inputKeys();
    bool redraw = false;
    if (keys.a && !previous.a) {
      selected = (selected + 1) % ROW_COUNT;
      powerOffArmed = false;
      cardNote[0] = 0;
      redraw = true;
    }
    if (keys.b && !previous.b) {
      redraw = true;
      if (selected == ROW_GAME) {
        if (runGameList(canvas))  // the Smart itself was chosen: on with the game
          break;
        uiSetTarget(canvas);  // C: back to this menu
        drawPanel(canvas);
        drawRows(canvas, selected);
        uiPush(canvas, 0, UI_H);
        previous = inputKeys();  // C is still held from the list: not this menu's "back"
        delay(15);
        continue;
      } else if (selected == ROW_CARD) {
        cardNote[0] = 0;
        runCardList(canvas);
      } else if (selected == ROW_SPEED) {
        fast = !fast;
        sm_set_frame_hz(fast ? FAST_STEPS_PER_SECOND : TOY_STEPS_PER_SECOND);
        prefs.putBool(FAST_KEY, fast);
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
  free(cardNote);
  cardNote = nullptr;
  panelCache = nullptr;
  gfx->fillScreen(RGB565_BLACK);
  screenSetMenuOpen(false);
  Serial.println("[smart] menu closed");
}
