// The short tour after the first-run setup: the keys, the menu, where the games come from, saving and power. On the menus' sheet, in
// their words and colours (board_menu_look.h). B or A: next page, C: the page before, C held: skip the rest. One page is the Menu
// colour (the owner, 30 November: a board set up before the colours existed is never asked otherwise): there A is the next colour.
#pragma once
#include <Arduino.h>

// Takes over the panel until the last page is passed or the tour is skipped. `canvas`: an existing menu canvas, or null to allocate one.
// `askColour` false: without the Menu colour page (the first-run setup has just asked).
void tutorialRun(uint16_t *canvas = nullptr, bool askColour = true);
