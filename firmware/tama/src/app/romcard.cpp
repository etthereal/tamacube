#include "romcard.h"

#include <SD.h>
#include <dirent.h>
#include <sys/stat.h>
#include <SPI.h>
#include <board_games.h>
#include <board_loading.h>
#include <esp_heap_caps.h>
#include <esp_partition.h>
#include <esp_rom_crc.h>
#include <esp_flash.h>
#include <spi_flash_mmap.h>
#ifdef TAMA_BOARD_DEVKIT
#include <esp_flash.h>
#endif

#include "app.h"
#include "core_exports.h"
#include "display.h"
#include "dlc_menu.h"
#include "e0c6.h"
#include "game.h"
#include "lifecycle.h"
#include "snapshot.h"
#include "tamago.h"
#include "cardlabel.h"

// Which handheld a ROM file is: its reset vector, read from the file's vector table.
const RomProfile ROM_PROFILES[] = {
    {"ps", "P's", 0x024FDFE6u, 0x400000, 2},
    {"idl", "iD L", 0x024CA8FEu, 0x400000, 1},  // Japanese
    {"idl", "iD L E", 0x024CAA72u, 0x400000, 1},  // English
    {"idl-15", "iD L 15th", 0x024BD18Au, 0x400000, 4},
    {"idl-spacey", "Spacey", 0x024C14F6u, 0x400000, 4},
    {"id", "iD", 0x00C907FAu, 0, 4},
    {"id-melody", "iD Melody", 0x00C939EAu, 0, 4},
    {"4u", "4U+", 0x024F6256u, 0x400000, 4},
    {"4u-plain", "4U", 0x024C680Au, 0x400000, 4},
    {"plus-color", "Plus Color", 0x00C2F0ECu, 0, 0},
    {"plus-color-hexa", "Hexagontchi", 0x00C4215Eu, 0, 0},
    // "SPII": the GeneralPlus firmware image header. The Meets has an ARM chip and its own core (meets_glue.cpp).
    {"meets", "Meets", 0x49495053u, 0, CONFIG_MEETS},
    // The Tama-Go's ROM is recognised by its size and vectors instead (identify()): resetVector 0 never matches.
    {"tamago", "Tama-Go", 0, 0, CONFIG_TAMAGO},
    {"friends", "Friends", 0, 0, CONFIG_TAMAGO},   // also recognised by size and vectors (tamago.cpp), as the Tama-Go
    // The first-generation handhelds (P1, P2, Yasashii ...; not the Digimon): 12 / 16 KB of 12-bit words, recognised by size and content (e0c6.cpp).
    {"e0c6", "Classic", 0, 0, CONFIG_E0C6},
    // One more 8 MB dump with the iD L's memory map (booted on the PC with the "idl" device; sleep/link addresses of that profile are unchecked for them).
    {"idl", "iD", 0x024CA942u, 0x400000, 1},          // iD v43, 2010-02-25
};
const int ROM_PROFILE_COUNT = sizeof ROM_PROFILES / sizeof ROM_PROFILES[0];

CardRom cardRoms[CARD_ROM_MAX];
int cardRomCount = 0;
uint8_t cardPixFiles = 0;

static SPIClass cardSpi(HSPI);  // NOT FSPI: the display's quad-SPI bus is SPI2 (FSPI); ending it killed the screen
constexpr uint32_t CARD_CLOCK_HZ = 20000000;
constexpr int GRANULES = 128;  // a 8 MB image in 64 KB granules
constexpr size_t NOR_PAGE = 4096;
constexpr size_t MIN_FLAT_ROM_SIZE = 0x100000;    // an image with its vector table at offset 0 is at least 1 MB
constexpr size_t MIN_OFFSET_ROM_SIZE = 0x400010;  // ... and with the table at 0x400000 a little more than 4 MB
constexpr int MESSAGE_MS = 3000;
constexpr esp_partition_subtype_t ROM_SUBTYPE = (esp_partition_subtype_t)0x42;

static File romFile;
static bool romOpened = false;
static bool romInFlash = false;  // the open ROM is the "rom" partition: no file, and the card is not mounted for it
static char romOpenPath[64] = "";
static size_t romOpenSize = 0;  // the open file's size: a card that is put back must hold the same file

// ---- a card that stopped answering (pulled out, or hung) -------------------------------------------------------------------------
// Until 4 December a write that did not arrive was logged and counted as done: the page (or the classic game's save) was marked as
// saved, the game went on from memory, and everything since was gone at the next restart, with nothing on the screen. Now a write
// counts only once the card has given it back. One that fails keeps what it was saving marked as unsaved and lets the card go; the
// frame shows the card mark (battery_meter.cpp), the slot is looked at every CARD_LOOK_MS, and a card that answers is started again
// with the game's file, after which the waiting saves go through. A card that is gone is also noticed when the screen comes on
// (cardCheckOnWake). While all is well the only cost is that check: one sector read each time the screen comes on.
constexpr uint32_t CARD_LOOK_MS = 4000;    // how often the slot is looked at (cardAnswers: about a millisecond)
constexpr uint32_t CARD_RETRY_MS = 20000;  // after a card that answered could not be started: such a try can take a second
constexpr uint32_t CARD_FULL_MS = 60000;   // how often the card library's own start is tried whatever the quick look says (it has
                                           // not been seen with a card on this board: a look that misses a card must not be the end)
constexpr uint32_t CARD_AGAIN_MS = 60000;  // a card that answers but does not take the save (full?): tried this often, not every look
static bool cardDown = false;     // the card does not answer: let go, nothing is written until it has been started again
static bool savePending = false;  // a save did not reach the card, and none has gone through since
static uint8_t failedInRow = 0;   // saves that failed since the last one that arrived
static uint32_t cardLookAtMs = 0, cardFullAtMs = 0;
static uint8_t pageScratch[NOR_PAGE];  // a page read back from the card (romPageMatches), a sector (cardCheckOnWake)

static const esp_partition_t *flashRomPartition() {
  return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ROM_SUBTYPE, "rom");
}

// True while the running game keeps the card mounted.
static bool cardHeldByRom() {
  return romOpened && !romInFlash;
}

// The card's name for a PC (cardlabel.h): looked at on the first mount after start-up, before any file is open. Report only until it has
// been checked on a real card: COM6, 30 November: FAT32 at sector 16384, "bootfs" in the boot sector and entry 0 of the top folder.
constexpr bool CARD_LABEL_RENAME = true;

static bool cardAnswers();

// (While the game's card is known to be gone, a quick look first: whoever else wants the card, a menu's picture or a border, would
// stop for up to a second at an empty slot.)
bool cardMount() {
  if (cardDown && !cardAnswers())
    return false;
  cardSpi.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  if (!SD.begin(SD_CS, cardSpi, CARD_CLOCK_HZ)) {
    cardSpi.end();
    return false;
  }
  static bool labelLooked = false;
  if (!labelLooked) {
    labelLooked = true;
    if (cardLabelCheck(CARD_LABEL_RENAME)) {  // renamed: mounted again, so nothing keeps the old sectors
      SD.end();
      if (!SD.begin(SD_CS, cardSpi, CARD_CLOCK_HZ)) {
        cardSpi.end();
        return false;
      }
    }
  }
  return true;
}

