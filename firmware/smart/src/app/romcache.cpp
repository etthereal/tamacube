#include "romcache.h"

#include <SD.h>
#include <SPI.h>
#include <TamaBoard.h>
#include <esp_heap_caps.h>
#include <Preferences.h>
#include <esp_partition.h>
#include <esp_rom_crc.h>
#include <miniz.h>

#include "../core/smart_flash.h"
#include "cardslot.h"

extern Preferences prefs;  // smart.ino

constexpr const char *ROM_PATH = "/smart.bin";
constexpr const char *CARRIED_KEY = "smcarry";  // checksum of the flash saves copied into the card's file (present: done, never again)
constexpr const char *ON_CARD_KEY = "smoncard";  // the game has run from the card: never fall back to the older copy in flash
constexpr int PAGE_BYTES = 4096;
constexpr int PAGE_COUNT = 4096;      // 16 MB
constexpr int POOL_MAX_PAGES = 1700;  // cached pages: about 6.6 MB of PSRAM
// What the cache leaves free, however long the game has run: the menu's canvas and kept panel (829 KB), the game list with its picture
// (38 KB) and, when another game is picked there, the state for coming back (92 KB): about 960 KB, held all at once. It was 900,000
// until 28 November: enough for the menu, not for the state, so after a long session the Smart would not have come back where it was.
constexpr size_t PSRAM_KEPT_FREE = 1200000;
constexpr uint32_t CARD_CLOCK_HZ = 20000000;
constexpr int SAVE_BATCH = 40;

extern "C" {
uint16_t **fl_tbl;  // page -> its cached copy (null = not loaded); internal RAM, every ROM read goes through it
uint8_t *fl_dirty;             // pages the game changed
volatile uint8_t fl_any_dirty;
}

static SPIClass cardSpi(HSPI);
static File romFile;
static uint32_t romSize = 0;
static uint32_t romBase = 0;  // the "SmacardVer" dump has 0x400 bytes in front of the flash image
static SemaphoreHandle_t cardMutex;
static volatile TaskHandle_t rendererTask = NULL;

// Where the flash image starts in the card file: the "SmacardVer" dump has 0x400 bytes in front of it.
static uint32_t imageBase(File &f) {
  static const char HEADER[] = "GP-SPIF-HEADER--";
  char head[16];
  if (f.seek(0) && f.read((uint8_t *)head, 16) == 16 && !memcmp(head, HEADER, 16))
    return 0;
  return f.seek(0x400) && f.read((uint8_t *)head, 16) == 16 && !memcmp(head, HEADER, 16) ? 0x400 : 0;
}

static uint16_t **pool;     // PSRAM, like the unpacker's buffers: rarely used, and the translated code needs the internal RAM
static uint16_t *poolPage;
static int poolCount = 0, evictNext = 0;
static uint32_t loads = 0, evicts = 0, loadMs = 0;

// What the card (or the flash save area) holds for each page, as a checksum: the game erases its save pages and writes the same bytes
// back on every waking and after play, and saving those unchanged pages was most of the card's writes. PSRAM.
static uint32_t *savedCrc;
static uint8_t *savedCrcKnown;  // 0: the page's stored contents are not known (not read yet, or the read failed)
static uint16_t *saveCopy;      // the page as it is written: the checksum is of exactly what went to the card
static volatile bool saveUnchanged = false;  // the stress test ('Z') writes pages that did not change, on purpose
static uint32_t savesSkipped = 0;

static uint32_t pageCrc(const void *page) {
  return esp_rom_crc32_le(0, (const uint8_t *)page, PAGE_BYTES);
}
static void noteStored(uint32_t page, const void *contents, bool known) {
  if (!savedCrc)
    return;
  savedCrc[page] = known ? pageCrc(contents) : 0;
  savedCrcKnown[page] = known;
}

void romCacheSetRendererTask(TaskHandle_t task) {
  rendererTask = task;
}
void romCacheLock() {
  xSemaphoreTake(cardMutex, portMAX_DELAY);
}
void romCacheUnlock() {
  xSemaphoreGive(cardMutex);
}

