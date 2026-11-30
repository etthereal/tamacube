// Touch calibration: four crosses to tap, a least-squares fit of the chip's raw coordinates to screen coordinates, and a
// "draw to check" screen. The result is stored in NVS and used from then on.
#pragma once
#include <Arduino.h>

// Takes over the panel until the owner saves a calibration or backs out with key C. True if a new calibration was saved.
// `canvas` is an existing 480x480 menu canvas to draw in (memory is tight); without one a canvas is allocated for the duration.
// `firstRun`: part of the first-run setup, so the screens say it can be changed later in Settings.
bool calibrationRun(uint16_t *canvas = nullptr, bool firstRun = false);