void cardUnmount() {
  SD.end();
  cardSpi.end();
}

bool cardTrouble() {
  return cardHeldByRom() && (cardDown || savePending);
}

// The card stopped answering: its file and the card are let go (a file that failed once fails for good), until cardLook
// starts it again.
static void cardLetGo() {
  romFile.close();
  cardUnmount();
  cardDown = true;
  cardLookAtMs = millis() + CARD_LOOK_MS;
  cardFullAtMs = millis() + CARD_FULL_MS;
}

void cardSaveFailed(const char *what) {
  if (!cardHeldByRom())
    return;
  if (!savePending)
    Serial.printf("[card] %s did not reach the card: it waits in memory until the card answers\n", what);
  savePending = true;
  if (cardDown)
    return;
  cardLetGo();
  if (failedInRow)  // it was started again and still did not take the save: not a card that is gone, so not at every look
    cardLookAtMs = millis() + CARD_AGAIN_MS;
  if (failedInRow < 255)
    failedInRow++;
}

bool cardSaveWaits() {
  return cardHeldByRom() && savePending && !cardDown;
}

void cardSaveDone() {
  if (savePending)
    Serial.println("[card] saving works again");
  savePending = false;
  failedInRow = 0;
}

// Is a card in the slot? The SD reset command by hand: a card answers "idle" (1), an empty slot nothing. The card library takes up to
// a second to give up on an empty slot, which would freeze the game at every look.
static bool cardAnswers() {
  static const uint8_t RESET[6] = {0x40, 0, 0, 0, 0, 0x95};
  cardSpi.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  pinMode(SD_CS, OUTPUT);
  digitalWrite(SD_CS, HIGH);
  cardSpi.beginTransaction(SPISettings(400000, MSBFIRST, SPI_MODE0));
  for (int i = 0; i < 20; i++)
    cardSpi.transfer(0xFF);  // the clocks a card wants after it gets power
  uint8_t answer = 0xFF;
  for (int attempt = 0; attempt < 2 && answer != 0x01; attempt++) {  // a card fresh in the slot may miss the first
    digitalWrite(SD_CS, LOW);
    cardSpi.writeBytes(RESET, sizeof RESET);
    answer = 0xFF;
    for (int i = 0; i < 9 && (answer & 0x80); i++)
      answer = cardSpi.transfer(0xFF);
    digitalWrite(SD_CS, HIGH);
    cardSpi.transfer(0xFF);
  }
  cardSpi.endTransaction();
  cardSpi.end();
  return answer == 0x01;
}

// Starts the card again and opens the running game's file on it. False (and nothing mounted) when the card cannot be started, or
// does not hold that file at its size: another card.
static bool cardRestart() {
  cardDown = false;  // (for cardMount: no quick look, this is the try itself)
  const bool mounted = cardMount();
  cardDown = true;
  if (!mounted)
    return false;
  romFile = SD.open(romOpenPath, "r+");
  if (romFile && romFile.size() == romOpenSize)
    return true;
  Serial.printf("[card] a card answers, but %s is not on it as it was: nothing is written to it\n", romOpenPath);
  romFile.close();
  cardUnmount();
  return false;
}

bool cardLook(bool now, bool full) {
  if (!cardHeldByRom() || !cardDown)
    return true;
  if (!now && (int32_t)(millis() - cardLookAtMs) < 0)
    return false;
  cardLookAtMs = millis() + CARD_LOOK_MS;
  if (!full && (int32_t)(millis() - cardFullAtMs) < 0 && !cardAnswers())
    return false;
  cardFullAtMs = millis() + CARD_FULL_MS;
  if (!cardRestart()) {
    cardLookAtMs = millis() + CARD_RETRY_MS;
    return false;
  }
  cardDown = false;
  Serial.println("[card] the card answers again");
  return true;
}

bool cardReadyForSave() {
  if (cardLook())
    return true;
  savePending = true;  // whoever asks has something to save
  return false;
}

bool cardSavePending() {
  return cardHeldByRom() && savePending;
}

bool cardCheck() {
  if (!cardHeldByRom())
    return true;
  if (cardDown)
    return cardLook();
  // one sector from the card itself (the file layer would answer from what it remembers)
  if (SD.cardType() != CARD_NONE && SD.readRAW(pageScratch, 0))
    return true;
  Serial.println("[card] the card does not answer: saves wait in memory until it does");
  cardLetGo();
  return false;
}

void cardCheckOnWake() {
  if (cardHeldByRom() && cardDown)
    cardLook(true);  // known to be gone: the owner may just have put it back
  else
    cardCheck();
}

uint32_t romPathHash(const char *path) {
  uint32_t h = 2166136261u;
  while (*path)
    h = (h ^ (uint8_t)*path++) * 16777619u;
  return h ? h : 1;
}

void romLabelOf(const char *path, char *out, size_t size) {
  const char *base = strrchr(path, '/');
  base = base ? base + 1 : path;
  const size_t ending = boardRomEnding(base);  // (".bin", or a tamaemu save's ".bin.sav": board_games.h)
  size_t length = strlen(base) - ending;
  if (length >= size)
    length = size - 1;
  memcpy(out, base, length);
  out[length] = 0;
  if (ending == 8)  // "My Tama.bin.sav" -> "My Tama.sav": not the name of the ".bin" beside it
    strlcat(out, ".sav", size);
}

// Which ROM_PROFILES row an Epson or Meets image of `size` bytes is, from its two possible reset vectors; -1 if none.
static int identifyVectors(size_t size, uint32_t vectorAtStart, uint32_t vectorAt4M) {
  for (int i = 0; i < ROM_PROFILE_COUNT; i++) {
    const RomProfile &p = ROM_PROFILES[i];
    if (!p.resetVector)
      continue;
    const bool offset = p.vectorOffset != 0;
    if (p.resetVector == (offset ? vectorAt4M : vectorAtStart) &&
        size >= (offset ? MIN_OFFSET_ROM_SIZE : MIN_FLAT_ROM_SIZE)) {
      return i;
    }
  }
  return -1;
}

// Which ROM_PROFILES row this file is, or -1. `byVectorOnly`: a tamaemu save (".bin.sav") is a game only where the saved game is part
// of the flash image, and those are the games told by their reset vector.
static int identify(File &f, bool byVectorOnly) {
  uint32_t vectorAtStart = 0, vectorAt4M = 0;
  const size_t size = f.size();
  if (size >= 4) {
    f.seek(0);
    f.read((uint8_t *)&vectorAtStart, 4);
  }
  if (size >= 0x400004) {
    f.seek(0x400000);
    f.read((uint8_t *)&vectorAt4M, 4);
  }
  if (byVectorOnly)
    return identifyVectors(size, vectorAtStart, vectorAt4M);
  if (tamagoLooksLikeRom(f, size)) {
    const char *device = tamagoIsFriendsRom(f, size) ? "friends" : "tamago";
    for (int i = 0; i < ROM_PROFILE_COUNT; i++) {
      if (!strcmp(ROM_PROFILES[i].device, device))
        return i;
    }
  }
  if (e0c6LooksLikeRom(f, size)) {
    for (int i = 0; i < ROM_PROFILE_COUNT; i++) {
      if (!strcmp(ROM_PROFILES[i].device, "e0c6"))
        return i;
    }
  }
  return identifyVectors(size, vectorAtStart, vectorAt4M);
}

