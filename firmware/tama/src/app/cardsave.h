// The saved game of a classic (e0c6.cpp) or Tama-Go / Friends (tamago.cpp): on the card beside its ROM, kept the way the Epson games'
// snapshots are (snapshot.cpp): two slots, "<rom>.sav" and "<rom>.sav2", each with a header (a number that grows with every save and a
// checksum). A save goes into the slot that does not hold the newest good one, and loading takes the newest slot that checks out, so a
// save cut short (the battery, the card) leaves the one before it. Until 22 November the .sav was deleted and then written again, and a
// save cut short lost the game. A ".sav" from before then (the state alone, no header) still loads.
#pragma once
#include <Arduino.h>

// "<rom>.sav" (slot 0) or "<rom>.sav2" (slot 1).
void cardSavePath(const char *romPath, int slot, char *out, size_t size);

// Loads the newest saved game of this ROM that is whole and that `accept` takes (it puts the state into the core; it refuses one from
// another build). False: none, the game starts afresh. `size`: the state's size in this build. A save that exists but cannot be taken
// is kept as "<save>.old" (the one before it ".old2") so that the next save does not overwrite it.
bool cardSaveLoad(const char *romPath, uint32_t size, bool (*accept)(const uint8_t *state, uint32_t size));

// Saves the state into the slot that does not hold the newest good save. The slot written, or -1 if it could not be written whole.
int cardSaveWrite(const char *romPath, const uint8_t *state, uint32_t size);

// Deletes both slots. True if there was anything to delete.
bool cardSaveWipe(const char *romPath);
