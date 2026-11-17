// The menu that opens when Download is chosen in the game: pick a category, then an item, and it is installed from the card. Also
// reached from the hold-C menu.
#pragma once
#include <Arduino.h>

// Runs the menu until it is closed. `canvas`: a menu canvas to draw in, or NULL to take its own.
void dlcMenuRun(uint16_t *canvas);

// Call every pass of the main loop: opens the menu when the game is waiting on its Download screen. The game stays where it was while
// the menu is open. True if the menu was shown.
bool dlcMenuCheckDownloadScreen();
