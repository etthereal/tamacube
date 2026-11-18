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

// Families that share one row of the game list, opened like a folder (the way the Pix app keeps its two games behind one "pix" row).
enum BoardGroup : uint8_t {
  BOARD_GROUP_NONE,
  BOARD_GROUP_MEETS,    // the Meets, On and SOME dumps
  BOARD_GROUP_CLASSIC,  // the first-generation handhelds: P1, P2, Yasashii, Angel ...
  BOARD_GROUP_DIGIMON,  // Digimon V1-V3 (the same chip as the classics)
  BOARD_GROUP_COUNT
};

struct BoardGame {
  char name[24];  // as listed: the ROM file's name without ".bin" (16 characters at most), "smart", "pix"
  char tag[12];   // the handheld's name
  char path[48];  // a ROM's path on the card ("/flash/Built-in.bin": the one in the chip's own flash); empty for an app
  BoardApp app;
  uint8_t group;  // BoardGroup
};

constexpr int BOARD_GAMES_MAX = 34;  // the Tamagotchi app's limit: 32 ROMs and the two apps

// The group of a ROM: `title` is its handheld's name as the lists tag it, `head` the file's first 4 bytes. Digimon are told from
// the other classics by their first word (71 0B 87 05 in all three versions), or by "digimon" in the file name.
uint8_t boardGameGroup(const char *title, const char *path, const uint8_t head[4]);
// "Meets", "Classic", "Digimon".
const char *boardGroupName(uint8_t group);
// The rows of one view of a game list whose games have the groups `groupOf[0..n-1]`. With `open` = BOARD_GROUP_NONE: the top level,
// every game of no group, and each group as one row where its first game would be (a group with only one game lists that game
// instead). Otherwise the games of group `open`. A row is an index into the list, or -group for a group's row. Returns the count.
int boardGamesView(const uint8_t *groupOf, int n, uint8_t open, int16_t *rows, int max);
// How many games of the list are in `group` (as boardGamesView counts them).
int boardGroupSize(const uint8_t *groupOf, int n, uint8_t group);

// Fills `out` in the Tamagotchi app's order: the ROM in the chip's flash, the ROMs in / and /roms of the card, then the Smart and
// the Pix app where installed. Each game's `group` is set; boardGamesView turns the list into what is shown. The card must be mounted as SD (and held, where the app has a lock for it). Returns the count.
int boardGamesList(BoardGame *out, int max);

// Whether the app that plays `game` is on the chip.
bool boardGamesInstalled(const BoardGame &game);

// Makes `game` what the chip starts next: the app to start and, for a ROM, the Tamagotchi app's own note of which game (`prefs`
// is the "tama" namespace all three apps share). The caller saves its own game first and restarts after. False: nothing changed.
bool boardGamesStart(const BoardGame &game, Preferences &prefs);
