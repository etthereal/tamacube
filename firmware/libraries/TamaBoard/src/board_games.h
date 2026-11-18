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

// Families of the game list: a family with two or more games on the board is one row, opened like a folder (the owner, 18 November:
// "every single bin is its own menu"). The order here is the order of the list's top level.
enum BoardGroup : uint8_t {
  BOARD_GROUP_NONE,        // a game of no family (Tama-Go, Friends): a row of its own, after the families
  BOARD_GROUP_IDL,         // iD L, iD L E, Spacey, 15th
  BOARD_GROUP_ID,          // iD, Melody
  BOARD_GROUP_4U,          // 4U, 4U+
  BOARD_GROUP_PLUS_COLOR,  // Plus Color, Hexagontchi
  BOARD_GROUP_PS,
  BOARD_GROUP_MEETS,       // the Japanese Meets: Fairy, Magic, Pastel, Sanrio, Fantasy, Sweets (and builds not known by name)
  BOARD_GROUP_ON,          // the English On: Fairy, Magic, Wonder Garden (the Meets' hardware and core)
  BOARD_GROUP_CLASSIC,     // the first-generation handhelds: P1, P2, Yasashii, Angel ...
  BOARD_GROUP_DIGIMON,     // Digimon V1-V3 (the same chip as the classics)
  BOARD_GROUP_SMART,       // the Smart app
  BOARD_GROUP_PIX,         // the Pix app's games: Pix Party, Pix
  BOARD_GROUP_COUNT
};

struct BoardGame {
  char name[24];    // the version's name inside its family's folder: "15th", "Fairy", "Pix Party"; the file's name where the version has none
  char full[24];    // ... and on a row of its own: "iD L 15th", "ON Fairy"
  char file[20];    // the ROM file's name without ".bin" (16 characters at most); empty for an app
  char tag[12];     // the handheld's name as the Tamagotchi app titles it
  char build[8];    // a Meets / On image: its firmware version, "v046"; else empty
  char path[48];    // a ROM's path on the card ("/flash/Built-in.bin": the one in the chip's own flash); for a Pix game its file
  BoardApp app;
  uint8_t group;    // BoardGroup
  uint8_t version;  // a Pix game: which one (the Pix app's "pxgame" choice), or BOARD_PIX_AS_LEFT
  uint8_t order;    // its place among its family's versions (boardGamesSort); BOARD_ORDER_LAST where the version has no name
};

constexpr int BOARD_GAMES_MAX = 34;  // the Tamagotchi app's limit: 32 ROMs and the two apps
constexpr uint32_t BOARD_MEETS_BUILD_OFFSET = 0x368;  // a Meets / On image: a word that differs in every build and survives patching
constexpr uint8_t BOARD_PIX_PARTY = 1, BOARD_PIX_V3 = 2;  // bits: which of the Pix app's game files the card holds
constexpr uint8_t BOARD_ORDER_LAST = 0xFF;
constexpr uint8_t BOARD_PIX_AS_LEFT = 0xFF;  // the Pix app starts the game it played last (neither file was seen on the card)

// The group of a ROM: `title` is its handheld's name as the Tamagotchi app titles it, `head` the file's first 4 bytes (or null),
// `build` the word at BOARD_MEETS_BUILD_OFFSET of a Meets / On image (0: not read). Digimon are told from the other classics by
// their first word (71 0B 87 05 in all three versions), or by "digimon" in the file name; the On from the Meets by its build.
uint8_t boardGameGroup(const char *title, const char *path, const uint8_t head[4], uint32_t build = 0);
// Fills in everything the list says about a ROM of that group.
void boardGameFill(BoardGame *g, const char *title, const char *path, uint8_t group, uint32_t build);
// Which Pix game files are on the card (BOARD_PIX_* bits). The card must be mounted as SD.
uint8_t boardPixFiles();
// Appends the Smart app and the Pix app's games (one per file in `pixFiles`; one "Pix" if none) where those apps are installed.
void boardGamesAddApps(BoardGame *out, int *count, int max, uint8_t pixFiles);
// Puts the games of each family in the order of its versions (iD L, iD L E, Spacey, 15th; Fairy, Magic, Pastel ...); games whose
// version has no name keep the card's order, after the others. Call once the list is complete, before boardGamesView.
void boardGamesSort(BoardGame *games, int n);
// A family's name: "iD L", "Meets", "ON" ...
const char *boardGroupName(uint8_t group);
// The rows of one view of a game list whose games have the groups `groupOf[0..n-1]`. With `open` = BOARD_GROUP_NONE: the top level,
// the families in BoardGroup's order, each as one row (a family with only one game lists that game instead), the games of no family
// before the Smart. Otherwise the games of group `open`. A row is an index into the list, or -group for a family's row. Returns the count.
int boardGamesView(const uint8_t *groupOf, int n, uint8_t open, int16_t *rows, int max);
// How many games of the list are in `group` (as boardGamesView counts them).
int boardGroupSize(const uint8_t *groupOf, int n, uint8_t group);
// What row `row` of a view says: a family's name and "3 versions >", or a game's name (short inside its folder, `open` set) and,
// small, where another row reads the same, its firmware version (two Meets Magic: "v031", "v046") or, the same build twice, its
// file; or its handheld where the version has no name of its own.
void boardGamesRowText(const BoardGame *games, int n, int16_t row, uint8_t open, char *name, size_t nameSize, char *tag, size_t tagSize);

// Fills `out` in the Tamagotchi app's order: the ROM in the chip's flash, the ROMs in / and /roms of the card, then the Smart and
// the Pix app where installed. Each game's `group` is set; boardGamesView turns the list into what is shown. The card must be mounted as SD (and held, where the app has a lock for it). Returns the count.
int boardGamesList(BoardGame *out, int max);

// Whether the app that plays `game` is on the chip.
bool boardGamesInstalled(const BoardGame &game);

// Makes `game` what the chip starts next: the app to start and, for a ROM, the Tamagotchi app's own note of which game, for a Pix
// game the Pix app's (`prefs` is the "tama" namespace all three apps share). The caller saves its own game first and restarts after. False: nothing changed.
bool boardGamesStart(const BoardGame &game, Preferences &prefs);
