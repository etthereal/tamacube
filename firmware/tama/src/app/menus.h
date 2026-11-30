// The menu (hold C for 1.5 s): Game selection on top, then the per-game settings. Opens over the paused game.
#pragma once
#include <board_menu.h>

#include "lifecycle.h"

// Runs the menu until it is closed. Returns true when the owner picked another game (or the Smart app, or "reload");
// `request` then says which. Settings are saved as they change.
bool menuRun(SwitchRequest *request);

// Game selection by itself, over the game: the Smart and Pix apps' "Game selection" lands here. Same result as menuRun.
// openedFromSmart / openedFromPix: that app is shown as the game being played, and is where the list starts.
bool menuRunGameList(SwitchRequest *request, bool openedFromSmart = false, bool openedFromPix = false);

// The screen while there is no game to play (no card, or no ROM on it), instead of a dead end: an empty game list, from which B or holding C
// opens the menu. Returns after a few seconds so that the card is looked at again; true when another app's game was picked in the menu.
bool menuRunNoGame(SwitchRequest *request, bool cardReadable);

// "Load files via USB" chosen in the Meets / On, Smart or Pix app's menu (BOARD_USB_FROM_*, TamaBoard's board_games.h): this app runs
// the drive for it, before any game is loaded, and restarts into that app when it ends. Returns only when that app is not on the chip.
void menuRunUsbFor(uint8_t from);

// The dimmed game and the sheet over it, for other menus (the download menu). `full` draws it anew, else the part below the title is restored
// from a copy kept in PSRAM. menuCacheAcquire makes that copy if there is none: true if it did, which then goes to menuCacheRelease.
bool menuCacheAcquire();
bool menuCacheReady();
void menuCacheRelease(bool acquired);
void menuDrawPanel(uint16_t *canvas, bool full);
void menuPushPanel(uint16_t *canvas, bool full);
// A loading bar on the menu panel while something reads the card (shown only once it has taken 150 ms). Begin, then Step for each
// file or item passed (it draws at most every 50 ms), then End: true if it was shown (the panel is on the screen with `title`).
// `one` / `many` name what was found ("figure", "figures"); nullptr for no count. `expected`: what the last time passed, 0 if not known.
void menuLoadingBegin(uint16_t *canvas, const char *title, const char *line, const char *one, const char *many, int expected,
                      bool panelShown);
void menuLoadingStep(int seen, int found);
bool menuLoadingEnd();
void menuServiceSerial(const uint16_t *canvas);  // serial a / b / c press that key, C holds C (back), U dumps the canvas

// The keys of every list in the menus, the same in all three apps: TamaBoard's board_menu.h. These read this app's buttons.
void menuKeysBegin(MenuKeys *k);
uint8_t menuKeysPoll(MenuKeys *k);  // MENU_* bits: what the keys ask for on this pass
// Call every pass of the main loop: opens the menu once C has been held alone for 1.5 seconds. If the owner picks another
// game this saves and restarts into it (and does not return); otherwise it resumes the game. True if the menu was shown.
bool menuCheckHold();
// The Menu colour saved in Settings (board_menu_look.h): call once at the start, before anything draws a menu.
void menuLoadLook();