RomCacheStats romCacheStats() {
  return {poolCount, loads, evicts, loadMs};
}

// ---- the ROM in the chip's flash (tools/smartpack.py writes this layout) ------------------------------------------------------

constexpr esp_partition_subtype_t PACK_SUBTYPE = (esp_partition_subtype_t)0x43;
constexpr uint16_t NO_SLOT = 0xFFFF;
constexpr int MAX_SLOTS = PAGE_BYTES / sizeof(uint16_t);  // what the one sector of the save map holds

struct PackHeader {
  char magic[4];  // "SPK1"
  uint32_t pageCount, tableOffset, saveOffset;
};
struct PackEntry {
  uint32_t offset, length;  // length 0: an erased page; PAGE_BYTES: stored as it is; else raw deflate
};

static const esp_partition_t *pack = NULL;  // not NULL: the ROM is in flash
static PackEntry *packTable;
static uint8_t *packInput;
static tinfl_decompressor *packInflater;
static uint16_t *slotOfPage;  // page -> its slot in the save area
static uint32_t saveMapOffset, saveSlotsOffset;
static int slotCount, nextSlot;
static volatile bool cardFailed = false;  // the card stopped answering and would not come back: the game must stop

// Allocations that failed anywhere (the file system's included): a card restart reports them, to tell a lack of memory from a dead card.
static volatile uint32_t allocFails = 0, allocFailSize = 0, allocFailCaps = 0;
static void noteFailedAlloc(size_t size, uint32_t caps, const char *) {
  allocFails++;
  allocFailSize = size;
  allocFailCaps = caps;
}

// Go-idle (CMD0) sent to the card by hand at 400 kHz, outside the file system: 0x01 is a card that answers, 0xff one that does not.
// Only for a card that is not mounted: it resets the card's state.
static uint8_t cardProbe() {
  cardSpi.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  pinMode(SD_CS, OUTPUT);
  cardSpi.beginTransaction(SPISettings(400000, MSBFIRST, SPI_MODE0));
  digitalWrite(SD_CS, HIGH);
  for (int i = 0; i < 10; i++)
    cardSpi.transfer(0xff);
  digitalWrite(SD_CS, LOW);
  static const uint8_t cmd0[] = {0x40, 0, 0, 0, 0, 0x95};
  for (uint8_t b : cmd0)
    cardSpi.transfer(b);
  uint8_t r = 0xff;
  for (int i = 0; i < 10 && r == 0xff; i++)
    r = cardSpi.transfer(0xff);
  digitalWrite(SD_CS, HIGH);
  cardSpi.transfer(0xff);
  cardSpi.endTransaction();
  return r;
}

// The card stopped answering (it happened once while a photo was saved): start it again and reopen the ROM. With the card lock held.
// Every restart prints a [card] line: the internal RAM it had, which step failed, and whether the card itself still answers.
static bool cardRemount(const char *why) {
  const uint32_t failsBefore = allocFails;
  const unsigned freeBefore = heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 largestBefore = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
  const uint32_t t0 = millis();
  if (romFile)
    romFile.close();
  cardSlotCardRestarting();  // a TamaSma Card's file is open on the same card
  SD.end();
  cardSpi.end();
  delay(50);
  cardSpi.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  const bool mounted = SD.begin(SD_CS, cardSpi, CARD_CLOCK_HZ);
  if (mounted)
    romFile = SD.open(ROM_PATH, "r+");  // one handle for reading pages and saving them: a second, opened per save, cost internal RAM
  const bool ok = mounted && romFile;
  const int probe = mounted ? -1 : cardProbe();
  Serial.printf("[card] restart (%s): %s in %u ms; internal free %u, largest block %u before; mount %s, file %s", why,
                ok ? "fine" : "FAILED", (unsigned)(millis() - t0), freeBefore, largestBefore, mounted ? "ok" : "failed",
                romFile ? "open" : "not open");
  if (probe >= 0)
    Serial.printf(", the card answers go-idle with 0x%02x (%s)", probe, probe == 0x01 ? "it is there" : "nothing");
  Serial.printf("; failed allocations %u (the last %u bytes, caps 0x%x)\n", (unsigned)(allocFails - failsBefore),
                (unsigned)allocFailSize, (unsigned)allocFailCaps);
  return ok;
}

