#include "setup_wizard.h"

#include <TamaBoard.h>

#include "app.h"
#include "boardtime.h"
#include "buttons.h"
#include "calibration.h"
#include "display.h"
#include "menus.h"
#include "ui.h"
#include <board_menu_look.h>

constexpr uint32_t SERIAL_KEY_MS = 150;
static bool firstRun = false;  // the first-run setup, not a Settings row: the screens say where to change it later

// "Which way up is the screen?" on the menus' sheet (board_menu_look.h): A turns the screen around, B keeps it (the owner, 30 November:
// no arrow, A flips and B confirms, and "this can be changed later in Settings"). C flips too: turning the screen around swaps the
// outer keys (buttons.cpp), so the key just pressed is the other one now and pressing it again turns it back.
static void drawDirectionScreen(uint16_t *canvas) {
  UiDrawScope again([](uint16_t *c) { drawDirectionScreen(c); });  // (its own push at the end is left out then: ui.h)
  uiSetTarget(canvas);
  if (firstRun && uiClipBottom() > uiClipTop())  // nothing behind the sheet yet: black around it
    memset(canvas + (size_t)uiClipTop() * UI_W, 0, (size_t)(uiClipBottom() - uiClipTop()) * UI_W * 2);
  menuLookSheet();
  menuLookTitle("Screen direction");
  menuLookEmpty("Is this the right way up?", nullptr);
  if (firstRun)
    menuLookHelp("This can be changed later in Settings.");
  uiTextCentered(UI_FONT_SMALL, MENU_KEY_A_X, MENU_HINT_Y, "flip", MENU_QUIET);
  uiTextCentered(UI_FONT_SMALL, MENU_KEY_B_X, MENU_HINT_Y, MENU_CHOOSE_WORD, MENU_QUIET);
  if (firstRun)
    uiTextCentered(UI_FONT_SMALL, MENU_KEY_C_X, MENU_HINT_Y, "flip", MENU_QUIET);
  else  // the Settings row: C held goes back with its filling box, as in every menu (the owner, 30 November)
    menuLookCKey("flip", "hold: back", MENU_FAINT);
  uiPush(canvas, 0, UI_H);
}

static void flipDirection(uint16_t *canvas) {
  boardSaveRotation(!boardRotationFlipped());
  displayApplyRotation();
  buttonsReloadRotation();
  Serial.printf("[setup] screen direction: %s\n", boardRotationFlipped() ? "turned around" : "default");
  gfx->fillScreen(RGB565_BLACK);
  drawDirectionScreen(canvas);
}

static void chooseDirection(uint16_t *canvas) {
  Serial.printf("[setup] screen direction now: MADCTL %02x\n", boardMadctl());
  drawDirectionScreen(canvas);
  if (!firstRun) {
    // From Settings the keys are the menus' (board_menu.h): A flips, a short press of C flips when it is let go, C held goes back
    // (the direction stays as it is shown). After a flip the outer keys have changed places: the keys start afresh, so the key
    // still down is neither a new press nor a hold.
    MenuKeys keys;
    menuKeysBegin(&keys);
    for (;;) {
      menuServiceSerial(canvas);
      const uint8_t events = menuKeysPoll(&keys);
      if (events & MENU_BACK)
        return;
      if (events & MENU_CHOOSE) {
        boardSaveRotation(boardRotationFlipped());  // accepted: keep this direction from now on, whatever the default becomes
        return;
      }
      if (events & (MENU_DOWN | MENU_UP)) {
        menuHoldReset();  // a short C press may have shown its box part full: the new screen is drawn without it
        flipDirection(canvas);
        menuKeysBegin(&keys);  // after the flip: the keys have changed places
      }
      delay(10);
    }
  }
  uint8_t previous = buttonsNow();
  for (;;) {
    while (Serial.available()) {  // serial test input: a / b / c press that key
      const int ch = Serial.read();
      if (ch == 'a' || ch == 'b' || ch == 'c')
        buttonsInject(ch == 'a' ? KEY_A : ch == 'b' ? KEY_B : KEY_C, SERIAL_KEY_MS);
      if (ch == 'U')
        uiDumpCanvas(canvas);
    }
    const uint8_t keys = buttonsNow(), pressed = keys & (uint8_t)~previous;
    previous = keys;
    if (pressed & (KEY_A | KEY_C)) {
      flipDirection(canvas);
      previous = buttonsNow();  // the outer keys are the other way round now: the key still held is not a new press
    }
    if (pressed & KEY_B) {
      boardSaveRotation(boardRotationFlipped());  // accepted: keep this direction from now on, whatever the default becomes
      return;
    }
    delay(10);
  }
}

