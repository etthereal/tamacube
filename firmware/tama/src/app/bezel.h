// Bezel: decoration in the 48 px frame of the panel round the handheld's picture (the picture itself is never touched).
// Chosen per game in the menu, and dark whenever the handheld's own screen is off (a lit frame costs battery).
// Every border is a file on the microSD card (the board has none of its own: the owner, 26 November): /borders/<name>.bdr, made by the web
// app from a 480 x 480 picture. The file: "TBDR", width 480 and frame 48 as two little-endian 16-bit numbers, then the frame's four strips
// in RGB565 (little-endian): top 480x48, bottom 480x48, left 48x384, right 48x384. The setting keeps BEZEL_CARD and the border's name.
#pragma once
#include <Arduino.h>

constexpr int BEZEL_LEVEL_COUNT = 5;
extern const uint8_t BEZEL_LEVELS[BEZEL_LEVEL_COUNT];  // brightness steps in percent of the border's colours

constexpr uint8_t BEZEL_CARD = 200;  // bezelTheme of a border from the card (0: none)
constexpr int BEZEL_CARD_NAME = 32;
constexpr int BEZEL_CARD_MAX = 40;

extern uint8_t bezelTheme;   // 0 = none, BEZEL_CARD = the card border bezelCardName()
extern uint8_t bezelLevel;   // index into BEZEL_LEVELS
extern bool bezelDirty;      // the frame has to be painted again
extern bool bezelOn;         // a lit border is on the panel right now
extern uint32_t bezelDraws;  // counts repaints: the battery meter sits in the frame and redraws after each one

bool bezelLoadCard(const char *name);                       // true if /borders/<name>.bdr was read: bezelTheme is then BEZEL_CARD
const char *bezelCardName();                                // the card border chosen ("" if none)
int bezelCardList(char names[][BEZEL_CARD_NAME], int max);   // the borders on the card, sorted by name
const char *bezelName();                                    // what the Border setting shows ("None" or the border's name)
// The number a border had when the firmware had its own (1..16, settings saved before 26 November): its name, to find it on the card.
const char *bezelBuiltInName(uint8_t theme);
// For the border list's picture: reads a card border without choosing it; bezelPeekPixel is its colour at (x, y), undimmed.
bool bezelPeek(const char *name);
uint16_t bezelPeekPixel(int x, int y);

// Colour of the panel pixel (x, y) in the frame, for a theme; 0 outside the rounded panel corners.
uint16_t bezelPixel(int theme, int x, int y);
uint16_t bezelDim(uint16_t colour);  // scaled by the current brightness step
// What is behind the frame at (x, y) right now: the dimmed border, or black. Used to clear overlays.
uint16_t bezelBackground(int x, int y);

// Called before every picture refresh: repaints the frame when the border changed or the screen went on / off.
void bezelUpdate(bool screenLit);
// The frame flashes white and fades back into the border (~0.4 s): a screenshot was saved (shake.cpp; a sound would cut the game's off)
void bezelFlash();
void bezelDraw(bool lit);
