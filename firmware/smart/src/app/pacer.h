// Pacing: the emulated chip's clock is held to real time at a speed factor (1.0 = the real chip). When the emulation cannot keep
// up the factor drops a little at a time (animations and sound then run slower, with sound at a correspondingly lower pitch,
// instead of stuttering); when there is time to spare it climbs back to 1.0.
#pragma once
#include <Arduino.h>

// Runs the emulation up to "now" in a bounded slice, or rests when it is ahead. While the menu has the panel it only waits.
void pacerStep(bool menuOpen);

double pacerSpeedFactor();
