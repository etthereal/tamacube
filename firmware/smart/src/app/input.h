// The Smart has one real button and a touch-sensitive screen split into four zones.
//   bit 0 bottom-right, bit 1 top-right, bit 2 top-left, bit 3 bottom-left (the Smart's key order), bit 4 the button.
// On the board the zones are the four quarters of the picture (touches that start on the black border don't count). Key A is the
// bottom-left zone, key B the bottom-right one, and key C is the button: the game sees it as soon as it goes down, and held alone
// for 2 s it opens the menu (as in the Tamagotchi app).
// A, B and C are the keys as the owner sees them, as in the Tamagotchi app: the panel is mounted turned round, so the board's own
// A and C pins swap places (and swap back when the screen direction is flipped in that app).
// A finger moving across the picture is one of the game's swipes, at any speed, wherever it started.
#pragma once
#include <Arduino.h>
#include <TamaBoard.h>
#include <board_menu.h>

constexpr unsigned INPUT_BUTTON = 16;
constexpr uint32_t INPUT_MENU_HOLD_MS = MENU_OPEN_HOLD_MS;  // 1.5 s, as in every app (board_menu.h)
constexpr unsigned INPUT_KEY_A = 1, INPUT_KEY_B = 2, INPUT_KEY_C = 4;

void inputBegin();     // reads the screen direction; call once before polling
int inputKeyCPin();    // the GPIO of key C as the owner sees it
void inputPoll();      // reads keys and touch; called from the renderer task many times a frame
unsigned inputMask();  // what the Smart's firmware should see
RawKeys inputKeys();   // the keys as they are now (the menu reads them here: only the renderer task talks to the key chips)
void inputInject(unsigned mask, uint32_t ms);  // testing: behave as if the game saw `mask` for `ms` milliseconds
// testing: behave as if these INPUT_KEY_ keys were held, or the panel touched at (x, y), for `ms` milliseconds
void inputSimulateKeys(unsigned keys, uint32_t ms);
void inputSimulateTouch(int x, int y, uint32_t ms);
void inputSimulateSwipe(int x0, int y0, int x1, int y1, uint32_t ms);  // testing: a finger moving from (x0, y0) to (x1, y1) in `ms`