#ifndef TAMA_BOARD_DEVKIT
// Which ROM_PROFILES row the "rom" partition holds, or -1. It has no file size: what follows the ROM is erased, as in a
// file's unused granules.
static int identifyFlashRom(const esp_partition_t *p) {
  uint32_t vectorAtStart = 0, vectorAt4M = 0;
  if (!p || esp_partition_read(p, 0, &vectorAtStart, 4) != ESP_OK)
    return -1;
  if (p->size >= 0x400004)
    esp_partition_read(p, 0x400000, &vectorAt4M, 4);
  return identifyVectors(p->size, vectorAtStart, vectorAt4M);
}
#endif

#ifdef TAMA_BOARD_DEVKIT
// The breadboard test unit can play one ROM straight from the chip's own flash, written there with esptool at FLASH_ROM_ADDRESS (the
// Smart app's slot and the free space after it: this board has no Smart app). It is listed as FLASH_ROM_PATH, before anything on a card,
// and its saves are written back into the flash the same way they go into a file. Epson and Meets images only (not the Tama-Go). Up to 8 MB
// (the Meets / On), where the Waveshare board's "rom" partition holds 4 MB.
constexpr uint32_t FLASH_ROM_ADDRESS = 0x310000;
constexpr uint32_t FLASH_ROM_SIZE = 0x800000;  // ends at 0xB10000, below the "state" partition at 0xE00000

static bool flashRomRead(size_t offset, void *buf, size_t n) {
  return esp_flash_read(NULL, buf, FLASH_ROM_ADDRESS + offset, n) == ESP_OK;
}

static int identifyFlashRom() {
  uint32_t vectorAtStart = 0, vectorAt4M = 0;
  if (!flashRomRead(0, &vectorAtStart, 4) || !flashRomRead(0x400000, &vectorAt4M, 4))
    return -1;
  return identifyVectors(FLASH_ROM_SIZE, vectorAtStart, vectorAt4M);
}
#endif

// A classic's or Tama-Go's saved game is a ".sav" and a ".sav2" beside its ROM (cardsave.cpp). A ROM moved from the card's top folder or
// /roms into a folder of /roms takes its saved game with it the first time it is seen there.
static void followSave(const char *path) {
  char label[40], save[80], old[80];
  romLabelOf(path, label, sizeof label);
  for (const char *ending : {".sav", ".sav2"}) {
    snprintf(save, sizeof save, "%.*s%s", (int)(strlen(path) - 4), path, ending);
    if (SD.exists(save))
      continue;
    for (const char *dir : {"", "/roms"}) {
      snprintf(old, sizeof old, "%s/%s%s", dir, label, ending);
      if (strcmp(old, save) && SD.exists(old)) {
        Serial.printf("[roms] %s moved: its saved game %s -> %s %s\n", label, old, save, SD.rename(old, save) ? "moved too" : "COULD NOT MOVE");
        break;
      }
    }
  }
}

// What the scan learned about each .bin, kept until the card changes: telling a file apart (its vectors 4 MB in, the Tama-Go and
// classic checks, the Meets build word) reads it in several places, and the game list took 3.4 to 5.9 s to open for the owner's
// 22 games (20 November). A file is known again by its path, size and time written.
struct ScanMemo {
  uint32_t pathHash, size;
  time_t written;
  int8_t profile;  // -1: not a ROM we know
  uint8_t head[4];
  uint32_t build;
};
constexpr int SCAN_MEMO_MAX = 96;
static ScanMemo *scanMemo;
static int scanMemoCount = 0, scanMemoNext = 0;
static void (*scanProgress)(int filesSeen, int romsFound);
static int scanFilesSeen = 0;

static uint32_t pathHash(const char *s) {
  uint32_t h = 2166136261u;
  while (*s)
    h = (h ^ (uint8_t)*s++) * 16777619u;
  return h;
}

static ScanMemo *findScanMemo(uint32_t hash, uint32_t size, time_t written) {
  for (int i = 0; i < scanMemoCount; i++) {
    if (scanMemo[i].pathHash == hash && scanMemo[i].size == size && scanMemo[i].written == written)
      return &scanMemo[i];
  }
  return nullptr;
}

void cardForgetScan() {
  scanMemoCount = scanMemoNext = 0;
}

static bool listRomFile(File &f, void *) {
  if (scanProgress)
    scanProgress(++scanFilesSeen, cardRomCount);
  const size_t ending = boardRomEnding(f.name());
  if (ending && strlen(f.path()) < sizeof cardRoms[0].path) {
    const uint32_t hash = pathHash(f.path()), size = (uint32_t)f.size();
    const time_t written = f.getLastWrite();
    if (!scanMemo)
      scanMemo = (ScanMemo *)heap_caps_malloc(SCAN_MEMO_MAX * sizeof *scanMemo, MALLOC_CAP_SPIRAM);
    ScanMemo found = {}, *known = scanMemo ? findScanMemo(hash, size, written) : nullptr;
    if (known) {
      found = *known;
    } else {
      found = {hash, size, written, (int8_t)identify(f, ending == 8), {0}, 0};
      if (found.profile >= 0) {
        f.seek(0);
        f.read(found.head, 4);
        if (!strcmp(ROM_PROFILES[found.profile].device, "meets") && size >= BOARD_MEETS_BUILD_OFFSET + 4) {  // which Meets or On it is
          f.seek(BOARD_MEETS_BUILD_OFFSET);
          f.read((uint8_t *)&found.build, 4);
        }
      }
      if (scanMemo) {
        scanMemo[scanMemoNext] = found;
        scanMemoNext = (scanMemoNext + 1) % SCAN_MEMO_MAX;
        scanMemoCount = max(scanMemoCount, scanMemoNext == 0 ? SCAN_MEMO_MAX : scanMemoNext);
      }
    }
    const int profile = found.profile;
    if (profile >= 0) {  // files that are not a ROM we know are not listed
      CardRom &r = cardRoms[cardRomCount++];
      strcpy(r.path, f.path());
      r.profile = (int8_t)profile;
      r.build = found.build;
      r.group = boardGameGroup(ROM_PROFILES[profile].title, r.path, found.head, r.build);
      // a ROM seen here for the first time (a new path is a new memo): its saved game may still be where it was before
      if (!known && boardFolderOf(r.path) &&
          (!strcmp(ROM_PROFILES[profile].device, "e0c6") || ROM_PROFILES[profile].configRow == CONFIG_TAMAGO))
        followSave(r.path);
    }
  }
  return cardRomCount < CARD_ROM_MAX;
}

