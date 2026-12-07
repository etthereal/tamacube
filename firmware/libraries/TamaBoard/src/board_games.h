// The games this board can play, as the Tamagotchi app's "Game selection" lists them: for the Smart and Pix apps, so that their
// "Game selection" opens the same list at once, over their own game, instead of restarting into the Tamagotchi app to show it
// (the owner, 15 November: the same feel in every emulator). The Tamagotchi app keeps its own list (menus.cpp, romcard.cpp): the
// two must name the same games in the same order.
#pragma once

#include <Arduino.h>
#include <FS.h>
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
  BOARD_GROUP_SMART,       // the Smart app
  BOARD_GROUP_PIX,         // the Pix app's games: Pix Party, Pix
  BOARD_GROUP_COUNT
};

struct BoardGame {
  char name[24];    // the version's name inside its family's folder: "15th", "Fairy", "Pix Party"; the file's name where the version has none
  char full[24];    // ... and on a row of its own: "iD L 15th", "ON Fairy"
  char file[20];    // the ROM file's name without ".bin" (16 characters at most; a tamaemu save's ends in ".sav"); empty for an app
  char tag[12];     // the handheld's name as the Tamagotchi app titles it
  char build[8];    // a Meets / On image: its firmware version, "v046"; else empty
  char path[64];    // a ROM's path on the card ("/flash/Built-in.bin": the one in the chip's own flash); for a Pix game its file
  BoardApp app;
  uint8_t group;    // BoardGroup
  uint8_t folder;   // the card folder it is in (boardFolderOf), 0: the card's top folder or /roms itself
  uint8_t version;  // a Pix game: which one (the Pix app's "pxgame" choice), or BOARD_PIX_AS_LEFT
  uint8_t order;    // its place among its family's versions (boardGamesSort); BOARD_ORDER_LAST where the version has no name
};

constexpr int BOARD_GAMES_MAX = 34;  // the Tamagotchi app's limit: 32 ROMs and the two apps
constexpr uint32_t BOARD_MEETS_BUILD_OFFSET = 0x368;  // a Meets / On image: a word that differs in every build and survives patching
constexpr uint8_t BOARD_PIX_PARTY = 1, BOARD_PIX_V3 = 2;  // bits: which of the Pix app's game files the card holds
constexpr uint8_t BOARD_SMART_ROM = 4;  // and, in the same byte: the card holds the Smart's ROM (/smart.bin)
constexpr uint8_t BOARD_ORDER_LAST = 0xFF;
constexpr uint8_t BOARD_PIX_AS_LEFT = 0xFF;  // the Pix app starts the game it played last (neither file was seen on the card)

// The group of a ROM: `title` is its handheld's name as the Tamagotchi app titles it, `head` the file's first 4 bytes (or null),
// `build` the word at BOARD_MEETS_BUILD_OFFSET of a Meets / On image (0: not read). The On is told from the Meets by its build.
uint8_t boardGameGroup(const char *title, const char *path, const uint8_t head[4], uint32_t build = 0);
// Fills in everything the list says about a ROM of that group.
void boardGameFill(BoardGame *g, const char *title, const char *path, uint8_t group, uint32_t build);
// Which of the Pix app's game files and the Smart's ROM are on the card (BOARD_PIX_* bits, BOARD_SMART_ROM). The card must be mounted as SD.
uint8_t boardPixFiles();
// Appends the Smart and the Pix app's games where those apps are installed and `pixFiles` (boardPixFiles) says the card has the ROM:
// one row per Pix file, the Smart's row for /smart.bin. An app without its ROM has no row, like any other game (the owner, 30 November).
void boardGamesAddApps(BoardGame *out, int *count, int max, uint8_t pixFiles);
// Puts the games of each family in the order of its versions (iD L, iD L E, Spacey, 15th; Fairy, Magic, Pastel ...); games whose
// version has no name keep the card's order, after the others. Call once the list is complete, before boardGamesView.
void boardGamesSort(BoardGame *games, int n);
// A family's name: "iD L", "Meets", "ON" ...
const char *boardGroupName(uint8_t group);
// The rows of one view of a game list whose games are listed in the views `groupOf[0..n-1]` (boardGameView). With `open` = 0: the
// top level, the families in BoardGroup's order, each as one row (a family with only one game lists that game instead), the card's
// folders among them (see above), the games of no family before the Smart. A family: its games. A card folder: its folders, then
// its games. A row is an index into the list, or -view for a family's or folder's row. Returns the count.
int boardGamesView(const uint8_t *groupOf, int n, uint8_t open, int16_t *rows, int max);
// How many games of the list are in view `group`, its folders' included (as boardGamesView counts them).
int boardGroupSize(const uint8_t *groupOf, int n, uint8_t group);
// What row `row` of a view says: a family's name and "3 versions >", a folder's and "4 games >", or a game's name (short inside its
// family's folder, its full name in a card folder) and, small, where another row reads the same, its firmware version (two Meets
// Magic: "v031", "v046") or, the same build twice, its file; or its handheld where the version has no name of its own.
void boardGamesRowText(const BoardGame *games, int n, int16_t row, uint8_t open, char *name, size_t nameSize, char *tag, size_t tagSize);

