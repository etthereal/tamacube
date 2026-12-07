// The screen while a game starts: the Tamacube logo, "Loading <name>" and a bar under it, the same in every app, laid out as the menus
// are (board_menu_look.h: their left edge and text width, their font where the app draws the words, their loading bar). The owner,
// 5 December: it was centred words in the panel library's own font over a wider bar with a light running along it.
// The swap from one game to another (a save,
// a restart, the next app's start, its ROM read from the card) was black for several seconds (20 November), then flashed black at the
// restart. Now the Tamagotchi app shows it the moment a game is picked, the panel keeps it through the restart (boardLoadingBeforeRestart:
// its reset and chip-select pins are held, the next app's panel start skips the reset and the clearing), and whichever app starts goes on
// filling the same bar as it loads.
// The bar is drawn by a small task at about 60 frames a second: it eases towards the progress the app reports, so it moves smoothly
// even while a step takes a while. Each frame is one push of the whole bar from a buffer (no half-drawn frames). Everything
// lands on even coordinates with even sizes: the AMOLED (CO5300) writes 2 x 2 at a time (size-3 text at odd places came out with pixels
// missing). Templates: any Arduino_GFX panel will do. Only the task draws on the panel between boardLoadingShow and boardLoadingForget;
// call boardLoadingForget before anything else draws.
#pragma once
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "board_logo.h"
#include "board_menu.h"

// All from the menus' left edge (72), as wide as their text (336); every number even.
constexpr int BOARD_LOADING_X = 72, BOARD_LOADING_LOGO_Y = 150;
constexpr int BOARD_LOADING_WORDS_TOP = 250, BOARD_LOADING_WORDS_H = 38, BOARD_LOADING_BASELINE = 278;  // the words' rows, cleared for a new name
constexpr int BOARD_LOADING_BAR_W = 336, BOARD_LOADING_BAR_H = 8, BOARD_LOADING_BAR_Y = 296;
static_assert(BOARD_LOADING_X + BOARD_LOGO_W <= 480 && BOARD_LOGO_W % 2 == 0 && BOARD_LOGO_H % 2 == 0, "the panel writes 2 x 2 pixels at a time");

// The words in the menus' own font: an app that has the menus' drawing toolkit draws `text` with its baseline at
// (BOARD_LOADING_X, BOARD_LOADING_BASELINE) inside the words' rows and returns true (its ui.cpp). Without one (the weak default in
// board_loading.cpp returns false) they are written in the panel library's font, at the same place.
bool boardLoadingDrawWords(const char *text);
constexpr uint32_t BOARD_LOADING_MAGIC = 0x4C4F4144;

// Kept in RTC memory (board_loading.cpp): it survives a software restart, as the panel's picture does.
struct BoardLoadingState {
  uint32_t magic;   // BOARD_LOADING_MAGIC while the loading screen is on the panel
  int32_t drawnW;   // how much of the bar is filled on the panel
  char shown[40];   // the words on it
};
extern BoardLoadingState boardLoadingState;

// At boot, before the panel's begin(): true when the loading screen is still on the panel from before a software restart (the panel's
// start then leaves it as it is: no reset, no clearing). Otherwise the state is cleared.
bool boardLoadingSurvivedRestart();
bool boardPanelKeepPicture();  // its answer, for BoardPanel's start (board_panel.h)
// Right after the panel's begin(): lets go of the pins held through the restart (the reset pin driven high first).
void boardPanelReleasePins();
// Just before ESP.restart() with the loading screen up: the animation stops and the panel's reset and chip-select pins are held.
void boardLoadingBeforeRestart();

// ---- the animation --------------------------------------------------------------------------------------------------------------------
inline volatile int boardLoadingTargetW = 0;  // where the bar is heading (boardLoadingProgress)
inline volatile bool boardLoadingStopWanted = false;
inline TaskHandle_t boardLoadingTask = nullptr;
inline SemaphoreHandle_t boardLoadingLock = nullptr;  // the task's frames and boardLoadingShow's words take turns on the panel

// Around anything the app itself has to tell the panel while the loading screen may be up (its brightness, when a game's settings are
// read at the start): it waits for the task's frame to be out, and the task waits for it. Two tasks on the panel at once end in an
// assert of the SPI driver and a restart: the Meets / On app restarted twice in a row at its start, the loading screen still up, before
// it came through (27 November; the task's frame against the brightness written by the Tamagotchi sketch's gameApplyConfig).
// Nothing to wait for when no loading screen was ever shown.
inline void boardLoadingPanelTake() {
  if (boardLoadingLock)
    xSemaphoreTake(boardLoadingLock, portMAX_DELAY);
}
inline void boardLoadingPanelGive() {
  if (boardLoadingLock)
    xSemaphoreGive(boardLoadingLock);
}