bool cardScan(void (*progress)(int filesSeen, int romsFound)) {
  scanProgress = progress;
  scanFilesSeen = 0;
  cardRomCount = 0;
#ifdef TAMA_BOARD_DEVKIT
  const int flashProfile = identifyFlashRom();
#else
  const int flashProfile = identifyFlashRom(flashRomPartition());
#endif
  if (flashProfile >= 0) {
    CardRom &r = cardRoms[cardRomCount++];
    strcpy(r.path, FLASH_ROM_PATH);
    r.profile = (int8_t)flashProfile;
    r.build = 0;
    r.group = boardGameGroup(ROM_PROFILES[flashProfile].title, r.path, nullptr);
  }
#ifdef TAMA_BOARD_DEVKIT
  if (romInFlash && romOpened)  // playing from flash: the card is not mounted
    return true;
#endif
  cardLook(true);  // a card that was let go (it stopped answering): the list is asked for, so the slot is looked at now
  const bool alreadyMounted = cardHeldByRom();
  if (!alreadyMounted && !cardMount())
    return cardRomCount > 0;
  boardMakeRomFolders();  // a new card: /roms and a folder for each family, to drop ROMs into
  dlcMakeFolders();       // and the folders downloads, cards, figures and camera pictures go in
  if (cardRomCount < CARD_ROM_MAX)
    boardScanCard(listRomFile, nullptr, ".bin");  // the top folder, /roms and the folders in it (they are the list's own folders);
                                                  // tamaemu's ".bin.sav" files come with the ".bin" ones (board_games.h)
  cardPixFiles = boardPixFiles();  // the Pix app's games are files too: the list shows one row for each
  if (!alreadyMounted)
    cardUnmount();
  return true;
}

void cardPrintFiles() {
  const bool alreadyMounted = cardHeldByRom();
  if (!alreadyMounted && !cardMount())
    return;
  boardScanCard([](File &f, void *) {
    Serial.printf("[card]   %s %u\n", f.path(), (unsigned)f.size());
    return true;
  }, nullptr);
  if (!alreadyMounted)
    cardUnmount();
}

bool cardFindMoved(char *path, size_t size) {
  if (!path[0] || !strcmp(path, FLASH_ROM_PATH))
    return false;
  const bool alreadyMounted = cardHeldByRom();
  if (!alreadyMounted && !cardMount())
    return false;
  const bool there = SD.exists(path);
  if (!alreadyMounted)
    cardUnmount();
  if (there || !cardScan())
    return false;
  const char *base = strrchr(path, '/');
  base = base ? base + 1 : path;
  for (int i = 0; i < cardRomCount; i++) {
    const char *b = strrchr(cardRoms[i].path, '/');
    if (b && !strcasecmp(b + 1, base) && strlen(cardRoms[i].path) < size) {
      Serial.printf("[roms] %s is not on the card any more: %s is\n", path, cardRoms[i].path);
      strlcpy(path, cardRoms[i].path, size);
      return true;
    }
  }
  return false;
}

void cardFollowMovedSnapshot(const char *path) {
  const char *base = strrchr(path, '/');
  if (strncasecmp(path, "/roms/", 6) || base == path + 5)  // not in a folder of /roms
    return;
  char old[80];
  for (const char *dir : {"", "/roms"}) {
    snprintf(old, sizeof old, "%s%s", dir, base);
    if (!SD.exists(old) && snapshotRenameGame(romPathHash(old), romPathHash(path))) {
      Serial.printf("[roms] %s moved to %s: its snapshot goes with it\n", old, path);
      return;
    }
  }
}

static bool failWith(const char *line1, const char *line2) {
  displayMessage(line1, line2);
  delay(MESSAGE_MS);
  return false;
}

// Lets go of the file a failed romLoad() was reading.
static void closeRomSource() {
  if (romInFlash)
    return;
  romFile.close();
  cardUnmount();
}

static bool romLoadGranules(const char *path, int profile, size_t size, int *profileOut);
static bool romLoadFromCard(const char *path, int *profileOut);

bool romLoad(const char *path, int *profileOut) {
  romInFlash = !strcmp(path, FLASH_ROM_PATH);
  if (!romInFlash)
    return romLoadFromCard(path, profileOut);
#ifdef TAMA_BOARD_DEVKIT
  const size_t size = FLASH_ROM_SIZE;
  const int profile = identifyFlashRom();
#else
  const esp_partition_t *partition = flashRomPartition();
  const size_t size = partition ? partition->size : 0;
  const int profile = identifyFlashRom(partition);
#endif
  if (profile < 0 || ROM_PROFILES[profile].configRow == CONFIG_TAMAGO || ROM_PROFILES[profile].configRow == CONFIG_E0C6)
    return failWith("No ROM in flash I can play", NULL);
  boardLoadingShow(gfx, ROM_PROFILES[profile].title);
  return romLoadGranules(path, profile, size, profileOut);
}

static bool romLoadFromCard(const char *path, int *profileOut) {
  if (!cardMount())
    return failWith("No microSD card found.", NULL);
  romFile = SD.open(path, "r+");  // read and write: the game's saves go back into this file
  if (!romFile) {
    cardUnmount();
    return failWith("Can't open the ROM file.", path);
  }
  const size_t size = romFile.size();
  const int profile = identify(romFile, boardRomEnding(path) == 8);
  if (profile < 0) {
    closeRomSource();
    return failWith("Not a ROM I know:", path);
  }
  const bool meetsRom = ROM_PROFILES[profile].configRow == CONFIG_MEETS;
  if (!lifecyclePlaysHere(meetsRom)) {  // the other program on the chip plays this one (../flavor.h): over to it, before anything is loaded
    closeRomSource();
    lifecycleHandOver(meetsRom, ROM_PROFILES[profile].title);  // does not come back when that program is there
    return failWith("App not installed", meetsRom ? "This game needs the Meets / On app." : "This game needs the Tamagotchi app.");
  }
  boardLoadingShow(gfx, ROM_PROFILES[profile].title);  // already up when the switch named it the same

  if (ROM_PROFILES[profile].configRow == CONFIG_TAMAGO) {  // 640 KB in one piece, no flash overlay; the file stays open like the others
    if (!tamagoRomLoad(romFile, size)) {
      romFile.close();
      cardUnmount();
      return failWith("Can't read the ROM.", path);
    }
    romOpened = true;
    strlcpy(romOpenPath, path, sizeof romOpenPath);
    romOpenSize = size;
    Serial.printf("[sd] %s (%s) loaded: %u bytes\n", path, ROM_PROFILES[profile].title, (unsigned)size);
    *profileOut = profile;
    return true;
  }
  if (ROM_PROFILES[profile].configRow == CONFIG_E0C6) {  // 12 or 16 KB in one piece, no flash overlay; the file stays open like the others
    if (!e0c6RomLoad(romFile, size)) {
      romFile.close();
      cardUnmount();
      return failWith("Can't read the ROM.", path);
    }
    romOpened = true;
    strlcpy(romOpenPath, path, sizeof romOpenPath);
    romOpenSize = size;
    Serial.printf("[sd] %s (%s) loaded: %u bytes\n", path, ROM_PROFILES[profile].title, (unsigned)size);
    *profileOut = profile;
    return true;
  }
  return romLoadGranules(path, profile, size, profileOut);
}

// ---- a Meets / On game's save area, page by page -------------------------------------------------------------------------------------
// The top of these games' flash is their save area: records of a few 4 KB pages each, at places 64 KB or more apart (the main save, a
// Tamagotchi's picture, a downloaded item). A whole 64 KB granule for each took 768 KB for 236 KB of data in the owner's Wonder Garden
// (27 November: 99 granules, and the settings menu no longer had room for its kept panel). So a granule from 3 MB up with only a few
// pages in use is kept as those pages: a table of sixteen pointers (nullptr = a blank page) the Meets core reads through (rom_sub,
// meets/meets_core.h; app/meets.cpp hands it over). The game's program and pictures, lower down and full, stay whole granules, and so
// does every other game: the Epson core knows nothing of this.
constexpr int PAGED_MOST_PAGES = 15;  // every granule up there that is not full (it was 8: after the owner's evening of downloads and a
                                      // marriage, 27 November, granules with 9 to 15 pages would have come back whole at the next start)