// Diagnostics (serial 'C'): the same restart a failed read or save does, on purpose, while the game runs.
void romCacheRestartCard() {
  if (pack) {
    Serial.println("[card] the ROM is in flash: no card to restart");
    return;
  }
  romCacheLock();
  cardRemount("asked over serial");
  romCacheUnlock();
}

bool romCacheFailed() {
  return cardFailed;
}

bool romCacheOnCard() {
  return !pack && romFile;
}

static bool flashRomBegin() {
  const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, PACK_SUBTYPE, "smartrom");
  PackHeader header;
  if (!p || esp_partition_read(p, 0, &header, sizeof header) != ESP_OK || memcmp(header.magic, "SPK1", 4) ||
      header.pageCount != PAGE_COUNT || header.saveOffset + 2 * PAGE_BYTES > p->size) {
    return false;
  }
  packTable = (PackEntry *)heap_caps_malloc(PAGE_COUNT * sizeof(PackEntry), MALLOC_CAP_SPIRAM);
  slotOfPage = (uint16_t *)heap_caps_malloc(PAGE_COUNT * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
  uint16_t *map = (uint16_t *)heap_caps_malloc(PAGE_BYTES, MALLOC_CAP_SPIRAM);
  packInput = (uint8_t *)heap_caps_malloc(PAGE_BYTES, MALLOC_CAP_SPIRAM);
  packInflater = (tinfl_decompressor *)heap_caps_malloc(sizeof(tinfl_decompressor), MALLOC_CAP_SPIRAM);
  if (!packTable || !slotOfPage || !map || !packInput || !packInflater)
    return false;
  esp_partition_read(p, header.tableOffset, packTable, PAGE_COUNT * sizeof(PackEntry));

  saveMapOffset = header.saveOffset;
  saveSlotsOffset = saveMapOffset + PAGE_BYTES;
  slotCount = min<int>(MAX_SLOTS, (p->size - saveSlotsOffset) / PAGE_BYTES);
  esp_partition_read(p, saveMapOffset, map, PAGE_BYTES);
  memset(slotOfPage, 0xFF, PAGE_COUNT * sizeof(uint16_t));
  nextSlot = 0;
  while (nextSlot < slotCount && map[nextSlot] < PAGE_COUNT) {
    slotOfPage[map[nextSlot]] = nextSlot;
    nextSlot++;
  }
  free(map);
  pack = p;
  Serial.printf("[smart] ROM in flash: %d of %d save slots in use\n", nextSlot, slotCount);
  return true;
}

