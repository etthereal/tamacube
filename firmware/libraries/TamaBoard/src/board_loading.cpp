#include "board_loading.h"

#include <driver/gpio.h>
#include <esp_attr.h>
#include <esp_system.h>

#include "board_pins.h"

RTC_NOINIT_ATTR BoardLoadingState boardLoadingState;

__attribute__((weak)) bool boardLoadingDrawWords(const char *) {
  return false;
}
static bool keepPicture = false;

bool boardLoadingSurvivedRestart() {
  keepPicture = boardLoadingState.magic == BOARD_LOADING_MAGIC && esp_reset_reason() == ESP_RST_SW &&
                boardLoadingState.drawnW >= 0 && boardLoadingState.drawnW <= BOARD_LOADING_BAR_W &&
                memchr(boardLoadingState.shown, 0, sizeof boardLoadingState.shown);
  if (!keepPicture) {  // power-on (RTC memory holds noise), a crash, or no loading screen before the restart
    boardLoadingState.magic = 0;
    boardLoadingState.drawnW = 0;
    boardLoadingState.shown[0] = 0;
  }
  return keepPicture;
}

bool boardPanelKeepPicture() {
  return keepPicture;
}

void boardPanelReleasePins() {
#ifdef LCD_RESET
  pinMode(LCD_RESET, OUTPUT);  // takes effect when the hold lets go: the panel never sees its reset line drop
  digitalWrite(LCD_RESET, HIGH);
  gpio_hold_dis((gpio_num_t)LCD_RESET);
#endif
#ifdef LCD_CS
  gpio_hold_dis((gpio_num_t)LCD_CS);  // the panel's bus has set it up as its chip select by now
#endif
}

void boardLoadingBeforeRestart() {
  boardLoadingStop();
  if (boardLoadingState.magic != BOARD_LOADING_MAGIC)
    return;
#ifdef LCD_RESET
  gpio_hold_en((gpio_num_t)LCD_RESET);  // high, as the panel driver left it: a floating reset line through the restart would clear it
#endif
#ifdef LCD_CS
  gpio_hold_en((gpio_num_t)LCD_CS);  // high: the panel ignores whatever the bus's pins do while the chip restarts
#endif
}
