// The 4U's store NFC points (the readers in shops that start an event when the toy is held to one), on the board: a finger on the
// screen is the toy held to a point.
#pragma once
#include <Arduino.h>

// From the main loop of the Epson games. Does nothing for a game that is not a 4U or 4U+.
void storePointPoll();
