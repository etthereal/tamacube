// The Pix has three touch buttons under its screen, A B C (left, middle, right), and a shutter button on top.
// On the board:
//   * the touch screen is three zones side by side, the full height of the panel: left third A, middle third B, right third C (the toy's
//     own screen is not a touch screen, so the whole glass can be its buttons);
//   * key A is the toy's A and key B (the power key) its B, as the Smart app's A and B are its two bottom zones;
//   * key C is the shutter, the toy's one real button, as C is the Smart's one button: the toy sees it as soon as it goes down, and held
//     alone for 2 s it opens the menu (as in the Tamagotchi and Smart apps).
//   * all three of the toy's buttons at once (the toy heals a sick pet that way): two fingers on the screen in two different zones
//     (the touch chip sees two fingers at most), or the board's three keys held together (key C is then the toy's C, not the shutter).
//   * while the toy is switched off the touch chip sleeps, to save the cell: key A, B or C wakes the toy, a touch does not.
// A quick tap acts at once: a zone or key is held for the toy from the moment the finger or key goes down, and kept up for at least
// INPUT_TAP_MS so the toy (which looks at its buttons now and then, the shutter three times in a row) does not miss it.
// A, B and C are the keys as the owner sees them: the panel is mounted turned round, so the board's own A and C pins swap places (and
// swap back when the screen direction is flipped in the Tamagotchi app).
#pragma once
#include <Arduino.h>
#include <TamaBoard.h>
#include <board_menu.h>

constexpr uint32_t INPUT_MENU_HOLD_MS = MENU_OPEN_HOLD_MS;  // 1.5 s, as in every app (board_menu.h)
constexpr uint32_t INPUT_TAP_MS = 150;

void inputBegin();     // reads the screen direction; call once before polling
void inputPoll();      // reads keys and touch; called from the renderer task many times a frame
uint32_t inputPolls();  // how many times so far: one more means the keys have been read since
// The touch chip awake or asleep (it sleeps while the toy is switched off: the keys wake the toy, not the glass). From the renderer
// task only, as inputPoll(): the two talk to the same chip.
void inputTouchOn(bool on);
unsigned inputMask();
// The same buttons as they are down right now, with no minimum press and also while a menu is open (when inputMask() keeps them from
// the toy): for a list of the board's own that is worked with the toy's buttons (download.cpp).
unsigned inputRawMask();
int inputTakeColourTap();  // a colour dot tapped since the last call (screen.h: 0..4), else -1; such a touch is no button  // what the toy should see: PIX_KEY_* bits (core.h)
RawKeys inputKeys();   // the keys as they are now (the menu reads them here: only the renderer task talks to the key chips)
int inputZoneAt(int x);  // the PIX_KEY_ of the touch zone at panel column x
