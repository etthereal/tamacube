// The Smart's 16 MB firmware image is a file on the microSD card (/smart.bin). The emulator reads it 4 KB at a time through a
// cache in PSRAM; the pages the game changes (its saves) are written back to the file when it has been quiet for a while.
//
// Without that file the image can come from the chip's own "smartrom" partition (install.py --flash-smart): every page compressed
// on its own, because 16 MB would not fit, and the changed pages kept uncompressed in a save area behind them. When the card
// gets a /smart.bin later, the game saved in flash is copied into it once at start-up, so the pet moves to the card with the ROM.
#pragma once
#include <Arduino.h>

enum class RomStatus { Ready, NoCard, FileMissing };

// Mounts the card and opens /smart.bin, else opens the ROM in flash. NoCard / FileMissing: neither is there.
RomStatus romCacheBegin();

// The ROM is the card's /smart.bin (not the copy in flash).
bool romCacheOnCard();

// The renderer task never evicts a page (it could pull one out from under the CPU).
void romCacheSetRendererTask(TaskHandle_t task);

// Writes one changed page back to the card or flash. True if there was one (call again for the next).
bool romCacheSaveStep();
void romCacheSaveAll();  // everything that is dirty (before switching off or switching apps)
bool romCacheDirty();    // any page waiting to be saved
void romCacheStress(int rounds, int perRound);  // diagnostics (serial 'Z'): re-saves cached pages unchanged and reads others, timed
void romCacheRestartCard();  // diagnostics (serial 'C'): restarts the card as a failed read or save does, and reports it
bool romCacheFailed();   // the card stopped answering and did not come back: the game must stop, nothing more is saved

// A card with no file system the board can read (exFAT, as large cards come) gets FAT32: anything on it is erased. Leaves a good card
// as it is and mounted. Only for a card the game is not running from.
bool romCacheFormatCard();

// The card is shared by the emulation, the renderer and the save writer: file uploads hold this too.
void romCacheLock();
void romCacheUnlock();

struct RomCacheStats {
  int pages;
  uint32_t loads, evicts, loadMs;
};
RomCacheStats romCacheStats();
