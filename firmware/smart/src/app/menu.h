// The menu (hold C for 1.5 s), laid out like the Tamagotchi app's: Game selection (the Tamagotchi app's list of games, shown here;
// another game chosen there saves this one and restarts into it), TamaSma Card (puts a
// download card from the microSD card into the game's slot: cardslot.h), Speed (Toy / Fast), Brightness, Volume, Power off.
#pragma once

void menuBegin();  // applies the saved brightness and speed
void menuRun();

// Saves the game and boots the Tamagotchi app at its own game list (serial X; the menu shows the list itself). Returns only if that
// app is not installed.
void switchToTamagotchiApp(bool save = true);  // save false: from a stop screen, where no game is running and the card may not answer
