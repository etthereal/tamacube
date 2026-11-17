// P's, iD L (also 15th and Princess Spacey), iD (also Melody) and 4U downloads on the card: a download is a small JPEG with a "TAMAGO" record after the image. Installing one copies that record into
// the first empty slot of the game's store for its type, in the ROM image, and the game's normal saving writes it back to the file.
// The store map and the routing are from tamaemu's tools/dlc.c (maragotchi, GPL-3.0). P's Connection Play recipes and stamp cards have no
// known store, and iD L Happy Mail is switched off there as well, so they are refused. tamaemu has iD L letters off too; one was installed and
// seen in the game's Mailbox on 2026-11-01.
//
// On the card: /dlc (P's), /dlc_idl (iD L), /dlc_id (iD) or /dlc_4u (4U and 4U+: the record alone, as .bin, so no picture), holding <category>/<item>.jpg, a VDP pierce as VDP Pierces/<pack>/<parts>.jpg, and names.txt
// ("<crc32>\t<name>" per record) to name what is already installed. tools/dlc_card.py writes all of it.
#pragma once
#include <Arduino.h>

enum DlcStore { DLC_MEALS, DLC_SNACKS, DLC_CLOTHING, DLC_ACCESSORIES, DLC_ITEMS, DLC_WALLPAPERS, DLC_GAMES, DLC_DESTINATIONS, DLC_RECIPES, DLC_DAILY_ITEMS, DLC_LETTERS, DLC_BACKDROPS, DLC_DECORATIONS, DLC_COUPONS, DLC_BINGO, DLC_GASHAPON, DLC_CHARACTERS, DLC_STORE_COUNT };
constexpr int DLC_MAX_PARTS = 4;  // a VDP pierce: one destination and its recipes

bool dlcAvailable();  // a ROM with downloads running from the card, and its folder on the card
const char *dlcStoreName(int store);
int dlcStoreSlots(int store);
int dlcStoreUsed(int store);
bool dlcSlotUsed(int store, int slot);

// Installs all these files or none of them. False with the reason in `message`; true when they are in, or were already.
bool dlcInstallFiles(const char *const *paths, int count, char *message, size_t messageSize);
bool dlcFilesInstalled(const char *const *paths, int count);  // every one of these is already in its store
bool dlcRemoveSlot(int store, int slot);                      // erases one slot

// The name of what is in a slot, from /dlc/names.txt. False when it did not come from the card: `out` then has the record's own name.
bool dlcSlotName(int store, int slot, char *out, size_t size);
void dlcForgetNames();  // frees what dlcSlotName loaded

// Serial test commands.
void dlcInstallFile(const char *path);  // prints the outcome
void dlcPrintStores();                  // every store: how full it is and what is in each slot
