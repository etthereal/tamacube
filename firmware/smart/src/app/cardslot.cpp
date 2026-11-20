#include "cardslot.h"

#include <SD.h>
#include <TamaBoard.h>
#include <dirent.h>
#include <esp_heap_caps.h>
#include <new>

#include "../core/smart_if.h"
#include "romcache.h"

constexpr size_t PAGE_BYTES = 4096;
constexpr uint32_t CARD_MIN_BYTES = 0x20000, CARD_MAX_BYTES = 0x400000;
constexpr size_t MAGIC_AT = 0x10, MAGIC_BYTES = 32;

// Everything the slot keeps lives in PSRAM behind one pointer: internal RAM is full (adding 240 bytes there broke the link).
struct Slot {
  File file;
  char name[CARD_SLOT_NAME_BYTES];
  uint8_t firstPage[PAGE_BYTES];  // the header's 4 KB, kept: the game rewrites it after a download, in memory only
  uint8_t window[PAGE_BYTES];     // the 4 KB the game is reading
  int32_t windowPage;
  uint32_t bytes, pageReads, readFailures;
};
static Slot *slot;

static bool slotReady() {
  if (!slot) {
    void *memory = heap_caps_malloc(sizeof(Slot), MALLOC_CAP_SPIRAM);
    if (memory) {
      slot = new (memory) Slot();
      slot->name[0] = 0;
      slot->windowPage = -1;
    }
  }
  return slot != nullptr;
}

static void pathOf(const char *name, char *path, size_t bytes) {
  snprintf(path, bytes, "%s/%s.bin", CARD_SLOT_FOLDER, name);
}

// With the card lock held.
static bool readWindow(uint32_t page) {
  for (int attempt = 0; attempt < 2; attempt++) {
    if (!slot->file) {
      char path[CARD_SLOT_NAME_BYTES + 24];
      pathOf(slot->name, path, sizeof path);
      slot->file = SD.open(path, FILE_READ);
    }
    if (slot->file && slot->file.seek(page * (uint32_t)PAGE_BYTES) && slot->file.read(slot->window, PAGE_BYTES) == PAGE_BYTES)
      return true;
    if (slot->file)
      slot->file.close();  // opened afresh for the second try
  }
  return false;
}

// The core asks for the card 4 KB at a time, from the task the game runs in. Null: the game reads zeros and reports the card unreadable.
static uint8_t *cardPage(uint32_t page) {
  if (page == 0)
    return slot->firstPage;
  if ((int32_t)page == slot->windowPage)
    return slot->window;
  romCacheLock();
  const bool ok = readWindow(page);
  romCacheUnlock();
  slot->pageReads++;
  if (!ok) {
    slot->readFailures++;
    slot->windowPage = -1;
    Serial.printf("[tamasma] could not read page %u of %s\n", (unsigned)page, slot->name);
    return nullptr;
  }
  slot->windowPage = (int32_t)page;
  return slot->window;
}

const char *cardSlotName() {
  return slot && sm_card_in() ? slot->name : "";
}

void cardSlotRemove() {
  if (!slot)
    return;
  if (sm_card_in())
    Serial.printf("[tamasma] %s taken out\n", slot->name);
  sm_card_insert(nullptr, 0);
  romCacheLock();
  if (slot->file)
    slot->file.close();
  romCacheUnlock();
  slot->windowPage = -1;
}

void cardSlotCardRestarting() {
  if (slot && slot->file)
    slot->file.close();
}

