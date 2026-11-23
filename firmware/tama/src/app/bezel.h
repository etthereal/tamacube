// Bezel: decoration in the 48 px frame of the panel round the handheld's picture (the picture itself is never touched).
// Chosen per game in the menu, drawn procedurally, and dark whenever the handheld's own screen is off (a lit frame
// costs battery).
#pragma once
#include <Arduino.h>

constexpr int BEZEL_COUNT = 16;
constexpr int BEZEL_LEVEL_COUNT = 5;

extern const char *const BEZEL_NAMES[BEZEL_COUNT];
extern const uint8_t BEZEL_LEVELS[BEZEL_LEVEL_COUNT];  // brightness steps in percent of the theme's colours

extern uint8_t bezelTheme;   // 0 = none
extern uint8_t bezelLevel;   // index into BEZEL_LEVELS
extern bool bezelDirty;      // the frame has to be painted again
extern bool bezelOn;         // a lit theme is on the panel right now
extern uint32_t bezelDraws;  // counts repaints: the battery meter sits in the frame and redraws after each one

// Colour of the panel pixel (x, y) in the frame, for a theme; 0 outside the rounded panel corners.
uint16_t bezelPixel(int theme, int x, int y);
uint16_t bezelDim(uint16_t colour);  // scaled by the current brightness step
// What is behind the frame at (x, y) right now: the dimmed theme, or black. Used to clear overlays.
uint16_t bezelBackground(int x, int y);

// Called before every picture refresh: repaints the frame when the theme changed or the screen went on / off.
void bezelUpdate(bool screenLit);
void bezelDraw(bool lit);
