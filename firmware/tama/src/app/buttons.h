// The three keys A, B, C (plus keys "pressed" over the serial port for testing).
//
// Physical layout: the panel is mounted rotated 180 degrees, so the keys' left/right order on the glass is mirrored
// compared to the silkscreen. Everything in the app uses the order the owner sees: A = left, B = middle (power key),
// C = right.
#pragma once
#include <Arduino.h>

enum : uint8_t { KEY_A = 1, KEY_B = 2, KEY_C = 4 };

// Call after the screen direction changed: A and C swap places when the panel is turned the other way up.
void buttonsReloadRotation();

// The keys held down right now (physical, as the owner sees them).
uint8_t buttonsRead();

// Serial test input: behave as if `mask` were held for `ms` milliseconds.
void buttonsInject(uint8_t mask, uint32_t ms);
bool buttonsInjecting();  // an injected press is still running

// Physical OR injected. What the menus and the game see.
uint8_t buttonsNow();

// ---- what the emulated handheld sees ------------------------------------------------------------------------------
// A short tap can start and end between two emulation ticks, so every press is also latched until the game has seen it.

// Reads the keys. Returns true when they changed; `pressed` receives the keys that just went down.
bool buttonsPoll(uint8_t *pressed);
uint8_t buttonsHeld();
// millis() of the last time any key was down (physical or injected); 0 if none since boot.
uint32_t buttonsLastActivityMs();
bool buttonsIdle();  // nothing held and nothing waiting to be seen by the game
// Something other than a key was used just now (a tap on the screen that a game takes): the screen stays lit as after a key.
void buttonsNoteActivity();
// Held keys plus the ones tapped since the last call (which are then forgotten): given to the game once per tick.
uint8_t buttonsForGame();
// Forgets everything held or latched (after a menu, so the key that closed it does not reach the game).
void buttonsClear();
// These keys are not seen (by the game, or by the hold that opens the menu) until they have been let go: the menu closes while
// C is still held, and holding on must not reopen it.
void buttonsSwallowUntilReleased(uint8_t mask);