// The game saved while the ROM ran from flash goes into the card's /smart.bin, so moving the ROM to the card keeps the pet.
// The flash saves' checksum is kept in NVS: they are copied again only after they change (the game was played from flash
// since), never over saves the card made later.
static void carryFlashSavesToCard() {
  const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, PACK_SUBTYPE, "smartrom");
  PackHeader header;
  if (!p || esp_partition_read(p, 0, &header, sizeof header) != ESP_OK || memcmp(header.magic, "SPK1", 4) ||
      header.pageCount != PAGE_COUNT || header.saveOffset + 2 * PAGE_BYTES > p->size) {
    return;
  }
  uint16_t *map = (uint16_t *)heap_caps_malloc(PAGE_BYTES, MALLOC_CAP_SPIRAM);
  uint8_t *page = (uint8_t *)heap_caps_malloc(PAGE_BYTES, MALLOC_CAP_SPIRAM);
  if (!map || !page || esp_partition_read(p, header.saveOffset, map, PAGE_BYTES) != ESP_OK) {
    free(map);
    free(page);
    return;
  }
  const uint32_t slotsOffset = header.saveOffset + PAGE_BYTES;
  const int slots = min<int>(MAX_SLOTS, (p->size - slotsOffset) / PAGE_BYTES);
  int used = 0;
  uint32_t crc = 0;
  while (used < slots && map[used] < PAGE_COUNT) {
    if (esp_partition_read(p, slotsOffset + (uint32_t)used * PAGE_BYTES, page, PAGE_BYTES) != ESP_OK)
      break;
    crc = esp_rom_crc32_le(crc, (const uint8_t *)&map[used], sizeof map[used]);
    crc = esp_rom_crc32_le(crc, page, PAGE_BYTES);
    used++;
  }
  if (!used || prefs.isKey(CARRIED_KEY)) {  // once only: a later change in flash is an old game run while the card was away, not newer than the card's
    free(map);
    free(page);
    return;
  }
  File out = SD.open(ROM_PATH, "r+");
  const uint32_t base = out ? imageBase(out) : 0;
  bool ok = out && out.size() >= base + (size_t)PAGE_COUNT * PAGE_BYTES;
  for (int i = 0; ok && i < used; i++) {
    ok = esp_partition_read(p, slotsOffset + (uint32_t)i * PAGE_BYTES, page, PAGE_BYTES) == ESP_OK &&
         out.seek(base + (uint32_t)map[i] * PAGE_BYTES) && out.write(page, PAGE_BYTES) == PAGE_BYTES;
  }
  if (out)
    out.close();
  if (ok) {
    SD.remove("/smart.sav");  // a resume state (src/app/resume.cpp) belongs to the card's old pages, not these
    prefs.putUInt(CARRIED_KEY, crc);
    Serial.printf("[smart] the game saved in flash (%d pages) copied into %s\n", used, ROM_PATH);
  } else {
    Serial.printf("[smart] could not copy the game saved in flash into %s (it must be the whole 16 MB ROM)\n", ROM_PATH);
  }
  free(map);
  free(page);
}