static uint8_t **pagedGranules[GRANULES];

uint8_t **romPagedGranule(int g) {
  return g >= 0 && g < GRANULES ? pagedGranules[g] : nullptr;
}

// The pages of `granule` that hold anything, each in memory of its own; nullptr when it has too many for that (or no memory: it stays whole).
static uint8_t **takeAsPages(const uint8_t *granule) {
  bool inUse[16];
  int count = 0;
  for (int p = 0; p < 16; p++) {
    const uint32_t *words = (const uint32_t *)(granule + (size_t)p * NOR_PAGE);
    inUse[p] = false;
    for (size_t i = 0; i < NOR_PAGE / 4; i++) {
      if (words[i] != 0xFFFFFFFFu) {
        inUse[p] = true;
        break;
      }
    }
    count += inUse[p];
  }
  if (count > PAGED_MOST_PAGES)
    return nullptr;
  uint8_t **pages = (uint8_t **)heap_caps_calloc(16, sizeof(uint8_t *), MALLOC_CAP_SPIRAM);
  bool ok = pages != nullptr;
  for (int p = 0; p < 16 && ok; p++) {
    if (!inUse[p])
      continue;
    pages[p] = (uint8_t *)heap_caps_malloc(NOR_PAGE, MALLOC_CAP_SPIRAM);
    if (pages[p])
      memcpy(pages[p], granule + (size_t)p * NOR_PAGE, NOR_PAGE);
    else
      ok = false;
  }
  if (!ok && pages) {
    for (int p = 0; p < 16; p++)
      free(pages[p]);
    free(pages);
    return nullptr;
  }
  return pages;
}

// ---- a big Meets / On game's pictures in the chip's own spare flash ---------------------------------------------------------------
// The game's program and pictures are 5.5 MB of the board's 8 MB of PSRAM whatever its save area holds, and the save area can grow
// to 2.5 MB: the owner's Wonder Garden had 670 KB left with a download area that could still take a megabyte more (27 November), and a
// save that finds no memory is lost. The chip's own flash has 2 MB that belong to no area of the partition table (0x910000 to
// 0xB10000, between the Meets / On app and the Pix app). When a Meets / On game would leave too little memory, the 32 granules of
// its pictures from 3 MB to 5 MB are kept there instead and read in place (mapped into memory: no PSRAM, the same reads as before).
// Nothing is remembered about what the flash holds: each granule read from the card is compared with what is there, and written
// there first when it differs (the first start of such a game, or of another one after it: 64 KB erased and written each). The
// Meets core copies such a granule into memory before it writes to it (rom_ro_lo / rom_ro_hi, meets_core.c). Not on the breadboard
// unit, whose built-in ROM lies there, and not when the partition table has something in that stretch.
#ifndef TAMA_BOARD_DEVKIT
constexpr uint32_t SPARE_FLASH_ADDRESS = 0x910000;
constexpr int SPARE_FIRST_GRANULE = 0x30, SPARE_GRANULES = 32;
constexpr size_t SPARE_WANTED_FREE = 1900000;  // PSRAM that should be left after loading (less than this: the pictures go to the flash)
static const uint8_t *spareMap = nullptr;
static bool spareTried = false;
static bool spareUsed = false;

static const uint8_t *spareMapped() {
  if (spareTried)
    return spareMap;
  spareTried = true;
  const uint32_t end = SPARE_FLASH_ADDRESS + (uint32_t)SPARE_GRANULES * ROM_GRAN_SIZE;
  uint32_t chipBytes = 0;
  if (esp_flash_get_size(NULL, &chipBytes) != ESP_OK || chipBytes < end) {
    Serial.println("[sd] spare flash: the chip is too small");
    return nullptr;
  }
  for (esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, nullptr); it;
       it = esp_partition_next(it)) {
    const esp_partition_t *p = esp_partition_get(it);
    if (p->address < end && p->address + p->size > SPARE_FLASH_ADDRESS) {
      Serial.printf("[sd] spare flash: the partition table has '%s' there: not used\n", p->label);
      esp_partition_iterator_release(it);
      return nullptr;
    }
  }
  const void *at = nullptr;
  spi_flash_mmap_handle_t handle;
  if (spi_flash_mmap(SPARE_FLASH_ADDRESS, (size_t)SPARE_GRANULES * ROM_GRAN_SIZE, SPI_FLASH_MMAP_DATA, &at, &handle) != ESP_OK) {
    Serial.println("[sd] spare flash: could not be mapped into memory: not used");
    return nullptr;
  }
  spareMap = (const uint8_t *)at;
  return spareMap;
}

// Where the spare flash holds the 64 KB of `granule` (written there now if it held something else); nullptr: it cannot hold them.
static const uint8_t *spareHold(int slot, const uint8_t *granule, int *written) {
  const uint8_t *map = spareMapped();
  if (!map)
    return nullptr;
  const uint8_t *at = map + (size_t)slot * ROM_GRAN_SIZE;
  if (!memcmp(at, granule, ROM_GRAN_SIZE))
    return at;
  const uint32_t address = SPARE_FLASH_ADDRESS + (uint32_t)slot * ROM_GRAN_SIZE;
  if (esp_flash_erase_region(NULL, address, ROM_GRAN_SIZE) != ESP_OK || esp_flash_write(NULL, granule, address, ROM_GRAN_SIZE) != ESP_OK ||
      memcmp(at, granule, ROM_GRAN_SIZE)) {
    Serial.printf("[sd] spare flash: granule %d could not be written: it stays in memory\n", slot);
    return nullptr;
  }
  (*written)++;
  return at;
}
#endif

void romSpareBounds(const uint8_t **lo, const uint8_t **hi) {
#ifndef TAMA_BOARD_DEVKIT
  if (spareUsed && spareMap) {
    *lo = spareMap;
    *hi = spareMap + (size_t)SPARE_GRANULES * ROM_GRAN_SIZE;
    return;
  }
#endif
  *lo = *hi = nullptr;
}

