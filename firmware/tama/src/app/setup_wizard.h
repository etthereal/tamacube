// First-run setup: which way up the screen is, the menus' colour, then the touch calibration. Runs on a board that has never been set up (no stored
// touch calibration). Settings has a row for each step: "Screen direction" and, under it, "Touch calibration".
#pragma once
#include <Arduino.h>

// Takes over the panel until both steps are done. `canvas` is an existing menu canvas to draw in, or null to allocate one.
void setupWizardRun(uint16_t *canvas = nullptr);

// The direction step alone (Settings -> Screen direction).
void setupDirectionRun(uint16_t *canvas);

// Runs the wizard if this board has not been set up yet.
void setupWizardRunIfNeeded();
