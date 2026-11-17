// TamaSma Cards: the Smart's download cards, kept as files in /dlc_smart on the microSD card (tools/smart_cards.py copies them there).
// The menu puts one "into the slot": the game then finds it on its card port and installs the whole card itself, through its own
// Connect > TamaSma Card > Download. A card is 128 KB, 1 MB or 2 MB; it is read from the file 4 KB at a time as the game asks.
//
// The game writes to a real card when it downloads from it (this toy's id into the header: "THIS CARD: MAX 3 USES"). Here that
// write stays in memory: the file on the microSD card is never changed, so a card can be used as often as you like.
// The slot is empty again after a restart, a power off or a switch to the other app.
#pragma once
#include <Arduino.h>

constexpr const char *CARD_SLOT_FOLDER = "/dlc_smart";
constexpr int CARD_SLOT_MAX_FILES = 48, CARD_SLOT_NAME_BYTES = 48;

// The cards in the folder: their file names without ".bin", in alphabetical order. Returns how many (at most `max`).
int cardSlotScan(char (*names)[CARD_SLOT_NAME_BYTES], int max);

// Puts a card in (taking out the one that was there). False: `message` says why not, and the slot is empty.
bool cardSlotInsert(const char *name, char *message, size_t messageBytes);
void cardSlotRemove();
const char *cardSlotName();  // the card in the slot, "" when it is empty

// The microSD card is about to be restarted (romcache): the open card file goes with it, and is opened again when next read.
void cardSlotCardRestarting();

// Serial 'V': the slot and the folder; "V/name" puts a card in, "V-" takes it out.
void cardSlotConsole(const String &line);
