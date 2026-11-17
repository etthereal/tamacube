// Power saving. Emulation is paced by wall time, so once it has caught up there is nothing to do until the next tick:
//  1. the CPU is given back for about a millisecond (the idle task halts it),
//  2. when the measured load stays low the CPU runs at 80 MHz instead of 240 MHz,
//  3. on battery, with the handheld's screen off, a low load and no sound due, the chip light-sleeps in 50 ms slices (the
//     emulated clock catches up after each wake, so alarms and attention calls still happen; A and C wake it at once, B
//     is read from the power chip on every wake).
// None of this happens while a link session needs the radio or tight timing.
#pragma once
#include <Arduino.h>

// Call at the end of every main-loop pass of an Epson-core game.
void powerSaveTick();

// Serial 'j': allow light sleep for 40 s even on USB power (the USB port may drop while it naps).
void powerAllowSleepOnUsb();

// Serial 'u': the totals kept while on battery.
void powerPrintLog();
