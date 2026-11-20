// The keys of every menu in every app (Tamagotchi, Smart, Pix), so that they all work the same: the owner, 19 November, "All menus
// should be standard". A moves down (and repeats while it is held), B chooses, a short press of C moves up, and C held for
// MENU_BACK_HOLD_MS goes back. A key still held from the screen before counts only once it has been let go and pressed again.
//
// Serial test input is the same in every app too: '~' holds C long enough to open the menu over the game, and inside a menu
// a / b / c press that key, C holds C (back) and U sends the canvas ("[ui]#" and 480 x 480 RGB565). Keys sent this way reach the
// menus only, never the game.
#pragma once
#include <Arduino.h>

enum : uint8_t { MENU_KEY_A = 1, MENU_KEY_B = 2, MENU_KEY_C = 4 };              // the keys, as bits
enum : uint8_t { MENU_DOWN = 1, MENU_UP = 2, MENU_CHOOSE = 4, MENU_BACK = 8 };  // what they ask for
constexpr uint32_t MENU_BACK_HOLD_MS = 2000;  // as long as the hold that opens the menu (the owner, 20 November); it acts the moment 2 s is reached
constexpr uint32_t MENU_SERIAL_KEY_MS = 150;   // a serial a / b / c
constexpr uint32_t MENU_SERIAL_OPEN_MS = 3500;  // a serial '~': longer than the 2 s hold that opens the menu

struct MenuKeys {
  uint8_t previous;
  bool upArmed;  // C went down in this list: letting go is "up", holding on is "back"
  uint32_t downSince, downRepeatedAt, upSince;
};
// `keys`: the MENU_KEY_* bits down now.
void menuKeysBeginWith(MenuKeys *k, uint8_t keys);
uint8_t menuKeysPollWith(MenuKeys *k, uint8_t keys);  // MENU_* bits: what the keys ask for on this pass

// One row up or down in a list of `count` rows, wrapping at the ends.
inline int menuStep(int selected, uint8_t events, int count) {
  if (count <= 0)
    return selected;
  return (events & MENU_DOWN) ? (selected + 1) % count : (events & MENU_UP) ? (selected + count - 1) % count : selected;
}

// The line under a list; `choose` is what B does there ("choose", "change", "install" ...).
void menuKeysHintText(char *out, size_t size, const char *choose, const char *back = "back");

// Serial test keys for apps without an injector of their own (the Smart and Pix apps): what was sent shows in menuSerialKeys().
void menuSerialInject(uint8_t keys, uint32_t ms);
uint8_t menuSerialKeys();  // the MENU_KEY_* bits a serial key is holding down now
// One byte read inside a menu: a / b / c / C as above. True if it was one of them ('U' is the caller's: it has the canvas).
bool menuSerialKey(int ch);
