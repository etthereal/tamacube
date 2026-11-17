// The CST9220 capacitive touch controller.
//
// It scans at full rate from power-on, so it is put to sleep whenever nothing uses it (every game except Plus Color's
// petting, and while the handheld's own screen is off).
#pragma once
#include <Arduino.h>

// Starts the chip and loads the calibration. False when the chip does not answer.
bool touchBegin();
bool touchAvailable();

// True while a finger is down; (x, y) are screen coordinates, 0..479.
bool touchRead(int *x, int *y);
// Every finger that is down now, in screen coordinates: how many (0 = none; this chip sees two at most), the first `max` of them
// in xs / ys. The first is the one touchRead gives.
int touchReadAll(int *xs, int *ys, int max);
// True once per touch-down (menus).
bool touchTapEvent(int *x, int *y);

void touchSleep();
void touchWake();

// ---- calibration ---------------------------------------------------------------------------------------------------------
// The calibration is an affine map from the chip's raw coordinates to screen coordinates:
//     x = a[0]*rx + a[1]*ry + a[2],   y = a[3]*rx + a[4]*ry + a[5]
// A board without a stored one uses the factory orientation of this panel. The 4-point routine in the app stores its result
// in NVS key "touchaff" (namespace "tama").
bool touchReadRaw(int *rx, int *ry);               // the chip's own coordinates
void touchGetCalibration(float affine[6]);         // the one in use
void touchUseCalibration(const float affine[6]);   // use it now
void touchSaveCalibration(const float affine[6]);  // use it now and keep it across restarts
void touchForgetCalibration();                     // back to the factory orientation
void touchPrintCalibration();
