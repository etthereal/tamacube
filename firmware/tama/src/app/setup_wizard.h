// First-run setup: which way up the screen is, then the touch calibration. Runs on a board that has never been set up (no stored
// touch calibration), and from the menu's "Screen & touch setup" row at any time.
#pragma once
#include <Arduino.h>

// Takes over the panel until both steps are done. `canvas` is an existing menu canvas to draw in, or null to allocate one.
void setupWizardRun(uint16_t *canvas = nullptr);

// Runs the wizard if this board has not been set up yet.
void setupWizardRunIfNeeded();
