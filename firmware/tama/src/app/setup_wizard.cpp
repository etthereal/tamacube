#include "setup_wizard.h"

#include <TamaBoard.h>

#include "app.h"
#include "boardtime.h"
#include "buttons.h"
#include "calibration.h"
#include "display.h"
#include "ui.h"
#include <board_menu_look.h>

constexpr uint16_t COLOUR_KEY = MENU_QUIET;  // the menus' colours (board_menu_look.h)
#define COLOUR_ARROW MENU_ACCENT  // (the Menu colour setting: read when it is drawn)
constexpr uint32_t SERIAL_KEY_MS = 150;

// "Which way up is the screen?" — an arrow that has to point up.
static void drawDirectionScreen(uint16_t *canvas) {
  UiDrawScope again([](uint16_t *c) { drawDirectionScreen(c); });  // (its own push at the end is left out then: ui.h)
  uiSetTarget(canvas);
  if (uiClipBottom() > uiClipTop())
    memset(canvas + (size_t)uiClipTop() * UI_W, 0, (size_t)(uiClipBottom() - uiClipTop()) * UI_W * 2);
  constexpr int HEAD_TOP = 50, HEAD_BOTTOM = 130, HEAD_HALF_WIDTH = 70;
  for (int y = HEAD_TOP; y <= HEAD_BOTTOM; y++) {
    const int half = (y - HEAD_TOP) * HEAD_HALF_WIDTH / (HEAD_BOTTOM - HEAD_TOP);
    uiFillRect(240 - half, y, 2 * half + 1, 1, COLOUR_ARROW);
  }
  uiFillRect(240 - 24, HEAD_BOTTOM, 49, 70, COLOUR_ARROW);
  uiTextCentered(UI_FONT_HEAD, 240, 262, "Screen direction", UI_WHITE);
  uiTextCentered(UI_FONT_BODY, 240, 380, "Select B to change the orientation", COLOUR_KEY);  // the owner's words, 24 November
  uiTextCentered(UI_FONT_BODY, 240, 420, "Select A or C to confirm orientation", COLOUR_KEY);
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
    if (pressed & KEY_B) {
      boardSaveRotation(!boardRotationFlipped());
      displayApplyRotation();
      buttonsReloadRotation();
      Serial.printf("[setup] screen direction: %s\n", boardRotationFlipped() ? "turned around" : "default");
      gfx->fillScreen(RGB565_BLACK);
      drawDirectionScreen(canvas);
    }
    if (pressed & (KEY_A | KEY_C)) {
      boardSaveRotation(boardRotationFlipped());  // accepted: keep this direction from now on, whatever the default becomes
      return;
    }
    delay(10);
  }
}

void setupWizardRun(uint16_t *given) {
  uint16_t *canvas = given ? given : uiCanvasAlloc();
  if (!canvas)
    return;
  Serial.println("[setup] screen direction");
  chooseDirection(canvas);
  if (TOUCH_FEATURE) {
    Serial.println("[setup] touch calibration");
    calibrationRun(canvas);  // C cancels it; the wizard counts as done either way (the menu can run it again)
  }
  // (no time question: the board has no time of its own to set any more, boardtime.cpp)
  boardMarkSetupDone();
  if (!given)
    uiCanvasFree(canvas);
  gfx->fillScreen(RGB565_BLACK);
  Serial.println("[setup] done");
}

void setupWizardRunIfNeeded() {
  if (boardNeedsFirstRunSetup())
    setupWizardRun();
}
