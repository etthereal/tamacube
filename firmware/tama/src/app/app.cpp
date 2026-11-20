#include "app.h"
#include <board_loading.h>

#include "display.h"

Emu *E = nullptr;
Preferences prefs;
uint64_t emuT0Us = 0;

void fatalScreen(const char *message) {
  boardLoadingForget();
  gfx->fillScreen(RGB565_BLACK);
  gfx->setTextSize(3);
  gfx->setTextColor(RGB565_RED);
  gfx->setCursor(10, 10);
  gfx->println(message);
  Serial.println(message);
  for (;;)
    delay(1000);
}
