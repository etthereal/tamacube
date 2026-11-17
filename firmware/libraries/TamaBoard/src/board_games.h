// The games this board can play, as the Tamagotchi app's "Switch Tamagotchi" lists them: for the Smart and Pix apps, so that their
// "Game selection" opens the same list at once, over their own game, instead of restarting into the Tamagotchi app to show it
// (the owner, 15 November: the same feel in every emulator). The Tamagotchi app keeps its own list (menus.cpp, romcard.cpp): the
// two must name the same games in the same order.
#pragma once

#include <Arduino.h>
#include <Preferences.h>

enum BoardApp : uint8_t {
  BOARD_APP_TAMA,   // a ROM the Tamagotchi app plays (app0)
  BOARD_APP_SMART,  // the Tamagotchi Smart app (app1)
  BOARD_APP_PIX     // the Tamagotchi Pix app (app2)
};

struct BoardGame {
  char name[24];  // as listed: the ROM file's name without ".bin" (16 characters at most), "smart", "pix"
  char tag[12];   // the handheld's name
  char path[48];  // a ROM's path on the card ("/flash/Built-in.bin": the one in the chip's own flash); empty for an app
  BoardApp app;
};

constexpr int BOARD_GAMES_MAX = 16;  // the Tamagotchi app's limit: 14 ROMs and the two apps

// Fills `out` in the Tamagotchi app's order: the ROM in the chip's flash, the ROMs in / and /roms of the card, then the Smart and
// the Pix app where installed. The card must be mounted as SD (and held, where the app has a lock for it). Returns the count.
int boardGamesList(BoardGame *out, int max);

// Whether the app that plays `game` is on the chip.
bool boardGamesInstalled(const BoardGame &game);

// Makes `game` what the chip starts next: the app to start and, for a ROM, the Tamagotchi app's own note of which game (`prefs`
// is the "tama" namespace all three apps share). The caller saves its own game first and restarts after. False: nothing changed.
bool boardGamesStart(const BoardGame &game, Preferences &prefs);