// "Menu colour": the eight colours (board_menu.h, the list Settings -> Menu colour steps through) as swatches in two rows of four (the
// owner, 2 December), the one in use ringed, and a selection bar in it with its name. A: the next colour, B keeps it.
constexpr int SWATCH_D = 36, SWATCH_COLUMNS = 4, SWATCH_STEP = (MENU_RIGHT - MENU_LEFT) / SWATCH_COLUMNS, SWATCH_Y = 116,
              SWATCH_ROW = 52, SAMPLE_TOP = 232;
void setupColourDraw() {
  for (int i = 0; i < MENU_ACCENT_COUNT; i++) {
    const int cx = MENU_LEFT + SWATCH_STEP * (i % SWATCH_COLUMNS) + SWATCH_STEP / 2, y = SWATCH_Y + SWATCH_ROW * (i / SWATCH_COLUMNS);
    uiFillRound(cx - SWATCH_D / 2, y, SWATCH_D, SWATCH_D, SWATCH_D / 2, MENU_ACCENTS[i].colour);
    if (i == menuAccentIndex)
      uiStrokeRound(cx - SWATCH_D / 2 - 5, y - 5, SWATCH_D + 10, SWATCH_D + 10, SWATCH_D / 2 + 5, 2, MENU_TEXT);
  }
  menuLookRow(SAMPLE_TOP, MENU_LIST_ROW_H, true, menuLookAccentName());
}

void setupColourStep() {
  menuLookSetAccent((menuAccentIndex + 1) % MENU_ACCENT_COUNT);
  prefs.putUChar(MENU_ACCENT_KEY, menuAccentIndex);  // where Settings -> Menu colour keeps it: one choice for every app
  Serial.printf("[setup] menu colour: %s\n", menuLookAccentName());
}

static void drawColourScreen(uint16_t *canvas) {
  UiDrawScope again([](uint16_t *c) { drawColourScreen(c); });
  uiSetTarget(canvas);
  if (firstRun && uiClipBottom() > uiClipTop())
    memset(canvas + (size_t)uiClipTop() * UI_W, 0, (size_t)(uiClipBottom() - uiClipTop()) * UI_W * 2);
  menuLookSheet();
  menuLookTitle("Menu colour");
  setupColourDraw();
  if (firstRun)
    menuLookHelp("This can be changed later in Settings.");
  uiTextCentered(UI_FONT_SMALL, MENU_KEY_A_X, MENU_HINT_Y, "change", MENU_QUIET);  // as on the tutorial's colour page
  uiTextCentered(UI_FONT_SMALL, MENU_KEY_B_X, MENU_HINT_Y, MENU_CHOOSE_WORD, MENU_QUIET);
  uiPush(canvas, 0, UI_H);
}

static void chooseColour(uint16_t *canvas) {
  drawColourScreen(canvas);
  uint8_t previous = buttonsNow();
  for (;;) {
    while (Serial.available()) {  // serial test input, as on the direction screen
      const int ch = Serial.read();
      if (ch == 'a' || ch == 'b' || ch == 'c')
        buttonsInject(ch == 'a' ? KEY_A : ch == 'b' ? KEY_B : KEY_C, SERIAL_KEY_MS);
      if (ch == 'U')
        uiDumpCanvas(canvas);
    }
    const uint8_t keys = buttonsNow(), pressed = keys & (uint8_t)~previous;
    previous = keys;
    if (pressed & KEY_A) {
      menuLookSetAccent((menuAccentIndex + 1) % MENU_ACCENT_COUNT);
      drawColourScreen(canvas);
    }
    if (pressed & KEY_B) {
      prefs.putUChar(MENU_ACCENT_KEY, menuAccentIndex);  // where Settings -> Menu colour keeps it: one choice for every app
      Serial.printf("[setup] menu colour: %s\n", menuLookAccentName());
      return;
    }
    delay(10);
  }
}

