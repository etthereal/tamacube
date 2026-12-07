#pragma once

// Shake the board hard to save a screenshot of the game on the card (/screenshots/<game>_NNNN.png, the 384x384 picture area). The board's
// motion sensor (QMI8658 at 0x6B on the shared I2C bus) is only read while the screen is on, and no game sees it, so nothing a game does
// can be set off by it (30 November: every key is a game key, and holding C for the menu presses C in the game first).
// Boards without the sensor (the devkit) find no chip and the whole thing stays off.

#include <stdint.h>

void shakeStep(uint32_t ms);  // from every game loop's pass: reads the sensor, and takes and saves a screenshot a few rows at a time
void shakeTest();            // serial e: the sensor's id and one reading
void shakeShootNow();        // serial o: a screenshot as if shaken
bool shakeAvailable();       // the board has the motion sensor (Settings shows the row only then)
bool shakeEnabled();         // Settings > Shake screenshot (NVS "shakeshot", on unless turned off)
void shakeSetEnabled(bool on);

// The tutorial's Shake page: the owner shakes it SHAKE_CALIBRATE_MOVES times and the limit is set from how hard (kept in NVS "shakepeak").
constexpr int SHAKE_CALIBRATE_MOVES = 3;  // (the owner, 2 December: three)
void shakeCalibrateBegin();  // the sensor on, nothing counted yet
int shakeCalibrateStep();    // reads it: the hard movements counted so far; at SHAKE_CALIBRATE_MOVES the new limit is set and kept
void shakeCalibrateEnd();    // left the page: the sensor back as shakeStep wants it (fewer than all of them: the limit stays)
