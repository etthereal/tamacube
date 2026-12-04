// ROMs on the microSD card.
//
// Any Tamagotchi .bin in the card's top folder (or /roms) is a game: the reset vector in the file says which handheld it
// is (ROM_PROFILES). A ROM is read into PSRAM as 64 KB granules through the same overlay table the flash games used for
// writes; erased granules all share one 0xFF page. The game's saves go back into the file.
//
// One ROM can also live in the chip's own "rom" partition (install.py --flash-rom), so a board without a card has a game. It
// is listed with the card's ROMs under FLASH_ROM_PATH and its saves go back into the partition.
#pragma once
#include <Arduino.h>

struct RomProfile {
  const char *device;  // name of the core's device profile (core/device.c)
  const char *title;   // shown in the menus
  uint32_t resetVector;
  uint32_t vectorOffset;  // where the vector table sits in the file
  uint8_t configRow;      // row of GAME_CONFIGS (game.h)
};
extern const RomProfile ROM_PROFILES[];
extern const int ROM_PROFILE_COUNT;

struct CardRom {
  char path[64];
  int8_t profile;  // index into ROM_PROFILES
  uint8_t group;   // BoardGroup (TamaBoard's board_games.h): the game list shows a family of two or more games as one row
  uint32_t build;  // a Meets / On image: the word that says which build it is (BOARD_MEETS_BUILD_OFFSET), else 0
};
constexpr int CARD_ROM_MAX = 32;
constexpr const char *FLASH_ROM_PATH = "/flash/Built-in.bin";  // not a file: the name of the game held in flash ("rom" partition, or the devkit's fixed space)
extern CardRom cardRoms[CARD_ROM_MAX];
extern int cardRomCount;
extern uint8_t cardPixFiles;  // which of the Pix app's game files the last cardScan saw (BOARD_PIX_* bits)

// Mounting. The card is only kept mounted while a game runs from it (the FAT buffers cost internal RAM otherwise).
bool cardMount();
void cardUnmount();

// Fills cardRoms with the flash ROM (if any) and every recognised .bin in "/" and "/roms". False when the card could not be read.
// What each file is, is remembered (path, size, time written), so only new or changed files are read. `progress`, if given, is
// called for every file the scan passes.
bool cardScan(void (*progress)(int filesSeen, int romsFound) = nullptr);
void cardForgetScan();  // the next scan reads every file again (a file on the card was written or deleted)

// Prints every file in "/", "/roms" and its folders as "[card]   path size" (serial J), recognised ROM or not.
void cardPrintFiles();

// The ROM at `path` is not there any more but one of the same file name is elsewhere on the card (moved into a folder of /roms,
// or between them): `path` becomes that one and true is returned.
bool cardFindMoved(char *path, size_t size);
// The running ROM (`path`, its card mounted) was moved from the top folder or /roms into a folder: the snapshot of it made there
// becomes its own, so it goes on exactly where it was.
void cardFollowMovedSnapshot(const char *path);

uint32_t romPathHash(const char *path);
void romLabelOf(const char *path, char *out, size_t size);  // "/roms/My Tama.bin" -> "My Tama"

// Reads the ROM (a card path or FLASH_ROM_PATH) into memory (E->ovl) and keeps its file open so the game's saves can be written back. Shows progress on
// the panel. On failure the reason is on the panel and false is returned.
bool romLoad(const char *path, int *profileOut);
bool romIsOpen();
void romClose();  // flushes and closes the file
// A Meets / On game's save area is loaded page by page (romcard.cpp): for such a granule E->ovl[g] is the shared blank page and this
// gives its sixteen 4 KB pages (nullptr = a blank page); nullptr for a granule held whole. Granules below this one are always whole.
constexpr int ROM_PAGED_FROM_GRANULE = 0x30;  // 3 MB: the Meets core's code searches (meets_fw.c) end here
uint8_t **romPagedGranule(int g);
// A big Meets / On game's pictures are not in memory but read in place from the chip's own spare flash (romcard.cpp): the stretch of
// addresses such granules' pointers lie in (both nullptr when none do). They must not be written through.
void romSpareBounds(const uint8_t **lo, const uint8_t **hi);

// True when the 4 KB page at `offset` of the stored ROM already holds exactly these bytes (nothing to write).
bool romPageMatches(size_t offset, const uint8_t *data);
// Writes one 4 KB page of the ROM image back to where it came from (the file on the card, or the flash). On the card: false when the
// card did not give the page back afterwards; the caller keeps the page marked as changed.
bool romWritePage(size_t offset, const uint8_t *data);
// Writes back one changed NOR page of the running Epson-core game. True if there was one and it was written.
bool romPersistStep();

// A card that stops answering while a game runs from it (romcard.cpp): saves wait in memory and go through once it answers again.
bool cardTrouble();  // the card does not answer, or a save has not reached it yet: the frame shows the card mark
// Is the card there to be used? While it is gone the slot is looked at every few seconds (`now`: at this call) and a card that came
// back is started again. `full`: the card library's own start is tried even when the quick look sees no card (it can take a second;
// once a minute it is tried anyway).
bool cardLook(bool now = false, bool full = false);
bool cardReadyForSave();                // cardLook for whoever has something to save: while the card is gone, that save is counted as waiting
void cardSaveFailed(const char *what);  // a save did not reach the card: the card is let go until it answers again
void cardSaveDone();                    // a save reached the card
bool cardSavePending();                 // a save has not reached the card yet
bool cardSaveWaits();                   // ... and the card answers again: save now
bool cardCheck();                       // is the card still there? One sector read from it; a card that is gone is let go
void cardCheckOnWake();                 // the screen just came on: cardCheck, and a card known to be gone is looked for now

// The web app's file browser (serial l, m, E and F/folder/,0; docs/SERIAL.md).
void cardListAll();   // every file and folder on the card: "[ls] dir <path>", "[ls] <bytes> <path>", "[ls] end: <n> files, <bytes> bytes"
void cardMoveFile();  // m/from,/to: renames or moves a file or folder

// Serial "F/path,bytes" + raw bytes: stores a file on the card. One '.' is sent back per 4 KB chunk (tool: tools/sdput.py).
void cardReceiveFile();

// Serial "f/path": sends a file back, a 4 KB piece per 'n' received, then its CRC (web page: web/). "E/path" deletes a file.
void cardSendFile();
void cardDeleteFile();
