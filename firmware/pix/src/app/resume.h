// The Pix goes on where it was after an app switch or the menu's Power off, as the Smart does with /smart.sav: the machine's state
// (pix_state_save: the CPU, the hardware, the program RAM and every RAM page in use) goes to /pix.sav on the card, next to
// /pix_party.bin; the next start loads it once and deletes it. A power cut without either starts the toy from its flash, as the real
// toy starts after its batteries were out (it shows CONTINUE / RESET ALL when it had not switched itself off cleanly).
// The file starts with a small header of the board's: the checksum of the toy's settings pages in /pix_party.bin when the state was
// saved. If the file on the card has other settings now (it was replaced or played elsewhere), the state is not used: it belongs to
// another game and would write old memory over it.
#pragma once
#include <Arduino.h>

#include "game.h"
#define RESUME_PATH (game().resumePath)  // /pix.sav, or the other game's (game.h)

// Writes every changed flash page back, then the state. True if both went to the card. Call between frames (loop task).
bool resumeSave();

// Right after pix_init(): loads /pix.sav if there is one for this ROM and these saves, and deletes it in any case.
// 1 = the toy goes on from it; 0 = there was none or it was not used (nothing changed); -1 = it broke half-way: pix_init() again.
int resumeLoad();

// The toy goes on here after all (the switch failed): the state just saved would soon be out of date.
void resumeDrop();
