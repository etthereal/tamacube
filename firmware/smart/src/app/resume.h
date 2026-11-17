// The Smart goes on where it was after an app switch or a power off, like the games in the Tamagotchi app, instead of starting
// again at its own Continue / Reset screen. The emulated machine's state (about 60 KB) goes to /smart.sav on the card, next to
// /smart.bin; it is used once, at the next start, and then removed, so a later power cut starts the game afresh as before.
// Only with the ROM on the card: the ROM packed in flash has no room for it.
#pragma once
#include <Arduino.h>

// Saves every changed ROM page, then the state. True if both were written. Call with the game stopped (menu open).
bool resumeSave();

// Right after sm_boot(): loads the state if there is one for this build. True if the game goes on from it.
bool resumeLoad();

// The saved state no longer matches the ROM's saved pages (they were replaced): it must not be used.
void resumeDrop();
