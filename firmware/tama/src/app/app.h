// Objects every module of the Tamagotchi app shares.
#pragma once
#include <Arduino.h>
#include <Preferences.h>

#include "../core/emu.h"
#include "layout.h"

extern Emu *E;             // the emulated handheld (also the Meets' picture and sound buffers)
extern Preferences prefs;  // NVS namespace "tama": per-game settings, last game, touch calibration

// The touch screen is switched off for now: no petting, no taps in the menus, no calibration step in the setup. The chip is put
// to sleep at boot. Set to true to bring all of it back (the code is all still here).
constexpr bool TOUCH_FEATURE = false;

// Stops with a message on the panel and on the serial port. Never returns.
[[noreturn]] void fatalScreen(const char *message);

// Wall-clock time (esp_timer microseconds) at which the emulated clock read zero. The main loop paces emulated time
// against it; anything that pauses the game (a menu, the petting scene) re-anchors it when it ends.
extern uint64_t emuT0Us;
inline void emuReanchorClock() {
  emuT0Us = esp_timer_get_time() - (uint64_t)(E->emu_secs * 1e6);
}
