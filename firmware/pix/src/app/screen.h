// The panel: the Pix's 128 x 128 picture drawn 3x (384 x 384) in the middle of the 480 x 480 panel, as the Tamagotchi app
// (firmware/tama/src/app/layout.h) and the Smart app draw theirs, with a 48 px frame round it. The frame carries two status strips: at
// the top a status line, at the bottom the toy's A, B and C under their touch zones,
// lit while held. A task on core 0 redraws the picture up to 38 times a second when it has changed, and polls the keys and the touch
// screen (as in the Smart app).
#pragma once
#include <Arduino_GFX_Library.h>
#include <TamaBoard.h>

extern Arduino_CO5300 *gfx;

constexpr int SCREEN_SCALE = 3;                                   // panel pixels per toy pixel
constexpr int SCREEN_PICTURE_PX = 128 * SCREEN_SCALE;             // 384
constexpr int SCREEN_PICTURE_X0 = (480 - SCREEN_PICTURE_PX) / 2;  // 48: all even (the CO5300 ignores odd windows)
constexpr int SCREEN_PICTURE_Y0 = (480 - SCREEN_PICTURE_PX) / 2;  // 48

bool screenBegin();      // panel init, buffers; false when out of memory
void screenStartTask();  // starts the renderer / input task
// The emulation's newest picture (128 x 128 RGB565): copied, so the core can go on drawing the next one at once.
void screenPresent(const uint16_t *picture);
// Pictures the display task drew since the last call (only those that brought a new picture), and the time spent drawing them.
struct ScreenDrawStats {
  uint32_t drawn, usSum, usMax;
};
ScreenDrawStats screenTakeDrawStats();
// False while the last picture handed over has not been drawn yet: then making another one would be wasted work for the core's task.
bool screenWantsPicture();
// The toy switched itself off: the panel goes dark (as the toy's screen does) and the touch chip sleeps until it is on again. The
// keys are still read.
void screenSetToyOff(bool off);
// The display task reads the keys now instead of at its next 10 ms turn (after a light sleep, during which its turns stand still):
// inputPolls() goes up by one when it has.
void screenPollNow();
void screenRunJob(int job);  // one of survey.h's jobs, run by the renderer task; returns when it is done (minutes for the survey)
// The line in the top strip.
void screenSetStatus(const char *text);
// While a menu has the panel, the renderer stays off it (two tasks must not use the display bus at once).
void screenSetMenuOpen(bool open);
bool screenMenuOpen();
void screenMessage(const char *text, int y = 220);  // a line of text on the panel (with the renderer off it: before it runs, or menu open)
const uint16_t *screenPicture();       // the last picture drawn, RGB565 (the menu shows it dimmed)
// Running on the cell with no USB power (two readings in a row say so), and the last reading of the power chip.
bool screenOnBattery();
BatteryStatus screenBattery();
// Five colour dots (red, yellow, blue, white, black: the Pix colour chart's) over the top of the picture while the toy's camera is
// on. A tap on one is taken by input.cpp (inputTakeColourTap); camera.cpp then shows the camera that colour and presses the shutter.
// Panel coordinates; the row sits where the round panel is wide enough for a finger-sized pitch.
constexpr int DOT_COUNT = 5, DOT_Y = 84, DOT_PITCH = 68, DOT_RADIUS = 26;
constexpr int screenDotX(int i) {
  return 240 + (i - 2) * DOT_PITCH;
}
void screenSetColourDots(bool on);
bool screenColourDots();
int screenDotAt(int x, int y);  // the dot under a touch, -1 for none
uint16_t *screenBand();                // a DMA buffer of at least 480 x 8 pixels: only for the task that has the panel
