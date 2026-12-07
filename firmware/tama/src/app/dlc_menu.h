// The menu that opens when Download is chosen in the game: pick a category, then an item, and it is installed from the card. Also
// reached from the hold-C menu.
#pragma once
#include <Arduino.h>

// Runs the menu until it is closed. `canvas`: a menu canvas to draw in, or NULL to take its own.
bool dlcMenuRun(uint16_t *canvas);  // false: no memory to open it

// The folders downloads go in, made on the card where missing (the owner asked for them, 19 November): /dlc, /dlc_idl, /dlc_id and
// /dlc_4u with a folder for each category of this menu, and /dlc_smart (TamaSma Cards), /figures (Tama-Go) and /pix_camera (Pix).
// Once a boot: the card must be mounted as SD.
void dlcMakeFolders();

// Call every pass of the main loop: opens the menu when the game is waiting on its Download screen. The game stays where it was while
// the menu is open. True if the menu was shown.
bool dlcMenuCheckDownloadScreen();