// Fills `out` in the Tamagotchi app's order: the ROM in the chip's flash, the ROMs in / and /roms of the card, then the Smart and
// the Pix app where installed. Each game's `group` is set; boardGamesView turns the list into what is shown. The card must be mounted as SD (and held, where the app has a lock for it). Returns the count.
// `progress`, if given, is called after every .bin file on the card is looked at (the Smart and Pix apps' loading bar).
int boardGamesList(BoardGame *out, int max, void (*progress)(int filesSeen, int gamesFound) = nullptr);

// ---- the card's own folders ----------------------------------------------------------------------------------------------------
// The owner, 18 November: "let the user choose their folder structure". Every folder in /roms (and in its folders, three deep) is a
// row of the list, opened like a family: what is on the card is what is shown, the families above only sort the ROMs left loose in
// / and /roms. An empty folder is not shown; a folder with one game shows that game, as a family of one does. A folder named as
// a family ("Meets", "Plus Color") stands where that family would; any other comes after the families, in the card's order.
//
// A view is what the list shows: 0 the top level, a BoardGroup a family's games, BOARD_VIEW_FOLDER + n card folder n. A row
// is a game's index, or -view for a family's or folder's row. boardGamesView and its friends take each game's view
// (boardGameView) where they took its group.
constexpr int BOARD_FOLDERS_MAX = 16;   // more folders than this: the games of the others count as their parent's
constexpr int BOARD_FOLDER_DEPTH = 3;   // /roms/a/b/c; anything deeper is not looked into
constexpr uint8_t BOARD_VIEW_FOLDER = 0x40;

// A game's file: "<name>.bin", or "<name>.bin.sav". The second is a tamaemu save: that emulator leaves the ".bin" as it was and keeps
// the game's whole flash, with the saved game in it, in a copy beside it. The board runs such a copy like any ".bin" and saves into it,
// so the same file goes back and forth. Only for the games that keep their save in their flash (told by their reset vector); the
// Tama-Go, the Friends and the classics keep theirs in "<name>.sav" (the Tamagotchi app's cardsave.h), a different file name.
// The length of that ending in `name`: 4, 8, or 0 for any other file.
size_t boardRomEnding(const char *name);

// Calls `onFile` for every file in the card's top folder, in /roms and in /roms's folders (BOARD_FOLDER_DEPTH deep), noting each
// folder of /roms as it goes (the folders noted before are forgotten). `onFile` returns false to stop. The card must be mounted as SD.
// `onlyEnding` (".bin"): only files whose names end so are opened and given to `onFile` (opening is the slow part); nullptr: all.
// With ".bin" the tamaemu saves (boardRomEnding) are given too.
void boardScanCard(bool (*onFile)(File &f, void *context), void *context, const char *onlyEnding = nullptr);
#define BOARD_SD_MOUNT "/sd"  // where SD.begin mounts the card (its default): the scan reads folders through it
// The card folder `path` is in: 1.. as boardScanCard noted them; 0 for the top folder, /roms, or a folder that is not noted.
uint8_t boardFolderOf(const char *path);
int boardFolderCount();
// Where a game is listed: its card folder's view, else its family.
uint8_t boardGameView(const BoardGame &g);
// A view's title ("Plus Color", the folder's own name), the view that holds it (back), and whether a game listed in `gameView`
// is inside view `view` (itself or one of its folders).
const char *boardViewName(uint8_t view);
uint8_t boardViewParent(uint8_t view);
bool boardViewHolds(uint8_t view, uint8_t gameView);
// A new card (no /roms yet): makes /roms and a folder for each family, ready for ROMs to be dropped in. The card must be mounted as SD.
void boardMakeRomFolders();

