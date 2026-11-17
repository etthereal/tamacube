#include "setup_wizard.h"

#include <TamaBoard.h>

#include "app.h"
#include "boardtime.h"
#include "buttons.h"
#include "calibration.h"
#include "display.h"
#include "ui.h"

constexpr uint16_t COLOUR_ARROW = uiRgb(255, 80, 200);
constexpr uint16_t COLOUR_KEY = uiRgb(150, 230, 160);
constexpr uint32_t SERIAL_KEY_MS = 150;

// "Which way up is the screen?" — an arrow that has to point up.
static void drawDirectionScreen(uint16_t *canvas) {
  uiSetTarget(canvas);
  memset(canvas, 0, (size_t)UI_W * UI_H * 2);
  constexpr int HEAD_TOP = 50, HEAD_BOTTOM = 130, HEAD_HALF_WIDTH = 70;
  for (int y = HEAD_TOP; y <= HEAD_BOTTOM; y++) {
    const int half = (y - HEAD_TOP) * HEAD_HALF_WIDTH / (HEAD_BOTTOM - HEAD_TOP);
    uiFillRect(240 - half, y, 2 * half + 1, 1, COLOUR_ARROW);
  }
  uiFillRect(240 - 24, HEAD_BOTTOM, 49, 70, COLOUR_ARROW);
  uiTextCentered(UI_FONT_HEAD, 240, 262, "Screen direction", UI_WHITE);
  uiTextCentered(UI_FONT_BODY, 240, 318, "The arrow must point up.", UI_WHITE);
  uiTextCentered(UI_FONT_BODY, 240, 380, "B   turn the picture around", COLOUR_KEY);
  uiTextCentered(UI_FONT_BODY, 240, 420, "A or C   it is right", COLOUR_KEY);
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
  if (boardRtcPresent() && !boardRtcValid()) {
    Serial.println("[setup] time");
    if (!timeSetRun(canvas, true))
      prefs.putBool("rtcskip", true);  // skipped: the menu has the entry
  }
  boardMarkSetupDone();
  if (!given)
    uiCanvasFree(canvas);
  gfx->fillScreen(RGB565_BLACK);
  Serial.println("[setup] done");
}

void setupWizardRunIfNeeded() {
  if (boardNeedsFirstRunSetup())
    setupWizardRun();
  else
    boardTimeBootPrompt();  // a board that was set up before the clock existed (or lost its power) is asked for the time once
}
