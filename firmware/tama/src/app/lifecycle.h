// Things that end or interrupt a play session: switching to another ROM or to the Smart app, restarting, powering off,
// and coming back from a menu. Each one first saves the game (state snapshot and the ROM's changed flash pages).
#pragma once
#include <Arduino.h>

enum SwitchKind : uint8_t {
  SWITCH_NONE,
  SWITCH_ROM,     // another ROM on the card
  SWITCH_RELOAD,  // the running ROM picked again: in a game the menu just closes (menuRun); lifecycleSwitch would restart it and drop its saved game
  SWITCH_SMART,   // the Tamagotchi Smart app, the second program on the chip (app1)
  SWITCH_PIX      // the Tamagotchi Pix app, the third (app2)
};
struct SwitchRequest {
  SwitchKind kind;
  char path[64];
};

// Is the Smart app installed in the chip's second app slot (app1)?
bool smartAppInstalled();
// Is the Pix app installed in the third app slot (app2)?
bool pixAppInstalled();

// The Meets / On has a program of its own on the chip (app3, ../flavor.h). Is this program the one that plays a ROM of that kind?
bool lifecyclePlaysHere(bool meetsRom);
// Restarts into the program that does, which then loads the same ROM (the NVS key "sdpath" names it); `title` is for its loading
// screen. Comes back only when that program is not installed. Call it before anything of the ROM is loaded and with its file closed.
void lifecycleHandOver(bool meetsRom, const char *title);

// Saves, then restarts into the requested game or app. Does not return.
[[noreturn]] void lifecycleSwitch(const SwitchRequest &request);

// A pick from the game list shown at start-up, before any game is loaded: the Smart or Pix app (also C, back to where the list
// was opened from) restarts into it (does not return);
// another ROM becomes the one loaded next; the last game played (SWITCH_RELOAD there) just resumes, its saved game kept.
void lifecycleBootPick(const SwitchRequest &request);

// Back to the game exactly where it was, after a menu.
void lifecycleResume();

// Saves and restarts into the same game. Does not return.
[[noreturn]] void lifecycleRestart();

// Saves, then the power chip cuts all power; a short press of B wakes the board and the game resumes. With USB plugged in
// the chip may stay powered; it then deep-sleeps and A or C wake it. Does not return.
[[noreturn]] void lifecyclePowerOff();

// "Load files via USB" (the menu): saves the running game, closes its card file and turns the card into a USB drive. False (nothing
// changed): no card.
bool lifecycleDriveBegin();
// Leaving it: the USB port back to serial, then a restart into the same game, as it was. Does not return.
[[noreturn]] void lifecycleDriveEnd(const char *why);  // why: what ended it ("C", "ejected"), kept for the next start
// The drive is run for another app, which asked for it in its own menu and saved its own game (BOARD_USB_FROM_*, TamaBoard's
// board_games.h): nothing of this app's is saved, and every restart from now on goes into that app. False: it is not on the chip.
bool lifecycleDriveFor(uint8_t from);
// The Meets / On app's side of that: saves the game and restarts into the Tamagotchi app, which runs the drive and comes back here.
// Returns only when the Tamagotchi app is not on the chip (nothing was changed).
void lifecycleDriveHandOver();