bool cardSlotInsert(const char *name, char *message, size_t messageBytes) {
  cardSlotRemove();
  if (!slotReady()) {
    snprintf(message, messageBytes, "No memory for a card.");
    return false;
  }
  if (!romCacheOnCard()) {
    snprintf(message, messageBytes, "No microSD card.");
    return false;
  }
  strlcpy(slot->name, name, sizeof slot->name);
  char path[CARD_SLOT_NAME_BYTES + 24];
  pathOf(slot->name, path, sizeof path);
  romCacheLock();
  slot->file = SD.open(path, FILE_READ);
  const uint32_t bytes = slot->file ? (uint32_t)slot->file.size() : 0;
  const bool sizeOk = bytes >= CARD_MIN_BYTES && bytes <= CARD_MAX_BYTES && !(bytes & (bytes - 1));
  const bool readOk = sizeOk && slot->file.seek(0) && slot->file.read(slot->firstPage, PAGE_BYTES) == PAGE_BYTES;
  const bool isCard = readOk && !memcmp(slot->firstPage + MAGIC_AT, "BANDAINTPD_0_0_0TAMASUMA_TIM0000", MAGIC_BYTES);  // what the game looks for
  if (!isCard && slot->file)
    slot->file.close();
  romCacheUnlock();
  if (!isCard) {
    snprintf(message, messageBytes, "%s", !bytes ? "The file cannot be opened." : !sizeOk ? "Not a card: wrong size." : !readOk ? "The file cannot be read." : "Not a TamaSma Card.");
    Serial.printf("[tamasma] %s not put in: %s\n", path, message);
    return false;
  }
  slot->bytes = bytes;
  slot->pageReads = slot->readFailures = 0;
  slot->windowPage = -1;
  sm_card_insert(cardPage, bytes);
  const uint8_t *h = slot->firstPage;
  Serial.printf("[tamasma] %s in the slot: %u bytes, card %u, dated %u-%02u-%02u\n", slot->name, (unsigned)bytes,
                (unsigned)(h[0x32] | h[0x33] << 8), (unsigned)(h[0x36] | h[0x37] << 8), (unsigned)h[0x38], (unsigned)h[0x3a]);
  return true;
}

static int compareNames(const void *a, const void *b) {
  return strcasecmp((const char *)a, (const char *)b);
}

int cardSlotScan(char (*names)[CARD_SLOT_NAME_BYTES], int max) {
  int count = 0;
  if (!romCacheOnCard())
    return 0;
  romCacheLock();
  // Names only (readdir): SD's openNextFile opens every card file it lists, which made the list slow to open (20 November).
  char full[40];
  snprintf(full, sizeof full, "%s%s", BOARD_SD_MOUNT, CARD_SLOT_FOLDER);
  DIR *folder = opendir(full);
  if (folder) {
    for (const struct dirent *e = readdir(folder); e && count < max; e = readdir(folder)) {
      const char *fileName = e->d_name;
      const size_t length = strlen(fileName);
      if (e->d_type != DT_DIR && fileName[0] != '.' && length > 4 && length - 4 < (size_t)CARD_SLOT_NAME_BYTES &&
          !strcasecmp(fileName + length - 4, ".bin")) {
        memcpy(names[count], fileName, length - 4);
        names[count][length - 4] = 0;
        count++;
      }
    }
    closedir(folder);
  }
  romCacheUnlock();
  qsort(names, count, CARD_SLOT_NAME_BYTES, compareNames);
  return count;
}

void cardSlotConsole(const String &line) {
  if (line.length() > 2 && line[1] == '/') {
    char message[48];
    cardSlotInsert(line.c_str() + 2, message, sizeof message);
    return;
  }
  if (line.length() > 1 && line[1] == '-') {
    cardSlotRemove();
    return;
  }
  if (slot && sm_card_in()) {
    uint32_t stats[2] = {0, 0};
    sm_card_stats(stats);
    Serial.printf("[tamasma] slot: %s, %u bytes; the game has read %u bytes (%u pages from the file, %u failed) and made %u writes\n",
                  slot->name, (unsigned)slot->bytes, (unsigned)stats[0], (unsigned)slot->pageReads, (unsigned)slot->readFailures, (unsigned)stats[1]);
  } else {
    Serial.println("[tamasma] slot: empty");
  }
  char (*names)[CARD_SLOT_NAME_BYTES] =
      (char (*)[CARD_SLOT_NAME_BYTES])heap_caps_malloc((size_t)CARD_SLOT_MAX_FILES * CARD_SLOT_NAME_BYTES, MALLOC_CAP_SPIRAM);
  if (!names)
    return;
  const int count = cardSlotScan(names, CARD_SLOT_MAX_FILES);
  for (int i = 0; i < count; i++) {
    char path[CARD_SLOT_NAME_BYTES + 24];
    pathOf(names[i], path, sizeof path);
    romCacheLock();
    File f = SD.open(path, FILE_READ);
    const uint32_t bytes = f ? (uint32_t)f.size() : 0;
    if (f)
      f.close();
    romCacheUnlock();
    Serial.printf("[tamasma] file %s.bin %u\n", names[i], (unsigned)bytes);
  }
  Serial.printf("[tamasma] %d cards in %s\n", count, CARD_SLOT_FOLDER);
  free(names);
}
