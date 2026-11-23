// Saved games: the whole emulator state (a few hundred KB, zero-run compressed) in the "state" flash partition.
//
// Every ROM on the card gets its own place of two slots in the partition. A save is written one 4 KB flash operation per
// call so the emulation never stalls for more than a few milliseconds; a slot only counts once its header is written, which
// happens last, so a power cut in the middle just leaves the older slot as the newest valid one.
#pragma once
#include <Arduino.h>

// Finds the "state" partition. False when the partition table is wrong (nothing can be saved then).
bool snapshotInit();

// Chooses the place for the ROM with this path hash, registering it (and wiping the place) the first time it is seen.
// Four ROMs have a place at a time; a fifth takes over the oldest registration.
void snapshotSelectGame(uint32_t pathHash);
bool snapshotRenameGame(uint32_t fromHash, uint32_t toHash);  // a ROM moved on the card keeps its place; false: no place to take over
void snapshotForgetGame(uint32_t pathHash);  // a ROM that keeps no snapshot (the Meets) gives its place up

// Restores the newest valid slot into *E. False when there is none (a cold start follows).
bool snapshotLoad();

void snapshotBegin();  // starts writing a new slot; does nothing when a write is already running
void snapshotStep();   // does the next flash operation of a running write
bool snapshotBusy();
void snapshotWipe();  // forgets this ROM's saved game

// Begin + step until the write has finished or `timeoutMs` has passed (used before a restart or power-off).
void snapshotSaveBlocking(uint32_t timeoutMs);
