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
constexpr uint32_t MENU_BACK_HOLD_MS = 1200;  // the owner, 20 November (2 s first, then 1.2); it acts the moment it is reached, C still held
constexpr uint32_t MENU_OPEN_HOLD_MS = 1500;  // C held alone this long over a game opens the menu, in every app (the owner, 30 November; was 2 s)
constexpr uint32_t MENU_SERIAL_KEY_MS = 150;   // a serial a / b / c
constexpr uint32_t MENU_SERIAL_OPEN_MS = 3500;  // a serial '~': longer than the hold that opens the menu (MENU_OPEN_HOLD_MS)

struct MenuKeys {
  uint8_t previous;
  bool upArmed;  // C went down in this list: letting go is "up", holding on is "back"
  uint32_t downSince, downRepeatedAt, upSince;
};
// `keys`: the MENU_KEY_* bits down now.
void menuKeysBeginWith(MenuKeys *k, uint8_t keys);
uint8_t menuKeysPollWith(MenuKeys *k, uint8_t keys);  // MENU_* bits: what the keys ask for on this pass

// While C is held in a menu: how full the C key's box is (board_menu_look.h draws it), 0 to 1. menuKeysPollWith keeps it: what the
// hold for "back" has reached, or after an early let-go the level going down again; menuKeysBeginWith clears it (a new screen). The
// box shows only once C has been held MENU_HOLD_SHOW_MS (a tap for "up" never shows it). The owner, 30 November.
constexpr uint32_t MENU_HOLD_SHOW_MS = 150;
constexpr uint32_t MENU_HOLD_DRAIN_MS = 1000;  // let go early: a full box empties in this long
inline float menuBackHoldFill = 0;
void menuHoldReset();
// One pass: `heldMs` of `holdMs` reached (0 while C is up). True when the level changed enough to draw again.
bool menuHoldStep(uint32_t heldMs, uint32_t holdMs, uint32_t nowMs);
// Each app: draws the C key's corner of the menu shown again and pushes it (board_menu_look.h: menuLookCKeyRedraw). Called by
// menuKeysPollWith when the level changes. Without one (a weak default here) the box simply never shows.
void menuHoldRedraw();

// ---- the menus' screen timer ---------------------------------------------------------------------------------------------------------
// A menu left with no key pressed dims after MENU_DIM_AFTER_MS and goes dark after MENU_DARK_AFTER_MS, in every app (the owner,
// 5 December). menuKeysPollWith keeps the time; the key that brings the screen back only does that, nothing in the menu. A new
// screen (menuKeysBeginWith) starts at full brightness.
constexpr uint32_t MENU_DIM_AFTER_MS = 30000, MENU_DARK_AFTER_MS = 60000;
constexpr int MENU_DIM_PERCENT = 35, MENU_DIM_FLOOR = 20;  // of the chosen brightness, never below this panel level (0-255)
enum : uint8_t { MENU_SCREEN_FULL = 0, MENU_SCREEN_DIM = 1, MENU_SCREEN_DARK = 2 };
inline uint8_t menuScreenLevel = MENU_SCREEN_FULL;
// The panel brightness for the level now, from the app's chosen brightness (0-255).
inline uint8_t menuScreenBrightness(int full) {
  if (menuScreenLevel == MENU_SCREEN_DARK)
    return 0;
  if (menuScreenLevel == MENU_SCREEN_DIM) {
    const int dim = full * MENU_DIM_PERCENT / 100;
    return (uint8_t)(dim > MENU_DIM_FLOOR ? dim : full < MENU_DIM_FLOOR ? full : MENU_DIM_FLOOR);
  }
  return (uint8_t)full;
}
// Each app: sets the panel to menuScreenBrightness(its brightness). Called when the level changes. Without one (a weak default here)
// the screen simply stays as it is.
void menuScreenApply();
void menuScreenWake();  // full brightness again, and the time counted from now: a menu closing, a game starting

// One row up or down in a list of `count` rows, wrapping at the ends.
inline int menuStep(int selected, uint8_t events, int count) {
  if (count <= 0)
    return selected;
  return (events & MENU_DOWN) ? (selected + 1) % count : (events & MENU_UP) ? (selected + count - 1) % count : selected;
}

// Where the three keys sit under the 480-wide picture (A the owner's left key, B the middle, C the right): each app draws its key hints
// centred on these, so a word stands over the key that does it. MENU_KEY_LINE: from that line down to "hold: back".
constexpr int MENU_KEY_A_X = 110, MENU_KEY_B_X = 240, MENU_KEY_C_X = 370, MENU_KEY_LINE = 22;

// Serial test keys for apps without an injector of their own (the Smart and Pix apps): what was sent shows in menuSerialKeys().
void menuSerialInject(uint8_t keys, uint32_t ms);
uint8_t menuSerialKeys();  // the MENU_KEY_* bits a serial key is holding down now
// One byte read inside a menu: a / b / c / C as above. True if it was one of them ('U' is the caller's: it has the canvas).
bool menuSerialKey(int ch);

// ---- the Menu colour -----------------------------------------------------------------------------------------------------------------
// RGB565 from 8-bit parts: the formula of every app's uiRgb (ui.h), here so that nothing below needs an app's ui.h.
constexpr uint16_t boardRgb(int r, int g, int b) {
  return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}
// The one colour: the selection, marks and loading bars. Settings > Menu colour picks it (the owner, 29 November: the first seven from the
// mock-ups, 2 December: Lime as the eighth); egg yellow, the owner's pick of 24 November, is the default. All are light, so the text on them stays black. Kept in NVS
// under MENU_ACCENT_KEY in the "tama" namespace every app shares: one choice for all four apps. Each app calls menuLookSetAccent with
// the saved number once at its start.
struct MenuAccentPreset {
  const char *name;
  uint16_t colour;
};
inline constexpr MenuAccentPreset MENU_ACCENTS[] = {
    {"Egg yellow", boardRgb(255, 212, 71)}, {"Pink", boardRgb(255, 143, 200)},  {"Mint", boardRgb(127, 230, 180)}, {"Sky blue", boardRgb(110, 200, 255)},
    {"Lavender", boardRgb(187, 166, 255)},  {"Orange", boardRgb(255, 160, 64)}, {"White", boardRgb(242, 242, 242)},
    {"Lime", boardRgb(190, 232, 90)}};  // the eighth (the owner, 2 December: eight make a 2 x 4 grid), last so the saved numbers stay
inline constexpr int MENU_ACCENT_COUNT = (int)(sizeof MENU_ACCENTS / sizeof MENU_ACCENTS[0]);
inline constexpr const char *MENU_ACCENT_KEY = "mcol";
inline uint8_t menuAccentIndex = 0;
inline uint16_t MENU_ACCENT = MENU_ACCENTS[0].colour;
inline bool menuAccentKnown = false;  // an app has set it, or menuAccentEnsureLoaded has read it
inline void menuLookSetAccent(int index) {
  menuAccentIndex = (uint8_t)(index >= 0 && index < MENU_ACCENT_COUNT ? index : 0);
  MENU_ACCENT = MENU_ACCENTS[menuAccentIndex].colour;
  menuAccentKnown = true;
}
// Reads the saved choice unless it is known already: the loading screen (board_loading.h) comes up before the Smart and Pix apps
// read their settings, and its bar is drawn in this colour.
void menuAccentEnsureLoaded();
inline const char *menuLookAccentName() {
  return MENU_ACCENTS[menuAccentIndex].name;
}