// Reads `size` bytes of ROM image from the open file (or the flash) into 64 KB PSRAM granules.
static bool romLoadGranules(const char *path, int profile, size_t size, int *profileOut) {
  // A dump twice the size of the handheld's chip is the chip twice over (the 4 MB Plus Color and Hexagontchi as 8 MB files): the
  // second copy is never read and would take 3.5 MB of memory.
  const DeviceProfile *device = device_find(ROM_PROFILES[profile].device);
  if (device && size > device->rom_size)
    size = device->rom_size;
  rom_ff_page = (uint8_t *)heap_caps_malloc(ROM_GRAN_SIZE, MALLOC_CAP_SPIRAM);
  if (!rom_ff_page) {
    closeRomSource();
    return failWith("Out of memory.", NULL);
  }
  memset(rom_ff_page, 0xFF, ROM_GRAN_SIZE);

  // A Meets / On game's save area is held page by page (romPagedGranule, meets/meets_core.h): no other game's.
  const bool pageSaveArea = !strcmp(ROM_PROFILES[profile].device, "meets");
  for (int g = 0; g < GRANULES; g++)
    pagedGranules[g] = nullptr;
  int pagedCount = 0, pagesHeld = 0;

  // The stretch that may go to the spare flash is read last: by then it is known how much memory the rest has left.
  int order[GRANULES], firstSpare = GRANULES, spared = 0, spareWritten = 0;
  bool spareThis = false;
  uint32_t spareMs = 0;
#ifndef TAMA_BOARD_DEVKIT
  spareUsed = false;
  const bool spareMay = pageSaveArea && !romInFlash;
  {
    int n = 0;
    for (int g = 0; g < GRANULES; g++) {
      if (!(spareMay && g >= SPARE_FIRST_GRANULE && g < SPARE_FIRST_GRANULE + SPARE_GRANULES))
        order[n++] = g;
    }
    firstSpare = n;
    for (int g = SPARE_FIRST_GRANULE; spareMay && g < SPARE_FIRST_GRANULE + SPARE_GRANULES; g++)
      order[n++] = g;
  }
#else
  for (int g = 0; g < GRANULES; g++)
    order[g] = g;
#endif

  const uint32_t t0 = millis();
  int used = 0;
  for (int k = 0; k < GRANULES; k++) {
    const int g = order[k];
#ifndef TAMA_BOARD_DEVKIT
    if (k == firstSpare) {
      const size_t freeNow = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
      spareThis = freeNow < (size_t)SPARE_GRANULES * ROM_GRAN_SIZE + SPARE_WANTED_FREE && spareMapped() != nullptr;
      spareMs = millis();
    }
#endif
    uint8_t *granule = (uint8_t *)heap_caps_malloc(ROM_GRAN_SIZE, MALLOC_CAP_SPIRAM);
    if (!granule) {
      closeRomSource();
      return failWith("Out of memory.", NULL);
    }
    memset(granule, 0xFF, ROM_GRAN_SIZE);
    const size_t offset = (size_t)g * ROM_GRAN_SIZE;
    const size_t n = offset < size ? min<size_t>(size - offset, ROM_GRAN_SIZE) : 0;
    if (n && romInFlash) {
#ifdef TAMA_BOARD_DEVKIT
      flashRomRead(offset, granule, n);
#else
      esp_partition_read(flashRomPartition(), offset, granule, n);
#endif
    } else if (n) {
      romFile.seek(offset);
      romFile.read(granule, n);
    }
    bool erased = true;
    const uint32_t *words = (const uint32_t *)granule;
    for (size_t i = 0; i < ROM_GRAN_SIZE / 4; i++) {
      if (words[i] != 0xFFFFFFFFu) {
        erased = false;
        break;
      }
    }
    uint8_t **pages = (!erased && pageSaveArea && g >= ROM_PAGED_FROM_GRANULE) ? takeAsPages(granule) : nullptr;
    if (erased) {  // an erased granule needs no memory of its own
      free(granule);
      E->ovl[g] = rom_ff_page;
    } else if (pages) {  // a few pages of a save record: only those are kept (the granule's memory is the next one's)
      free(granule);
      E->ovl[g] = rom_ff_page;
      pagedGranules[g] = pages;
      pagedCount++;
      for (int p = 0; p < 16; p++)
        pagesHeld += pages[p] != nullptr;
      used++;
    } else {
      const uint8_t *inFlash = nullptr;
#ifndef TAMA_BOARD_DEVKIT
      if (spareThis)
        inFlash = spareHold(g - SPARE_FIRST_GRANULE, granule, &spareWritten);
#endif
      if (inFlash) {  // the same bytes are in the chip's own flash: read from there, no memory taken
        free(granule);
        E->ovl[g] = (uint8_t *)inFlash;
        spared++;
      } else {
        E->ovl[g] = granule;
      }
      used++;
    }
    if (size)
      boardLoadingProgress(gfx, 20 + (k + 1) * 75 / GRANULES);  // the read: 20 to 95 %
  }
#ifndef TAMA_BOARD_DEVKIT
  spareUsed = spared > 0;
#endif
  romOpened = true;  // the file stays open: saves are written back into it
  strlcpy(romOpenPath, path, sizeof romOpenPath);
  romOpenSize = size;
#ifdef TAMA_BOARD_DEVKIT
  uint32_t crc = 0;  // of the image as it sits in memory: compare with the file's CRC-32 when a flash ROM misbehaves
  for (int g = 0; g < GRANULES; g++)
    crc = esp_rom_crc32_le(crc, E->ovl[g], ROM_GRAN_SIZE);
  Serial.printf("[rom] CRC-32 of the loaded image: %08x\n", (unsigned)crc);
#endif
  Serial.printf("[sd] %s (%s) loaded: %d of %d granules in use (%.1f MB) in %u ms, PSRAM free %u\n", path,
                ROM_PROFILES[profile].title, used, GRANULES, ((used - pagedCount - spared) * 64.0 + pagesHeld * 4.0) / 1024.0, (unsigned)(millis() - t0),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
  if (spared)
    Serial.printf("[sd] pictures: %d of those granules read in place from the chip's own flash (%d written there now), %u ms for them\n", spared,
                  spareWritten, (unsigned)(millis() - spareMs));
  if (pagedCount)
    Serial.printf("[sd] save area: %d of those granules held as %d pages of 4 KB (%d KB instead of %d)\n", pagedCount, pagesHeld,
                  pagesHeld * 4, pagedCount * 64);
  *profileOut = profile;
  return true;
}

bool romIsOpen() {
  return romOpened;
}

void romClose() {
  if (!romOpened)
    return;
  if (!romInFlash) {  // in flash every page was written as it changed
    romFile.flush();
    romFile.close();
  }
  romOpened = false;
  cardDown = savePending = false;  // (a card that was let go is not mounted: whoever unmounts next does no harm)
  failedInRow = 0;
}

// Reads one 4 KB page of the flash-held ROM.
static bool flashReadPage(size_t offset, uint8_t *out) {
#ifdef TAMA_BOARD_DEVKIT
  return offset + NOR_PAGE <= FLASH_ROM_SIZE && flashRomRead(offset, out, NOR_PAGE);
#else
  const esp_partition_t *partition = flashRomPartition();
  return partition && offset + NOR_PAGE <= partition->size && esp_partition_read(partition, offset, out, NOR_PAGE) == ESP_OK;
#endif
}

bool romPageMatches(size_t offset, const uint8_t *data) {
  uint8_t *stored = pageScratch;
  if (!romOpened)
    return false;
  if (romInFlash)
    return flashReadPage(offset, stored) && !memcmp(stored, data, NOR_PAGE);
  return romFile.seek(offset) && romFile.read(stored, NOR_PAGE) == NOR_PAGE && !memcmp(stored, data, NOR_PAGE);
}

// A page past the end of the flash space (a game larger than it) fails and is reported, not written.
static bool flashWritePage(size_t offset, const uint8_t *data) {
#ifdef TAMA_BOARD_DEVKIT
  const uint32_t address = FLASH_ROM_ADDRESS + offset;
  return offset + NOR_PAGE <= FLASH_ROM_SIZE && esp_flash_erase_region(NULL, address, NOR_PAGE) == ESP_OK &&
         esp_flash_write(NULL, data, address, NOR_PAGE) == ESP_OK;
#else
  const esp_partition_t *partition = flashRomPartition();
  return partition && offset + NOR_PAGE <= partition->size &&
         esp_partition_erase_range(partition, offset, NOR_PAGE) == ESP_OK &&
         esp_partition_write(partition, offset, data, NOR_PAGE) == ESP_OK;
#endif
}

bool romWritePage(size_t offset, const uint8_t *data) {
  if (!romOpened)
    return false;
  const uint32_t t0 = millis();
  bool ok;
  if (romInFlash) {
    ok = flashWritePage(offset, data);
  } else {
    // The file layer says "written" for bytes it only holds in its own buffer and says nothing when the flush after it fails
    // (a card pulled out, or hung): the page counts once the card gives it back.
    ok = romFile.seek(offset) && romFile.write(data, NOR_PAGE) == NOR_PAGE;
    romFile.flush();
    ok = ok && romPageMatches(offset, data);
  }
  Serial.printf("[%s] saved ROM page %06x (%s, %u ms)\n", romInFlash ? "flash" : "sd", (unsigned)offset,
                ok ? "ok" : "WRITE FAILED", (unsigned)(millis() - t0));
  if (romInFlash)
    return true;  // as before: a page the flash space cannot take is reported, not tried for ever
  if (ok) {
    romOpenSize = max(romOpenSize, offset + NOR_PAGE);  // (a page past the file's end made the file longer)
    cardSaveDone();
  } else {
    cardSaveFailed("a page of the game's own save");
  }
  return ok;
}

bool romPersistStep() {
  if (!romOpened)
    return false;
  for (int g = 0; g < GRANULES; g++) {
    if (!E->ovl[g] || !E->ovl_pages[g])
      continue;
    if (!cardReadyForSave())
      return false;  // the card does not answer: the page stays marked, for when it does
    const int page = __builtin_ctz(E->ovl_pages[g]);
    if (!romWritePage(((size_t)g << ROM_GRAN_SHIFT) + (size_t)page * NOR_PAGE, E->ovl[g] + (size_t)page * NOR_PAGE))
      return false;
    E->ovl_pages[g] &= (uint16_t)~(1u << page);
    if (!E->ovl_pages[g])
      E->ovl_dirty[g] = 0;
    return true;
  }
  if (cardSaveWaits())
    cardSaveDone();  // no page is left and the card is there: nothing waits
  return false;
}

static void makeFolders(const String &path);  // below, with the card listing

void cardReceiveFile() {
  cardForgetScan();  // a file may be replaced by another of the same size: the next scan looks at every file again
  String line = Serial.readStringUntil('\n');
  line.trim();
  const int comma = line.lastIndexOf(',');
  const uint32_t size = comma > 0 ? (uint32_t)strtoul(line.c_str() + comma + 1, 0, 10) : 0;
  const String path = comma > 0 ? line.substring(0, comma) : String("");
  const bool alreadyMounted = cardHeldByRom();
  if (comma > 0 && !size && path.length() >= 2 && path[0] == '/' && path.endsWith("/") && path.indexOf("..") < 0) {  // F/folder/,0
    if (!alreadyMounted && !cardMount()) {
      Serial.println("[sdput] no card");
      return;
    }
    String folder = path.substring(0, path.length() - 1);
    makeFolders(folder);
    File made = SD.open(folder.c_str());
    const bool ok = made && made.isDirectory();
    if (made)
      made.close();
    Serial.printf("[sdput] %s folder %s\n", ok ? "made" : "FAILED to make", folder.c_str());
    if (!alreadyMounted)
      cardUnmount();
    return;
  }
  if (!size || path.length() < 2 || path[0] != '/') {
    Serial.printf("[sdput] usage: F/path,bytes (got '%s' n=%u)\n", line.c_str(), (unsigned)size);
    return;
  }
  if (romOpened && path == romOpenPath) {
    Serial.println("[sdput] that ROM is the one running");
    return;
  }
  if (!alreadyMounted && !cardMount()) {
    Serial.println("[sdput] no card");
    return;
  }
  SD.remove(path.c_str());
  File f = SD.open(path.c_str(), FILE_WRITE, true);  // true: makes the folders it needs
  if (!f) {
    Serial.println("[sdput] can't create the file");
  } else {
    constexpr size_t BUFFER_BYTES = 4096;
    uint8_t *buffer = (uint8_t *)malloc(BUFFER_BYTES);  // only while it runs: internal RAM is short when the radio starts
    uint32_t left = size, crc = 0;
    const uint32_t t0 = millis();
    bool ok = buffer != nullptr;
    Serial.println(ok ? "[sdput] ready" : "[sdput] no memory");
    Serial.setTimeout(5000);
    while (ok && left) {
      const size_t chunk = min<size_t>(left, BUFFER_BYTES);
      const size_t got = Serial.readBytes(buffer, chunk);
      if (got != chunk) {
        ok = false;
        Serial.printf("[sdput] rx stopped: %u of %u\n", (unsigned)got, (unsigned)chunk);
        break;
      }
      if (f.write(buffer, chunk) != chunk) {
        ok = false;
        Serial.printf("[sdput] SD write failed, card free %llu MB\n", (SD.totalBytes() - SD.usedBytes()) >> 20);
        break;
      }
      crc = esp_rom_crc32_le(crc, buffer, chunk);
      left -= (uint32_t)chunk;
      Serial.write(
          '.');  // one '.' per chunk: the host waits for it (USB serial drops bytes when this side falls behind)
    }
    Serial.setTimeout(1000);
    f.close();
    free(buffer);
    Serial.printf("[sdput] %s %s: %u of %u bytes, crc %08x, %u ms\n", ok ? "done" : "FAILED", path.c_str(),
                  (unsigned)(size - left), (unsigned)size, (unsigned)crc, (unsigned)(millis() - t0));
  }
  if (!alreadyMounted)
    cardUnmount();
}

// Sends the bytes in pieces the USB buffer can take.
static void sendBytes(const uint8_t *data, size_t size) {
  for (size_t o = 0; o < size; o += 64) {
    const size_t piece = min<size_t>(64, size - o);
    while ((size_t)Serial.availableForWrite() < piece)
      delay(1);
    Serial.write(data + o, piece);
  }
}

// "f/path": the host asks for a file. After "[sdget] ready <bytes>" the board sends one 4 KB piece for every 'n' it receives (the host
// keeps a few of them in flight), then "[sdget] done crc <crc32>".
void cardSendFile() {
  String path = Serial.readStringUntil('\n');
  path.trim();
  if (path.length() < 2 || path[0] != '/') {
    Serial.printf("[sdget] usage: f/path (got '%s')\n", path.c_str());
    return;
  }
  const bool alreadyMounted = cardHeldByRom();  // not romOpened: the built-in game is open without the card
  if (!alreadyMounted && !cardMount()) {
    Serial.println("[sdget] no card");
    return;
  }
  if (romOpened && path == romOpenPath) {  // the running game: its changed pages go into the file first
    while (romPersistStep()) {
    }
    romFile.flush();
  }
  File f = SD.open(path.c_str(), FILE_READ);
  if (!f || f.isDirectory()) {
    Serial.printf("[sdget] can't open %s\n", path.c_str());
  } else {
    constexpr size_t BUFFER_BYTES = 4096;
    uint8_t *buffer = (uint8_t *)malloc(BUFFER_BYTES);  // only while it runs
    const uint32_t size = f.size();
    uint32_t left = size, crc = 0;
    bool ok = buffer != nullptr;
    if (ok)
      Serial.printf("[sdget] ready %u\n", (unsigned)size);
    else
      Serial.println("[sdget] no memory");
    while (ok && left) {
      uint32_t waited = millis();
      int credit = -1;
      while (credit < 0 && millis() - waited < 5000) {
        credit = Serial.read();
        if (credit < 0)
          delay(1);
      }
      if (credit < 0) {
        ok = false;
        Serial.println("[sdget] the host stopped asking");
        break;
      }
      if (credit != 'n')
        continue;
      const size_t chunk = min<size_t>(left, BUFFER_BYTES);
      if (f.read(buffer, chunk) != chunk) {
        ok = false;
        Serial.println("[sdget] SD read failed");
        break;
      }
      crc = esp_rom_crc32_le(crc, buffer, chunk);
      sendBytes(buffer, chunk);
      left -= (uint32_t)chunk;
    }
    Serial.printf("\n[sdget] %s %s: %u of %u bytes, crc %08x\n", ok ? "done" : "FAILED", path.c_str(),
                  (unsigned)(size - left), (unsigned)size, (unsigned)crc);
    free(buffer);
  }
  f.close();
  if (!alreadyMounted)
    cardUnmount();
}

// "E/path": deletes a file from the top folder, /roms or a folder in /roms (never the running ROM).
void cardDeleteFile() {
  cardForgetScan();
  String path = Serial.readStringUntil('\n');
  path.trim();
  // Anywhere on the card (the web app's file browser, 25 November: this was the top folder and /roms only), a file or an empty folder.
  // Not the card's system folder, and never a path that climbs out ("..").
  if (path.length() < 2 || path[0] != '/' || path.indexOf("..") >= 0 || path.startsWith("/System Volume Information")) {
    Serial.printf("[sdrm] usage: E/path, a file or an empty folder (got '%s')\n", path.c_str());
    return;
  }
  if (romOpened && path == romOpenPath) {
    Serial.println("[sdrm] that ROM is the one running");
    return;
  }
  const bool alreadyMounted = cardHeldByRom();  // not romOpened: the built-in game is open without the card
  if (!alreadyMounted && !cardMount()) {
    Serial.println("[sdrm] no card");
    return;
  }
  File target = SD.open(path.c_str());
  const bool isFolder = target && target.isDirectory();
  if (target)
    target.close();
  if (isFolder)
    Serial.printf("[sdrm] %s folder %s\n", SD.rmdir(path.c_str()) ? "deleted" : "FAILED to delete (is it empty?)", path.c_str());
  else
    Serial.printf("[sdrm] %s %s\n", SD.remove(path.c_str()) ? "deleted" : "FAILED to delete", path.c_str());
  if (!alreadyMounted)
    cardUnmount();
}

// ---- the whole card, and moving things on it ----------------------------------------------------------------------------------------

// Makes the folders of `path` ("/a/b/c" -> /a, /a/b, /a/b/c), one level at a time: the card's mkdir makes one.
static void makeFolders(const String &path) {
  for (int i = 1; i <= (int)path.length(); i++) {
    if (i == (int)path.length() || path[i] == '/') {
      const String part = path.substring(0, i);
      if (part.length() > 1 && !SD.exists(part.c_str()))
        SD.mkdir(part.c_str());
    }
  }
}

constexpr int LIST_DEPTH_MAX = 8;
constexpr int LIST_ENTRIES_MAX = 4000;

static void listFolder(const char *dir, int depth, int *entries, int *files, uint64_t *bytes) {
  char full[200];
  snprintf(full, sizeof full, "%s%s", BOARD_SD_MOUNT, strcmp(dir, "/") ? dir : "");
  DIR *d = opendir(full);
  if (!d)
    return;
  for (const struct dirent *e = readdir(d); e && *entries < LIST_ENTRIES_MAX; e = readdir(d)) {
    const char *name = e->d_name;
    if (name[0] == '.' || !strcasecmp(name, "System Volume Information"))
      continue;
    char path[160];
    snprintf(path, sizeof path, "%s/%s", strcmp(dir, "/") ? dir : "", name);
    (*entries)++;
    if (e->d_type == DT_DIR) {
      Serial.printf("[ls] dir %s\n", path);
      if (depth < LIST_DEPTH_MAX)
        listFolder(path, depth + 1, entries, files, bytes);
    } else {
      struct stat st;
      char fullPath[240];
      snprintf(fullPath, sizeof fullPath, "%s%s", BOARD_SD_MOUNT, path);
      const unsigned long size = stat(fullPath, &st) == 0 ? (unsigned long)st.st_size : 0;
      Serial.printf("[ls] %lu %s\n", size, path);
      (*files)++;
      *bytes += size;
    }
    if (*entries % 16 == 0)
      delay(2);  // the USB buffer: a long list must not outrun the page reading it
  }
  closedir(d);
}

void cardListAll() {
  const bool alreadyMounted = cardHeldByRom();
  if (!alreadyMounted && !cardMount()) {
    Serial.println("[ls] no card");
    return;
  }
  int entries = 0, files = 0;
  uint64_t bytes = 0;
  listFolder("/", 0, &entries, &files, &bytes);
  Serial.printf("[ls] end: %d files, %llu bytes%s\n", files, (unsigned long long)bytes, entries >= LIST_ENTRIES_MAX ? " (list cut)" : "");
  if (!alreadyMounted)
    cardUnmount();
}

void cardMoveFile() {
  cardForgetScan();
  String line = Serial.readStringUntil('\n');
  line.trim();
  const int split = line.indexOf(",/");  // "m/from,/to": the second path starts after the comma
  if (split < 2 || line[0] != '/') {
    Serial.printf("[sdmv] usage: m/from,/to (got '%s')\n", line.c_str());
    return;
  }
  const String from = line.substring(0, split), to = line.substring(split + 1);
  const bool unsafe = from.indexOf("..") >= 0 || to.indexOf("..") >= 0 || from.startsWith("/System Volume Information") ||
                      to.startsWith("/System Volume Information") || to.endsWith("/") || from == to;
  if (unsafe || to.length() < 2) {
    Serial.printf("[sdmv] not allowed: %s -> %s\n", from.c_str(), to.c_str());
    return;
  }
  if (romOpened && from == romOpenPath) {
    Serial.println("[sdmv] that ROM is the one running");
    return;
  }
  const bool alreadyMounted = cardHeldByRom();
  if (!alreadyMounted && !cardMount()) {
    Serial.println("[sdmv] no card");
    return;
  }
  if (!SD.exists(from.c_str())) {
    Serial.printf("[sdmv] not on the card: %s\n", from.c_str());
  } else if (SD.exists(to.c_str())) {
    Serial.printf("[sdmv] already there: %s\n", to.c_str());
  } else {
    makeFolders(to.substring(0, to.lastIndexOf('/')));
    Serial.printf("[sdmv] %s %s -> %s\n", SD.rename(from.c_str(), to.c_str()) ? "moved" : "FAILED to move", from.c_str(), to.c_str());
  }
  if (!alreadyMounted)
    cardUnmount();
}
