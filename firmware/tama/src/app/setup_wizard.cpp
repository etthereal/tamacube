#include "setup_wizard.h"

#include <TamaBoard.h>

#include "app.h"
#include "buttons.h"
#include "calibration.h"
#include "display.h"
#include "ui.h"

constexpr uint16_t COLOUR_ARROW = uiRgb(255, 80, 200);
constexpr uint16_t COLOUR_KEY = uiRgb(150, 230, 160);
constexpr uint32_t SERIAL_KEY_MS = 150;

// "Which way up is the screen?" — an arrow that has to point at the edge with the three keys.
static void drawDirectionScreen(uint16_t *canvas) {
  uiSetTarget(canvas);
  memset(canvas, 0, (size_t)UI_W * UI_H * 2);
  uiTextCentered(UI_FONT_HEAD, 240, 190, "Screen direction", UI_WHITE);
  uiTextCentered(UI_FONT_BODY, 240, 250, "The arrow must point at the edge", UI_WHITE);
  uiTextCentered(UI_FONT_BODY, 240, 285, "with the three keys.", UI_WHITE);
  uiTextCentered(UI_FONT_BODY, 240, 355, "B   turn the picture around", COLOUR_KEY);
  uiTextCentered(UI_FONT_BODY, 240, 395, "A or C   it is right", COLOUR_KEY);
  uiPush(canvas, 0, UI_H);
  gfx->fillTriangle(240, 28, 190, 96, 290, 96, COLOUR_ARROW);  // pointing at the top edge
  gfx->fillRect(222, 96, 36, 44, COLOUR_ARROW);
}

static void chooseDirection(uint16_t *canvas) {
  drawDirectionScreen(canvas);
  uint8_t previous = buttonsNow();
  for (;;) {
    while (Serial.available()) {  // serial test input: a / b / c press that key
      const int ch = Serial.read();
      if (ch == 'a' || ch == 'b' || ch == 'c')
        buttonsInject(ch == 'a' ? KEY_A : ch == 'b' ? KEY_B : KEY_C, SERIAL_KEY_MS);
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
    if (pressed & (KEY_A | KEY_C))
      return;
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
