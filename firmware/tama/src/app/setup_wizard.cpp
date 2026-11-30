#include "setup_wizard.h"

#include <TamaBoard.h>

#include "app.h"
#include "boardtime.h"
#include "buttons.h"
#include "calibration.h"
#include "display.h"
#include "ui.h"
#include <board_menu_look.h>

constexpr uint32_t SERIAL_KEY_MS = 150;
static bool firstRun = false;  // the first-run setup, not a Settings row: the screens say where to change it later

// "Which way up is the screen?" on the menus' sheet (board_menu_look.h): A turns the screen around, B keeps it (the owner, 30 November:
// no arrow, A flips and B confirms, and "this can be changed later in Settings").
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
  uiTextCentered(UI_FONT_SMALL, MENU_KEY_B_X, MENU_HINT_Y, "confirm", MENU_QUIET);
  uiPush(canvas, 0, UI_H);
}

static void chooseDirection(uint16_t *canvas) {
  Serial.printf("[setup] screen direction now: MADCTL %02x\n", boardMadctl());
  drawDirectionScreen(canvas);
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
    if (pressed & KEY_A) {
      boardSaveRotation(!boardRotationFlipped());
      displayApplyRotation();
      buttonsReloadRotation();
      Serial.printf("[setup] screen direction: %s\n", boardRotationFlipped() ? "turned around" : "default");
      gfx->fillScreen(RGB565_BLACK);
      drawDirectionScreen(canvas);
      previous = buttonsNow();  // the keys are the other way round now: the held A is not a new press of C
    }
    if (pressed & KEY_B) {
      boardSaveRotation(boardRotationFlipped());  // accepted: keep this direction from now on, whatever the default becomes
      return;
    }
    delay(10);
  }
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