// The page's saved copy if the game changed it, else its compressed original.
static bool flashReadPage(uint32_t page, uint8_t *out) {
  if (slotOfPage[page] != NO_SLOT)
    return esp_partition_read(pack, saveSlotsOffset + (uint32_t)slotOfPage[page] * PAGE_BYTES, out, PAGE_BYTES) == ESP_OK;
  const PackEntry &e = packTable[page];
  if (e.length == 0) {
    memset(out, 0xff, PAGE_BYTES);
    return true;
  }
  if (e.length == PAGE_BYTES)
    return esp_partition_read(pack, e.offset, out, PAGE_BYTES) == ESP_OK;
  if (e.length > PAGE_BYTES || esp_partition_read(pack, e.offset, packInput, e.length) != ESP_OK)
    return false;
  size_t inputBytes = e.length, outputBytes = PAGE_BYTES;
  tinfl_init(packInflater);
  const tinfl_status status = tinfl_decompress(packInflater, packInput, &inputBytes, out, out, &outputBytes,
                                               TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
  return status == TINFL_STATUS_DONE && outputBytes == PAGE_BYTES;
}

// A page keeps its slot once it has one. The map entry is written last, into erased flash: a power cut before it only loses
// this one save.
static bool flashSavePage(uint32_t page, const uint8_t *data) {
  const bool isNew = slotOfPage[page] == NO_SLOT;
  if (isNew && nextSlot >= slotCount) {
    Serial.println("[smart] the flash save area is full");
    return false;
  }
  const uint16_t slot = isNew ? (uint16_t)nextSlot : slotOfPage[page];
  const uint32_t offset = saveSlotsOffset + (uint32_t)slot * PAGE_BYTES;
  if (esp_partition_erase_range(pack, offset, PAGE_BYTES) != ESP_OK ||
      esp_partition_write(pack, offset, data, PAGE_BYTES) != ESP_OK) {
    return false;
  }
  if (isNew) {
    const uint16_t entry = (uint16_t)page;
    if (esp_partition_write(pack, saveMapOffset + (uint32_t)slot * sizeof entry, &entry, sizeof entry) != ESP_OK)
      return false;
    slotOfPage[page] = slot;
    nextSlot++;
  }
  return true;
}

// A buffer for a page: a new one while PSRAM lasts, else the next clean one in line.
static uint16_t *takeBuffer(uint32_t page, bool mayEvict) {
  if (poolCount < POOL_MAX_PAGES && heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > PSRAM_KEPT_FREE) {
    uint16_t *b = (uint16_t *)heap_caps_malloc(PAGE_BYTES, MALLOC_CAP_SPIRAM);
    if (b) {
      pool[poolCount] = b;
      poolPage[poolCount] = page;
      poolCount++;
      return b;
    }
  }
  if (!poolCount || !mayEvict)
    return NULL;
  for (int guard = 0; guard < poolCount && fl_dirty[poolPage[evictNext]];
       guard++) {  // dirty pages (the save area) stay until written
    evictNext = (evictNext + 1) % poolCount;
  }
  uint16_t *b = pool[evictNext];
  fl_tbl[poolPage[evictNext]] = NULL;
  poolPage[evictNext] = page;
  evictNext = (evictNext + 1) % poolCount;
  evicts++;
  return b;
}

// Called by the core when it touches a page that is not cached.
extern "C" uint16_t *fl_load(uint32_t page) {
  static uint16_t *erasedPage = NULL;
  const bool isRenderer = xTaskGetCurrentTaskHandle() == rendererTask;
  romCacheLock();
  uint16_t *b = fl_tbl[page];
  if (!b) {
    b = takeBuffer(page, !isRenderer);
    if (b) {
      const uint32_t t0 = millis(), offset = page * (uint32_t)PAGE_BYTES;
      bool known = true;  // the buffer holds what is stored
      if (pack) {
        if (!flashReadPage(page, (uint8_t *)b)) {
          Serial.printf("[smart] can't read ROM page %u from flash\n", (unsigned)page);
          memset(b, 0xff, PAGE_BYTES);
          known = false;
        }
      } else if (romBase + offset < romSize) {
        const size_t want = min<uint32_t>(PAGE_BYTES, romSize - romBase - offset);
        size_t got = romFile.seek(romBase + offset) ? romFile.read((uint8_t *)b, want) : 0;
        for (int tries = 0; got < want && tries < 3 && !cardFailed; tries++) {  // a page read as 0xff would run as code: never
          Serial.printf("[smart] card read failed at page %u: restarting the card\n", (unsigned)page);
          got = cardRemount("page read failed") && romFile.seek(romBase + offset) ? romFile.read((uint8_t *)b, want) : 0;
        }
        if (got < want) {
          known = false;
          cardFailed = true;
          Serial.println("[smart] the card does not answer: the game stops (nothing more is saved)");
        }
        if (got < PAGE_BYTES)
          memset((uint8_t *)b + got, 0xff, PAGE_BYTES - got);
      } else {
        memset(b, 0xff, PAGE_BYTES);
      }
      noteStored(page, b, known);
      loads++;
      loadMs += millis() - t0;
      fl_tbl[page] = b;
    }
  }
  romCacheUnlock();
  if (!b) {  // no buffer to be had: an erased page
    if (!erasedPage) {
      erasedPage = (uint16_t *)heap_caps_malloc(PAGE_BYTES, MALLOC_CAP_SPIRAM);
      for (int i = 0; i < PAGE_BYTES / 2; i++)
        erasedPage[i] = 0xffff;
    }
    return erasedPage;
  }
  return b;
}

bool romCacheDirty() {
  if (!fl_any_dirty)
    return false;
  for (int p = 0; p < PAGE_COUNT; p++) {
    if (fl_dirty[p])
      return true;
  }
  fl_any_dirty = 0;
  return false;
}

bool romCacheFormatCard() {
  romCacheLock();
  SD.end();
  cardSpi.end();
  cardSpi.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  const bool ok = SD.begin(SD_CS, cardSpi, CARD_CLOCK_HZ, "/sd", 5, true);  // formats only when there is no file system it can read
  if (!ok)
    cardSpi.end();
  romCacheUnlock();
  return ok;
}

bool romCacheSaveStep() {
  for (int p = 0; p < PAGE_COUNT; p++) {
    if (!fl_dirty[p] || !fl_tbl[p])
      continue;
    fl_dirty[p] = 0;  // cleared before the copy: a write that lands while the page is being saved marks it again
    romCacheLock();
    const uint16_t *data = fl_tbl[p];
    if (saveCopy) {
      memcpy(saveCopy, fl_tbl[p], PAGE_BYTES);
      data = saveCopy;
    }
    const uint32_t crc = pageCrc(data);
    if (saveCopy && savedCrcKnown[p] && savedCrc[p] == crc && !saveUnchanged) {  // the game wrote back what was there: nothing to save
      savesSkipped++;
      romCacheUnlock();
      Serial.printf("[smart] page %d unchanged: not written (%u skipped)\n", p, (unsigned)savesSkipped);
      return true;
    }
    bool ok = false;
    if (pack) {
      ok = flashSavePage(p, (const uint8_t *)data);
    } else {
      for (int tries = 0; !ok && tries < 2 && !cardFailed; tries++) {
        if (tries)
          cardRemount("save failed");  // the card stopped answering: start it again once
        if (romFile) {
          ok = romFile.seek(romBase + (uint32_t)p * PAGE_BYTES) && romFile.write((const uint8_t *)data, PAGE_BYTES) == PAGE_BYTES;
          if (ok)
            romFile.flush();  // on the card now, not only in the file system's buffer
        }
      }
    }
    if (saveCopy) {
      savedCrc[p] = crc;
      savedCrcKnown[p] = ok;  // a failed write may have left anything on the card
    }
    romCacheUnlock();
    if (ok) {
      Serial.printf("[smart] saved page %d\n", p);
      return true;
    }
    fl_dirty[p] = 1;
    fl_any_dirty = 1;
    Serial.println("[smart] SAVE WRITE FAILED");
    return false;
  }
  return false;
}

// Diagnostics (serial 'Z'): what a photo does to the card, many times over. Each round re-saves `perRound` pages the cache already holds,
// with their contents unchanged (the saved game cannot change), and reads `perRound` pages that are not cached, interleaved. Every
// save and read is timed; failures are counted. Runs with the game stopped (the console's loop task).
void romCacheStress(int rounds, int perRound) {
  uint32_t saves = 0, reads = 0, saveFails = 0, readFails = 0, slowestSave = 0, slowestRead = 0;
  uint16_t *scratch = (uint16_t *)heap_caps_malloc(PAGE_BYTES, MALLOC_CAP_SPIRAM);
  if (!scratch || pack)
    return;
  int nextCached = 0, nextUncached = 0;
  saveUnchanged = true;
  for (int r = 0; r < rounds && !cardFailed; r++) {
    for (int k = 0; k < perRound; k++) {
      while (nextCached < PAGE_COUNT * 2 && !fl_tbl[nextCached % PAGE_COUNT])
        nextCached++;
      const int p = nextCached++ % PAGE_COUNT;
      if (fl_tbl[p]) {
        fl_dirty[p] = 1;
        fl_any_dirty = 1;
        const uint32_t t0 = millis();
        const bool ok = romCacheSaveStep();
        const uint32_t ms = millis() - t0;
        saves++;
        saveFails += !ok;
        slowestSave = max(slowestSave, ms);
      }
      while (nextUncached < PAGE_COUNT * 2 && fl_tbl[nextUncached % PAGE_COUNT])
        nextUncached++;
      const uint32_t q = nextUncached++ % PAGE_COUNT, offset = q * (uint32_t)PAGE_BYTES;
      romCacheLock();
      const uint32_t t1 = millis();
      const bool got = romFile.seek(romBase + offset) && romFile.read((uint8_t *)scratch, PAGE_BYTES) == PAGE_BYTES;
      const uint32_t ms = millis() - t1;
      romCacheUnlock();
      reads++;
      readFails += !got;
      slowestRead = max(slowestRead, ms);
    }
    if (r % 10 == 9)
      Serial.printf("[stress] round %d: saves %u (failed %u, slowest %u ms), reads %u (failed %u, slowest %u ms)\n", r + 1,
                    (unsigned)saves, (unsigned)saveFails, (unsigned)slowestSave, (unsigned)reads, (unsigned)readFails,
                    (unsigned)slowestRead);
  }
  saveUnchanged = false;
  free(scratch);
  Serial.printf("[stress] done: saves %u (failed %u, slowest %u ms), reads %u (failed %u, slowest %u ms), card %s\n", (unsigned)saves,
                (unsigned)saveFails, (unsigned)slowestSave, (unsigned)reads, (unsigned)readFails, (unsigned)slowestRead,
                cardFailed ? "FAILED" : "fine");
}

void romCacheSaveAll() {
  for (int i = 0; i < SAVE_BATCH; i++) {
    if (!romCacheSaveStep())
      break;
  }
}

RomStatus romCacheBegin() {
  cardMutex = xSemaphoreCreateMutex();
  heap_caps_register_failed_alloc_callback(noteFailedAlloc);
  fl_tbl = (uint16_t **)heap_caps_calloc(PAGE_COUNT, sizeof(uint16_t *), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  pool = (uint16_t **)heap_caps_malloc(POOL_MAX_PAGES * sizeof(uint16_t *), MALLOC_CAP_SPIRAM);
  poolPage = (uint16_t *)heap_caps_malloc(POOL_MAX_PAGES * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
  fl_dirty = (uint8_t *)heap_caps_calloc(PAGE_COUNT, 1, MALLOC_CAP_SPIRAM);
  savedCrc = (uint32_t *)heap_caps_calloc(PAGE_COUNT, sizeof(uint32_t), MALLOC_CAP_SPIRAM);
  savedCrcKnown = (uint8_t *)heap_caps_calloc(PAGE_COUNT, 1, MALLOC_CAP_SPIRAM);
  saveCopy = (uint16_t *)heap_caps_malloc(PAGE_BYTES, MALLOC_CAP_SPIRAM);
  if (!savedCrc || !savedCrcKnown || !saveCopy) {  // without them every save is written, as before
    free(savedCrc);
    free(savedCrcKnown);
    free(saveCopy);
    savedCrc = NULL;
    savedCrcKnown = NULL;
    saveCopy = NULL;
  }
  cardSpi.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  if (!SD.begin(SD_CS, cardSpi, CARD_CLOCK_HZ)) {
    Serial.println("[smart] no SD card");
    cardSpi.end();
    if (prefs.getBool(ON_CARD_KEY, false) || prefs.isKey(CARRIED_KEY))
      return RomStatus::NoCard;  // the game lives on the card now: the old copy in flash would be an older pet
    return flashRomBegin() ? RomStatus::Ready : RomStatus::NoCard;
  }
  if (SD.exists(ROM_PATH))
    carryFlashSavesToCard();  // before the file is opened for reading: nothing of it is buffered yet
  romFile = SD.open(ROM_PATH, "r+");  // one handle for reading pages and saving them: a second, opened per save, cost internal RAM
  if (!romFile) {
    if (!prefs.getBool(ON_CARD_KEY, false) && !prefs.isKey(CARRIED_KEY) && flashRomBegin())
      return RomStatus::Ready;
    Serial.printf("[smart] %s not found (card free %llu MB): send it with tools/sdput.py\n", ROM_PATH,
                  (unsigned long long)((SD.totalBytes() - SD.usedBytes()) >> 20));
    return RomStatus::FileMissing;
  }
  romSize = romFile.size();
  romBase = imageBase(romFile);
  Serial.printf("[smart] %s: %u bytes\n", ROM_PATH, (unsigned)romSize);
  if (!prefs.getBool(ON_CARD_KEY, false))
    prefs.putBool(ON_CARD_KEY, true);
  return RomStatus::Ready;
}
