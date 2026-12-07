// First-run setup: which way up the screen is, the menus' colour, then the touch calibration. Runs on a board that has never been set up (no stored
// touch calibration). Settings has a row for each step: "Screen direction" and, under it, "Touch calibration".
#pragma once
#include <Arduino.h>

// Takes over the panel until both steps are done. `canvas` is an existing menu canvas to draw in, or null to allocate one.
void setupWizardRun(uint16_t *canvas = nullptr);

// The direction step alone (Settings -> Screen direction).
void setupDirectionRun(uint16_t *canvas);

// The Menu colour step's middle, for the tutorial's page of the same name: the seven swatches with the one in use ringed, and a
// selection bar in it with its name. And its A key: the next colour, in use at once and kept (Settings -> Menu colour's own store).
void setupColourDraw();
void setupColourStep();

// "Japanese detected - patch it to English?": English or Japanese on a menu sheet. Takes over the panel until answered, or for a minute
// with no key pressed (then not answered: nothing is kept and it asks again on the next start).
enum EnglishAnswer { ENGLISH_YES, ENGLISH_NO, ENGLISH_NOT_ANSWERED };
EnglishAnswer setupAskEnglish();

// Runs the wizard if this board has not been set up yet.
void setupWizardRunIfNeeded();
