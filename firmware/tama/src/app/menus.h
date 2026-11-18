// The menu (hold C for 2 s): Game selection on top, then the per-game settings. Opens over the paused game.
#pragma once
#include "lifecycle.h"

// Runs the menu until it is closed. Returns true when the owner picked another game (or the Smart app, or "reload");
// `request` then says which. Settings are saved as they change.
bool menuRun(SwitchRequest *request);

// Game selection by itself, over the game: the Smart and Pix apps' "Game selection" lands here. Same result as menuRun.
// openedFromSmart / openedFromPix: that app is shown as the game being played, and is where the list starts.
bool menuRunGameList(SwitchRequest *request, bool openedFromSmart = false, bool openedFromPix = false);

// The dimmed game and the panel, for other menus (the download menu). `full` draws it anew, else the part below the title is restored
// from a copy kept in PSRAM. menuCacheAcquire makes that copy if there is none: true if it did, which then goes to menuCacheRelease.
bool menuCacheAcquire();
bool menuCacheReady();
void menuCacheRelease(bool acquired);
void menuDrawPanel(uint16_t *canvas, bool full);
void menuPushPanel(uint16_t *canvas, bool full);
void menuServiceSerial(const uint16_t *canvas);  // serial a / b / c press that key, C holds C (back), U dumps the canvas

// The keys of every list in the menus: A moves down (and repeats while it is held), a short press of C moves up, B chooses, and C held
// for MENU_BACK_HOLD_MS goes back. A key still held from the screen before counts only once it has been let go and pressed again.
enum : uint8_t { MENU_DOWN = 1, MENU_UP = 2, MENU_CHOOSE = 4, MENU_BACK = 8 };
constexpr uint32_t MENU_BACK_HOLD_MS = 600;
struct MenuKeys {
  uint8_t previous;
  bool upArmed;  // C went down in this list: letting go is "up", holding on is "back"
  uint32_t downSince, downRepeatedAt, upSince;
};
void menuKeysBegin(MenuKeys *k);
uint8_t menuKeysPoll(MenuKeys *k);  // MENU_* bits: what the keys ask for on this pass
// One row up or down in a list of `count` rows, wrapping at the ends.
inline int menuStep(int selected, uint8_t events, int count) {
  if (count <= 0)
    return selected;
  return (events & MENU_DOWN) ? (selected + 1) % count : (events & MENU_UP) ? (selected + count - 1) % count : selected;
}
// The line under a list; `choose` is what B does there ("choose", "change", "install" ...).
void menuKeysHint(int y, const char *choose, const char *back = "back");

// Call every pass of the main loop: opens the menu once C has been held alone for 2 seconds. If the owner picks another
// game this saves and restarts into it (and does not return); otherwise it resumes the game. True if the menu was shown.
bool menuCheckHold();
