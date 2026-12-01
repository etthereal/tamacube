// Tamagotchi Meets (GeneralPlus chip with an ARM core). A different CPU from the Epson-based handhelds, so it has its own
// core (src/meets/) and its own main loop. The 8 MB firmware is a file on the card like the other ROMs; the picture is
// the firmware's own 128x128 frame buffer, copied into E->lcd.gram whenever the firmware starts an LCD transfer, so the
// panel, bezel, menus, brightness and battery meter work unchanged. The buzzer feeds the same tone-event ring the audio
// task already plays.
#pragma once
#include <Arduino.h>

#include "../flavor.h"

#if TAMA_HAS_MEETS
// Creates the core on the ROM granules romLoad() put in E->ovl.
void meetsStart();

// One pass of the main loop for the Meets.
void meetsLoop();

// Writes one changed 4 KB page of the flash image back to the card. True if there was one.
bool meetsPersistStep();

// Meets-only serial commands. True when `command` was one of them.
bool meetsConsole(int command);
// The 128x128 picture as the firmware drew it (for the 'L' capture).
void meetsCopyPicture(uint16_t *image128);
// The game is about to be left (another game, power off): its clock chip's record is stored as it is now (meets/meets_clockkeep.h).
void meetsSaveClock();
#else  // the Tamagotchi app: the Meets / On has its own app (flavor.h); a Meets ROM never gets as far as these
static inline void meetsStart() {}
static inline void meetsLoop() {}
static inline bool meetsPersistStep() { return false; }
static inline bool meetsConsole(int) { return false; }
static inline void meetsCopyPicture(uint16_t *) {}
static inline void meetsSaveClock() {}
#endif
