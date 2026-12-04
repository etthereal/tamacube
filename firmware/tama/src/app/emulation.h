// The emulation of the Epson-based handhelds (Plus Color, iD L family, P's, 4U): paces emulated time against the wall
// clock and runs the CPU, the peripherals, the board link, saves, and the housekeeping that goes with them.
#pragma once
#include <Arduino.h>

// Sets up what depends on the loaded game after the core has started: link driver, idle detection, polling-loop
// skipping, game configuration. Also used for the Meets, which borrows the LCD and tone buffers of Emu.
void emulationBegin();

// One pass of the main loop for an Epson-core game.
void emulationLoop();

// Writes one changed page of the running game's ROM back to the card. True if there was one to write.
bool emulationPersistStep();

// Calls a ROM function once the CPU is idle (serial 'k').
void emulationQueueCall(uint32_t function, uint32_t argument);
bool emulationCallPending();

// ---- diagnostics (serial) -------------------------------------------------------------------------------------------------
void emulationPrintLinkReport();   // 'Q': link, audio and render health
void emulationPrintIrByteLog();    // 'I': UART IR byte timeline
void emulationPrintIrPulseLog();   // 'R': IR pulse log
void emulationPsSpinToggle();      // part of serial 's' (spin skipping on/off)
void emulationToggleKeyLead();        // the 4U: the game may run ahead of real time after a key press, off / on (serial '>')
void emulationToggleLinkTrace();   // '+': link timeline every 250 ms
void emulationCycleIrShortcuts();  // 'G': the two IR fast paths
void emulationCycleRecordSearch();  // 'E': the P's and the 4U's record search native / verify / off
void emulationCycleFlashWrites();   // '@': the firmware's flash writes native / verify / off
