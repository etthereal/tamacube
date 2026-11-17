// The Pix's 8 MB flash image is a file on the microSD card, /pix_party.bin (the owner's dump; the toy saves inside it, where the toy
// keeps its saves). The core reads it 4 KB at a time through this cache (PixHost.flash_page), and the pages the toy changes are
// written back into the file: the same job as the Smart app's page cache (firmware/smart/src/app/romcache.cpp), with its lessons:
//  * One file handle, opened "r+" once: every save through it (a second handle per save cost internal RAM on the Smart).
//  * A failed read or write restarts the card and tries again; if it still fails, the cache says so (pixFlashFailed) and nothing more is
//    read or written. A page that cannot be read is answered "no page", so the core stops at it instead of running filler as code.
//  * Before the first write after the card was mounted (at start or after a restart of the card) the page is read back from the file
//    and compared with what was read or written last. If the file changed under the board (another card, or the file replaced from a
//    PC), nothing is written into it: an older game never goes over a newer one (pixFlashFileChanged).
//  * The toy erases and programs its settings (0x7FC000..0x7FFFFF) at every power-down, about every 25 s without input, mostly
//    with the same bytes: a page whose checksum matches what the file holds is not written.
//
// The cache is one block of PSRAM taken at start-up, a fixed number of 4 KB slots. The 256 pages the core runs its main code from
// (flash 0x11000..0x110FFF, the window at 0x10000000) stay once loaded; any other clean page can be dropped for another one, through
// pix_flash_forget(). A page the toy changed stays until it is written back.
//
// Everything here runs on the loop task, the one that runs the core: pix_flash_* may only be called from there. The one exception is
// the read-ahead of the main code at start-up, which runs on the other processor core between pixFlashBegin and pixFlashLoaded.
#pragma once
#include <Arduino.h>

#include "game.h"

#define PIX_ROM_PATH (game().romPath)  // /pix_party.bin, or the other game's file (game.h)
constexpr uint32_t PIX_ROM_BYTES = 0x800000;  // 8 MB

enum class PixRomStatus { Ready, NoCard, FileMissing, WrongSize, NoMemory };

// Mounts the card (HSPI: the display's bus is FSPI), opens /pix_party.bin "r+" and takes the slots. Ready: the toy can start.
// It also starts reading the main code ahead, on the other processor core. Nothing else here may be called until pixFlashLoaded.
PixRomStatus pixFlashBegin(int slots);
void pixFlashLoaded();  // waits for the read-ahead to end (also right when pixFlashBegin did not answer Ready)
// The read-ahead also brings in the pages the game used the last times (not only the main code), so that a screen's first opening
// does not wait for the card. This keeps that list (NVS, by game) for the next start; call it when the toy is off or being left.
void pixFlashRemember();
const char *pixFlashStatusText(PixRomStatus status);  // a line for the panel

uint8_t *pixFlashPage(void *ctx, uint32_t n);  // PixHost.flash_page

// Writes back up to `maxPages` of the pages the toy changed (all when maxPages < 0). Returns how many are still waiting.
int pixFlashWriteBack(int maxPages);
// True when the toy's changes should be written now: some are waiting and the toy has not written for `quietMs`, or the toy is off.
bool pixFlashWriteDue(uint32_t quietMs);
bool pixFlashFailed();       // the card stopped answering and did not come back: the toy must stop
bool pixFlashFileChanged();  // the file on the card is not the one the board was running: nothing is written any more

// For /pix.sav (resume.cpp): a checksum of the toy's settings pages as the file holds them now.
uint32_t pixFlashSettingsCrc();

void pixFlashLock();  // the card: the page cache, the camera pictures and /pix.sav share it
void pixFlashUnlock();
void pixFlashCardReport(); // serial c: the card's size, how full it is, and what is in its top folder
void pixFlashCardTouch();  // the power survey: one real read from the card
void pixFlashCardRest();   // the power survey: ten idle bytes clocked with the card deselected, so it can drop to its standby
void pixFlashRestartCard(const char *why);  // diagnostics: a card restart, as a failed read or write does

// The whole card over USB (tools/cardcopy.py; pix.ino has the serial letters and the hold that keeps the toy still meanwhile).
bool pixFlashCardThere();                              // false: the cache never started, nothing below may be called
void pixFlashCardList();                               // serial l: every file and folder
void pixFlashCardSend(const char *path, bool crcOnly); // serial O / o: a file to the PC, or only its size and checksum
void pixFlashCardEject();                              // serial E: lets go of the card so that it can be taken out
bool pixFlashCardMount();                              // serial m: starts the card in the slot; true if the game's image is open again

struct PixFlashStats {
  int slots, cached, resident;
  uint32_t loads, loadMs, evictions, writes, skipped, remounts;
};
PixFlashStats pixFlashStats();
