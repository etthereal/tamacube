// When the game goes to sleep the board does too: panel and speaker off, CPU slow, and on battery light sleep between the game's
// checks on the pet (twice a second). An alert from the game or a press of key C brings everything back. Nothing is frozen: the pet's
// needs go on as they do on the toy.
#pragma once
#include <Arduino.h>

// Call every pass of the loop. saveBusy: the card or flash is being written, so the chip must not nap yet.
void powerStep(bool saveBusy);
uint32_t powerAsleepSeconds();  // time spent with the game asleep since boot
uint32_t powerNapSeconds();     // the part of that spent in light sleep
