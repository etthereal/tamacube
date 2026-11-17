// Which Pix this app is playing. The core runs any dump of the same toy hardware (Sonix SNC7320); the card may hold more than one,
// each a game of its own: its flash image (where the toy keeps its save), its resume state and its clocks. The choice is kept in NVS
// ("pxgame") and read once at start, before the card is opened; changing it (the menu's "Pix version" row) saves the running game
// and restarts into the other.
//   0  Pix Party  /pix_party.bin  /pix.sav     NVS keys as they always were ("pxclk", ...): the owner's game from before there were two
//   1  Pix        /pix_v3.bin     /pix_v3.sav  the same keys with a "3" after them
#pragma once
#include <Arduino.h>

struct PixGame {
  const char *name;        // for the menu
  const char *romPath;     // the flash image on the card, 8 MB
  const char *resumePath;  // the state the app goes on from (resume.cpp)
  const char *keyTail;     // what this game's NVS keys end in
};

void gameBegin();                       // reads the choice; before pixFlashBegin
const PixGame &game();                  // the one being played
int gameIndex();
int gameCount();
const PixGame &gameAt(int index);
void gameChoose(int index);             // kept for the next start (the caller saves the running game and restarts)
const char *gameKey(const char *base);  // an NVS key of the game being played: base and its tail (good until four more calls)
