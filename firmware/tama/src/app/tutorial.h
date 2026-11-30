// The short tour after the first-run setup: the keys, the menu, where the games come from, saving and power. On the menus' sheet, in
// their words and colours (board_menu_look.h). B or A: next page, C: the page before, C held: skip the rest.
#pragma once
#include <Arduino.h>

// Takes over the panel until the last page is passed or the tour is skipped. `canvas`: an existing menu canvas, or null to allocate one.
void tutorialRun(uint16_t *canvas = nullptr);
