#include "app.h"
#include <board_loading.h>

#include "display.h"
#include "ui.h"

Emu *E = nullptr;
Preferences prefs;
uint64_t emuT0Us = 0;

void fatalScreen(const char *message) {
  boardLoadingForget();
  // In the menus' look, its title in their red (ui.h); before the panel's band buffer is there, or with no memory, in plain text.
  if (!uiNotice("Can't start", message, nullptr, nullptr, nullptr, true)) {
    gfx->fillScreen(RGB565_BLACK);
    gfx->setTextSize(3);
    gfx->setTextColor(RGB565_RED);
    gfx->setCursor(10, 10);
    gfx->println(message);
  }
  Serial.println(message);
  for (;;)
    delay(1000);
}