template <class Gfx>
void boardLoadingFrames(void *arg) {
  Gfx *gfx = (Gfx *)arg;
  // The bar is filled in the Menu colour (the owner, 30 November: it had a purple of its own), read on every frame; the empty part
  // is the grey of the menus' own loading bar (MENU_TRACK). No light runs along it any more (the owner, 5 December).
  constexpr uint16_t TRACK = boardRgb(44, 44, 44);
  constexpr int W = BOARD_LOADING_BAR_W, H = BOARD_LOADING_BAR_H;
  uint16_t *frame = (uint16_t *)heap_caps_malloc(W * H * 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const int x0 = BOARD_LOADING_X;
  float shown = (float)boardLoadingState.drawnW;
  while (frame && !boardLoadingStopWanted) {
    const uint16_t FILL = MENU_ACCENT;
    const int target = boardLoadingTargetW;
    if (shown < target)
      shown += max(0.6f, (target - shown) * 0.12f);  // eases in: quick when far behind, gentle near the end
    if (shown > target)
      shown = (float)target;
    const int w = (int)shown;
    for (int y = 0; y < H; y++) {
      for (int x = 0; x < W; x++) {
        // rounded ends: a half circle at each end (in units of half a pixel, so the bar's height is a whole circle)
        const int cx = x < H / 2 ? H / 2 : x >= W - H / 2 ? W - H / 2 - 1 : x, dx = 2 * (x - cx), dy = 2 * y - (H - 1);
        if (dx * dx + dy * dy > H * H) {
          frame[y * W + x] = 0;
          continue;
        }
        frame[y * W + x] = x < w ? FILL : TRACK;
      }
    }
    xSemaphoreTake(boardLoadingLock, portMAX_DELAY);
    gfx->draw16bitRGBBitmap(x0, BOARD_LOADING_BAR_Y, frame, W, H);
    xSemaphoreGive(boardLoadingLock);
    boardLoadingState.drawnW = w;
    vTaskDelay(pdMS_TO_TICKS(16));
  }
  free(frame);
  boardLoadingTask = nullptr;
  vTaskDelete(nullptr);
}

// The animation off, the last frame left on the panel. Waits for the task to finish its frame.
inline void boardLoadingStop() {
  if (!boardLoadingTask)
    return;
  boardLoadingStopWanted = true;
  for (int i = 0; i < 100 && boardLoadingTask; i++)
    delay(2);
  boardLoadingStopWanted = false;
}

// The loading screen: the words, and the bar going (from where it was, when the same screen is already up).
template <class Gfx>
void boardLoadingShow(Gfx *gfx, const char *name) {
  char text[40];
  snprintf(text, sizeof text, "Loading %s", name && name[0] ? name : "game");
  menuAccentEnsureLoaded();  // the bar's colour, where the app has not read its settings yet
  if (!boardLoadingLock)
    boardLoadingLock = xSemaphoreCreateMutex();
  const bool up = boardLoadingState.magic == BOARD_LOADING_MAGIC;
  if (!up || strcmp(text, boardLoadingState.shown)) {
    xSemaphoreTake(boardLoadingLock, portMAX_DELAY);
    if (up) {  // another name on the same screen: only the words change
      gfx->fillRect(0, BOARD_LOADING_WORDS_TOP, gfx->width(), BOARD_LOADING_WORDS_H, 0x0000);
    } else {
      gfx->fillScreen(0x0000);
      gfx->draw16bitRGBBitmap(BOARD_LOADING_X, BOARD_LOADING_LOGO_Y, (uint16_t *)BOARD_LOGO, BOARD_LOGO_W, BOARD_LOGO_H);
      boardLoadingState.drawnW = 0;
      boardLoadingTargetW = 0;
    }
    if (!boardLoadingDrawWords(text)) {  // no menu font in this app: the panel library's 6 x 8 characters, twice their size (even)
      gfx->setTextColor(0xFFFF);
      gfx->setTextSize(2);
      gfx->setCursor(BOARD_LOADING_X, BOARD_LOADING_BASELINE - 16);
      gfx->print(text);
    }
    xSemaphoreGive(boardLoadingLock);
    strlcpy(boardLoadingState.shown, text, sizeof boardLoadingState.shown);
    boardLoadingState.magic = BOARD_LOADING_MAGIC;
  }
  if (boardLoadingTargetW < boardLoadingState.drawnW)
    boardLoadingTargetW = boardLoadingState.drawnW;  // after a restart: on from where the bar was
  if (!boardLoadingTask)
    xTaskCreate(boardLoadingFrames<Gfx>, "loading", 3072, gfx, 1, &boardLoadingTask);
}

// Where the bar heads (0..100). It never goes back.
template <class Gfx>
void boardLoadingProgress(Gfx *, int percent) {
  const int w = (BOARD_LOADING_BAR_W * constrain(percent, 0, 100) / 100) & ~1;
  if (w > boardLoadingTargetW)
    boardLoadingTargetW = w;
}

// The loading screen is done with (the game draws now, or a message): the animation stops and the next boardLoadingShow starts afresh.
inline void boardLoadingForget() {
  boardLoadingStop();
  boardLoadingState.magic = 0;
  boardLoadingState.shown[0] = 0;
  boardLoadingState.drawnW = 0;
  boardLoadingTargetW = 0;
}

// Is a loading screen up (shown and not forgotten)?
inline bool boardLoadingUp() {
  return boardLoadingState.magic == BOARD_LOADING_MAGIC;
}