// ---- game pictures ---------------------------------------------------------------------------------------------------------------
// The owner, 18 November: the game list shows the chosen game's picture beside the rows, an empty frame ("No picture. Play it once.") where there is none,
// and "once the game launches, when it saves a screenshot gets added here". Only real pictures: the game's own screen as the
// emulator drew it (no drawn art: "no ai art in my cool ass app"). Kept on the card in one folder, BOARD_PREVIEW_FOLDER (the owner,
// 22 November; they were beside the games' files before, and the card scan moves any left there into it), as "<game>.prv":
// "TPV1", width and height (16 bits each), then that many RGB565 pixels.
constexpr int BOARD_PREVIEW_SIZE = 128;  // stored and shown 128 x 128
#define BOARD_PREVIEW_FOLDER "/previews"
// Where `romPath`'s picture is kept: "/meets.bin" -> "/previews/meets.prv", "/roms/Meets/on.bin" -> "/previews/Meets_on.prv" (a game's
// folders inside /roms become part of the name); the ROM in the chip's flash: "/previews/Built-in.prv".
void boardPreviewPathOf(const char *romPath, char *out, size_t size);
// The same for a game of the list (the Smart: "/previews/smart.prv"; a Pix game: named after its file).
void boardPreviewPath(const BoardGame &g, char *out, size_t size);
// Stores `image` (w x h RGB565, scaled to BOARD_PREVIEW_SIZE square) as `romPath`'s picture. The card must be mounted as SD.
bool boardPreviewSave(const char *romPath, const uint16_t *image, int w, int h);
// Reads game `g`'s picture into `image` (BOARD_PREVIEW_SIZE square). False: it has none yet. The card must be mounted as SD.
bool boardPreviewLoad(const BoardGame &g, uint16_t *image);
// False when the last boardScanCard saw no picture for `g`: the list shows the empty frame without opening a file. True when it
// saw one, or cannot tell (no scan yet, or it stopped early).
bool boardPreviewMaybe(const BoardGame &g);

// Whether the app that plays `game` is on the chip.
bool boardGamesInstalled(const BoardGame &game);

// ---- "Load files via USB" from the apps that have no USB drive of their own ---------------------------------------------------------
// Only the Tamagotchi app has the drive (its usbdrive.cpp: the USB library takes internal RAM the Meets / On app needs, and the Smart
// and Pix apps have no room to spare either). The other apps' menus have the same row (the owner, 28 November): they save their game,
// leave a note of who asked (the NVS key below, in the "tama" namespace all the apps share) and restart into the Tamagotchi app, which
// runs the drive before it loads any game and then restarts into the app that asked.
enum BoardUsbFrom : uint8_t { BOARD_USB_FROM_NONE, BOARD_USB_FROM_SMART, BOARD_USB_FROM_PIX, BOARD_USB_FROM_MEETS };
constexpr const char *BOARD_USB_FROM_KEY = "usbfrom";
// The asking app: notes itself and makes the Tamagotchi app what the chip starts next. The caller has saved its game and restarts
// after. False (nothing changed): the Tamagotchi app is not on the chip.
bool boardUsbHandOver(Preferences &prefs, uint8_t from);
// The Tamagotchi app: makes the app that asked what the chip starts next. False (nothing changed): it is not on the chip.
bool boardUsbHandBack(uint8_t from);

// Makes `game` what the chip starts next: the app to start and, for a ROM, the Tamagotchi app's own note of which game, for a Pix
// game the Pix app's (`prefs` is the "tama" namespace all three apps share). The caller saves its own game first and restarts after. False: nothing changed.
bool boardGamesStart(const BoardGame &game, Preferences &prefs);
