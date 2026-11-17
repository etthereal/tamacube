// Fast-forwarding the firmware's busy-wait loops.
//
// The firmware waits for interrupt-driven flags in tiny polling loops, for example
//     head: ld.w r4,[r5] ; cmp r4,0 ; jreq head          (3 cycles per iteration)
// Interpreting those at full speed is the main source of slowness. When the flag is still unset at a tick boundary, the
// loop is fast-forwarded to the next tick instead (only an interrupt can end it, and those are accepted right after).
// The loop addresses are per firmware, so they are looked up (or verified by their code bytes) when a game starts.
#pragma once
#include <Arduino.h>

// Finds the polling loops of the game that was just loaded.
void spinwaitInit();

// Called once per tick. `linkFast`: an IR link is moving data, whose loops are handled by core/linkff.h instead.
void spinwaitSkip(bool linkFast);

// Serial test switch.
void spinwaitToggle();
