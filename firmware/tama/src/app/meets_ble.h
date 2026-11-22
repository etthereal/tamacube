#pragma once

// The Meets / On's Bluetooth module, played by the board's own Bluetooth LE radio.
//
// The game talks to a module on an SPI port (src/meets/meets_module.h). Here the module's side becomes real: when the game switches
// advertising on, the board advertises under the name the game gave it ("TMGC_meets") with the module's service (FFF0: FFF1 notifies,
// FFF2 is written); a central that connects (the phone app in its day, the PC program MyMeets now) is reported to the game, and data
// passes both ways unchanged. The radio is only on while the game uses its module (the menu's APP: VISIT / DOWNLOAD).

#include <stdint.h>

#include "../flavor.h"

struct MeetsCore;

#if TAMA_HAS_MEETS_BLUETOOTH
void meetsBleAttach(MeetsCore *core);  // gives the core its module; call once, before the core runs
void meetsBleTick(uint32_t ms);        // call from the loop that runs the core
bool meetsBleBusy();                   // advertising or connected: the chip must not light-sleep
void meetsBleSelfTest(int rounds);     // serial R: the radio on and off by itself, memory printed each round
#else  // no radio in this build: the game's module port reads 0, the game finds nobody and gives up
static inline void meetsBleAttach(MeetsCore *) {}
static inline void meetsBleTick(uint32_t) {}
static inline bool meetsBleBusy() { return false; }
static inline void meetsBleSelfTest(int) {}
#endif
