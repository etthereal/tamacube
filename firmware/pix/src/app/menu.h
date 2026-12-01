// The menu (hold C alone for 1.5 s), laid out like the Tamagotchi and Smart apps' menus: Game selection (the Tamagotchi app's list of
// games, shown here; another game chosen there saves this one and restarts into it), Pix version, Camera picture, Brightness,
// Volume, Power off. A next, B change / choose, C back.
#pragma once

void menuBegin();  // applies the saved brightness
void menuRun();
int menuBrightness();  // the panel's brightness as chosen in the menu, 1..5
void menuPrintGames();  // serial G: the games "Game selection" lists, and how long the card took to list them