// "Japanese detected": the first time a Japanese game that has its words in English (e0c6_text.h) starts, the
// board asks which to show (the owner, 1 December). English is the first row and the one selected. A moves down, C up, B picks.
static int englishChoice = 0;  // 0 English, 1 Japanese
static void drawEnglishQuestion(uint16_t *canvas) {
  UiDrawScope again([](uint16_t *c) { drawEnglishQuestion(c); });
  uiSetTarget(canvas);
  if (uiClipBottom() > uiClipTop())  // nothing behind the sheet: black around it
    memset(canvas + (size_t)uiClipTop() * UI_W, 0, (size_t)(uiClipBottom() - uiClipTop()) * UI_W * 2);
  menuLookSheet();
  menuLookTitle("Japanese detected");
  menuLookEmpty("Patch it to English?", nullptr);
  constexpr int ROWS_TOP = 232;
  menuLookRow(ROWS_TOP, MENU_LIST_ROW_H, englishChoice == 0, "English");
  menuLookRow(ROWS_TOP + MENU_LIST_ROW_H, MENU_LIST_ROW_H, englishChoice == 1, "Japanese");
  menuLookHelp("This can be changed later in Settings.");
  uiTextCentered(UI_FONT_SMALL, MENU_KEY_A_X, MENU_HINT_Y, "down", MENU_QUIET);
  uiTextCentered(UI_FONT_SMALL, MENU_KEY_B_X, MENU_HINT_Y, MENU_CHOOSE_WORD, MENU_QUIET);
  uiTextCentered(UI_FONT_SMALL, MENU_KEY_C_X, MENU_HINT_Y, "up", MENU_QUIET);
  uiPush(canvas, 0, UI_H);
}

// Left alone for a minute (the board's screen timer) it goes away unanswered, so a board switched to the game in a bag does not keep
// its screen lit: the game runs in English and asks again on its next start. The same when there is no memory to draw it.
constexpr uint32_t ENGLISH_QUESTION_MS = 60000;
EnglishAnswer setupAskEnglish() {
  uint16_t *canvas = uiCanvasAlloc();
  if (!canvas) {
    Serial.println("[setup] Japanese game: no memory for the question, asked next start");
    return ENGLISH_NOT_ANSWERED;
  }
  englishChoice = 0;
  drawEnglishQuestion(canvas);
  MenuKeys keys;
  menuKeysBegin(&keys);
  uint32_t lastKeyMs = millis();
  bool answered = false;
  while (millis() - lastKeyMs < ENGLISH_QUESTION_MS) {
    menuServiceSerial(canvas);
    const uint8_t events = menuKeysPoll(&keys);
    if (events)
      lastKeyMs = millis();
    if (events & MENU_CHOOSE) {
      answered = true;
      break;
    }
    if (events & (MENU_DOWN | MENU_UP)) {
      englishChoice = 1 - englishChoice;  // two rows: either key goes to the other one
      drawEnglishQuestion(canvas);
    }
    delay(10);
  }
  uiCanvasFree(canvas);
  if (!answered) {
    Serial.println("[setup] Japanese game: not answered in a minute, English for now, asked next start");
    return ENGLISH_NOT_ANSWERED;
  }
  Serial.printf("[setup] Japanese game: %s\n", englishChoice == 0 ? "English" : "Japanese");
  return englishChoice == 0 ? ENGLISH_YES : ENGLISH_NO;
}

void setupDirectionRun(uint16_t *canvas) {
  firstRun = false;
  Serial.println("[setup] screen direction (Settings)");
  chooseDirection(canvas);
}

void setupWizardRun(uint16_t *given) {
  uint16_t *canvas = given ? given : uiCanvasAlloc();
  if (!canvas)
    return;
  firstRun = true;
  Serial.println("[setup] screen direction");
  chooseDirection(canvas);
  Serial.println("[setup] menu colour");
  chooseColour(canvas);
  if (TOUCH_FEATURE) {
    Serial.println("[setup] touch calibration");
    calibrationRun(canvas, true);  // C cancels it; the wizard counts as done either way (Settings -> Touch calibration runs it again)
  }
  // (no time question: the board has no time of its own to set any more, boardtime.cpp)
  boardMarkSetupDone();
  firstRun = false;
  if (!given)
    uiCanvasFree(canvas);
  gfx->fillScreen(RGB565_BLACK);
  Serial.println("[setup] done");
}

void setupWizardRunIfNeeded() {
  if (boardNeedsFirstRunSetup())
    setupWizardRun();
}
