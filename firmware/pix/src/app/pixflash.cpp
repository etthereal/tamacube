#include "pixflash.h"

#include <Preferences.h>
#include <SD.h>
#include <SPI.h>
#include <TamaBoard.h>
#include <esp_rom_crc.h>

#include "core.h"

constexpr uint32_t CARD_CLOCK_HZ = 20000000;  // as the Smart app
constexpr int PAGES = PIX_FLASH_PAGES;        // 2048
constexpr int WINDOW_FIRST = 0x11, WINDOW_LAST = 0x110;  // the core's main code: flash 0x11000..0x110FFF, kept once loaded
constexpr int SETTINGS_FIRST = 0x7FC, SETTINGS_LAST = 0x7FF;  // the toy's settings, two copies of 0x2000 bytes
constexpr int READ_TRIES = 3, WRITE_TRIES = 2;

static SPIClass cardSpi(HSPI);
static File romFile;
static SemaphoreHandle_t cardMutex = NULL;

static uint8_t *slab = nullptr;   // the slots (PSRAM)
static int slotCount = 0, slotsUsed = 0, evictNext = 0;
static int16_t *slotOfPage;       // page -> slot, -1 = not cached (PSRAM: looked at only when the core asks for a page it does not hold)
static int16_t *pageOfSlot;       // slot -> page, -1 = free
static uint32_t *savedCrc;        // per page: checksum of what the file holds, as last read or written (PSRAM)
static uint8_t *savedCrcKnown;    // 0: not known (never read, or the last read or write failed)
static uint8_t *scratch;          // one page, for reading back before the first write after a mount (PSRAM)
static volatile bool cardFailed = false, fileChanged = false;
static bool verifyBeforeWrite = true;  // the first write after a mount reads the page back first (see pixflash.h)
static uint32_t loads = 0, loadMs = 0, evictions = 0, writes = 0, skipped = 0, remounts = 0;
static uint64_t writesSeen = 0;
static uint32_t writesChangedMs = 0;

static uint32_t crcOf(const uint8_t *page) {
  return esp_rom_crc32_le(0, page, PIX_PAGE_BYTES);
}
static bool resident(int page) {
  return page >= WINDOW_FIRST && page <= WINDOW_LAST;
}
static uint8_t *slotMemory(int slot) {
  return slab + (size_t)slot * PIX_PAGE_BYTES;
}

void pixFlashLock() {
  xSemaphoreTakeRecursive(cardMutex, portMAX_DELAY);
}
void pixFlashUnlock() {
  xSemaphoreGiveRecursive(cardMutex);
}

bool pixFlashFailed() {
  return cardFailed;
}
bool pixFlashFileChanged() {
  return fileChanged;
}

// The card stopped answering (it happened on the Smart, always during a save): start it again and reopen the file. With the lock held.
static bool cardRemount(const char *why) {
  const uint32_t t0 = millis();
  if (romFile)
    romFile.close();
  SD.end();
  cardSpi.end();
  delay(50);
  cardSpi.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  const bool mounted = SD.begin(SD_CS, cardSpi, CARD_CLOCK_HZ);
  if (mounted)
    romFile = SD.open(PIX_ROM_PATH, "r+");
  remounts++;
  verifyBeforeWrite = true;  // it may be another card now
  Serial.printf("[card] restart (%s): %s in %u ms; mount %s, file %s; internal free %u\n", why,
                mounted && romFile ? "fine" : "FAILED", (unsigned)(millis() - t0), mounted ? "ok" : "failed",
                romFile ? "open" : "not open", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  return mounted && romFile;
}

// For the power survey (survey.h). The card draws about 22 mA for as long as it has power and nothing lets it rest (16 November:
// the step in the cell's voltage as the owner took it out). The SD library ends every access by raising the card's select line
// and nothing more; a card is only sure to finish, let go of its data line and drop to its standby after eight more clocks.
// pixFlashCardTouch: one real read, leaving the card as the library leaves it. pixFlashCardRest: those clocks (ten bytes of them).
void pixFlashCardTouch() {
  static uint8_t sector[512];
  static uint32_t turn = 0;
  pixFlashLock();
  if (romFile && romFile.seek((turn++ % 64) * PIX_PAGE_BYTES))
    romFile.read(sector, sizeof sector);
  pixFlashUnlock();
}

void pixFlashCardRest() {
  pixFlashLock();
  cardSpi.beginTransaction(SPISettings(400000, MSBFIRST, SPI_MODE0));
  digitalWrite(SD_CS, HIGH);
  for (int i = 0; i < 10; i++)
    cardSpi.transfer(0xFF);
  cardSpi.endTransaction();
  pixFlashUnlock();
}

// Serial c: what the card is and what is on it (the owner asked how full it is, to choose another card: 16 November).
static uint64_t folderBytes(File &folder, int depth, uint32_t *files) {
  uint64_t sum = 0;
  for (File f = folder.openNextFile(); f; f = folder.openNextFile()) {
    if (!f.isDirectory()) {
      sum += f.size();
      (*files)++;
    } else if (depth < 4) {
      sum += folderBytes(f, depth + 1, files);
    }
    f.close();
  }
  return sum;
}

void pixFlashCardReport() {
  pixFlashLock();
  const uint64_t total = SD.totalBytes(), used = SD.usedBytes();
  Serial.printf("[card] type %d (1 MMC, 2 SD, 3 SDHC or SDXC), card %llu MB; file system %llu MB, used %llu MB, free %llu MB\n", (int)SD.cardType(),
                SD.cardSize() >> 20, total >> 20, used >> 20, (total - used) >> 20);
  File root = SD.open("/");
  uint64_t listed = 0;
  for (File f = root ? root.openNextFile() : File(); f; f = root.openNextFile()) {
    if (f.isDirectory()) {
      uint32_t files = 0;
      const uint64_t bytes = folderBytes(f, 1, &files);
      listed += bytes;
      Serial.printf("[card]   /%s/  %u files, %llu KB\n", f.name(), (unsigned)files, (bytes + 1023) >> 10);
    } else {
      listed += f.size();
      Serial.printf("[card]   /%s  %llu KB\n", f.name(), ((uint64_t)f.size() + 1023) >> 10);
    }
    f.close();
  }
  if (root)
    root.close();
  Serial.printf("[card] files listed: %llu MB in all\n", listed >> 20);
  pixFlashUnlock();
}

void pixFlashRestartCard(const char *why) {
  pixFlashLock();
  cardRemount(why);
  pixFlashUnlock();
}

// ---- the whole card over USB (tools/cardcopy.py) ----------------------------------------------------------------------------------
// 16 November: the card draws most of the board's sleep current and the owner has no card reader, so everything on it goes to the
// PC and from there onto another card through the board. Serial l: every file and folder, in the folders' own order.
bool pixFlashCardThere() {
  return cardMutex != NULL;
}

static void listFolder(File &folder, const String &base, int depth, uint32_t *files, uint64_t *bytes) {
  for (File f = folder.openNextFile(); f; f = folder.openNextFile()) {
    const String path = base + "/" + f.name();
    if (f.isDirectory()) {
      Serial.printf("[ls] dir %s\n", path.c_str());
      if (depth < 6)
        listFolder(f, path, depth + 1, files, bytes);
      else
        Serial.printf("[ls] TOO DEEP %s\n", path.c_str());
    } else {
      Serial.printf("[ls] %u %s\n", (unsigned)f.size(), path.c_str());
      (*files)++;
      *bytes += f.size();
    }
    f.close();
  }
}

void pixFlashCardList() {
  pixFlashLock();
  uint32_t files = 0;
  uint64_t bytes = 0;
  File root = SD.open("/");
  const bool mounted = (bool)root;
  if (mounted) {
    listFolder(root, "", 1, &files, &bytes);
    root.close();
  }
  Serial.printf("[ls] end: %u files, %llu bytes%s\n", (unsigned)files, bytes, mounted ? "" : " (no card)");
  pixFlashUnlock();
}

// Serial O/path: the file to the PC as the Smart app sends it ("[sdget] <bytes>", the bytes, "[sdget] crc <crc>, <n> bytes left";
// tools/sdget.py reads it too), with flow control. Serial o/path: only its size and checksum, as the card gives the file back
// ("[sdcrc] <bytes> <crc> <path>"): the check after a file was written. The game's own image is read through its one open handle.
void pixFlashCardSend(const char *path, bool crcOnly) {
  const char *tag = crcOnly ? "sdcrc" : "sdget";
  pixFlashLock();
  const bool own = romFile && !strcasecmp(path, PIX_ROM_PATH);
  if (own)
    romFile.flush();
  File other = own ? File() : SD.open(path, FILE_READ);
  File &f = own ? romFile : other;
  uint8_t *buffer = (uint8_t *)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
  if (!f || f.isDirectory() || !buffer || (own && !f.seek(0))) {
    Serial.printf("[%s] FAILED: %s %s\n", tag, !buffer ? "no memory for" : "no such file:", path);
  } else {
    const uint32_t size = f.size();
    uint32_t crc = 0, left = size, lastSentMs = millis();
    bool stalled = false;
    if (!crcOnly)
      Serial.printf("[sdget] %u\n", (unsigned)size);
    while (left && !stalled) {
      const size_t chunk = f.read(buffer, min<uint32_t>(left, 4096));
      if (!chunk)
        break;
      crc = esp_rom_crc32_le(crc, buffer, chunk);
      for (size_t sent = 0; !crcOnly && sent < chunk;) {
        const size_t room = min<size_t>(chunk - sent, (size_t)Serial.availableForWrite());
        const size_t k = room ? Serial.write(buffer + sent, room) : 0;
        sent += k;
        if (k) {
          lastSentMs = millis();
        } else if (millis() - lastSentMs > 5000) {  // nobody reads any more
          stalled = true;
          break;
        } else {
          delay(1);
        }
      }
      left -= (uint32_t)chunk;
    }
    if (crcOnly)
      Serial.printf("[sdcrc] %u %08x %s%s\n", (unsigned)(size - left), (unsigned)crc, path, left ? " READ FAILED" : "");
    else
      Serial.printf("\n[sdget] crc %08x, %u bytes left\n", (unsigned)crc, (unsigned)left);
  }
  if (other)
    other.close();
  free(buffer);
  pixFlashUnlock();
}

// Serial E: the card is let go of, so that it can be taken out with the board running (the toy must be held: pix.ino). Serial m:
// the card in the slot is started and the game's image opened again, as after a card failure. Never formats.
void pixFlashCardEject() {
  pixFlashLock();
  if (romFile)
    romFile.close();
  SD.end();
  cardSpi.end();
  Serial.println("[card] let go of: it can be taken out");
  pixFlashUnlock();
}

bool pixFlashCardMount() {
  pixFlashLock();
  const bool ok = cardRemount("asked over serial");
  const uint64_t total = SD.totalBytes(), used = SD.usedBytes();
  Serial.printf("[card] mounted: type %d, card %llu MB, file system %llu MB, free %llu MB; %s %s\n", (int)SD.cardType(), SD.cardSize() >> 20,
                total >> 20, (total - used) >> 20, PIX_ROM_PATH, ok ? "open" : "NOT open");
  pixFlashUnlock();
  return ok;
}

// One page from the file, with retries. False: the card does not answer (cardFailed is then set).
static bool readPage(int page, uint8_t *out) {
  bool ok = false;
  pixFlashLock();
  for (int tries = 0; !ok && tries < READ_TRIES && !cardFailed; tries++) {
    if (tries && !cardRemount("page read failed"))
      continue;
    ok = romFile && romFile.seek((uint32_t)page * PIX_PAGE_BYTES) && romFile.read(out, PIX_PAGE_BYTES) == PIX_PAGE_BYTES;
  }
  if (!ok && !cardFailed) {
    cardFailed = true;
    Serial.printf("[pix] page %d cannot be read: the card does not answer, the toy stops (nothing more is saved)\n", page);
  }
  pixFlashUnlock();
  return ok;
}

// One page into the file. False: not written (the card failed, or the file is not the one the board read).
static bool writePage(int page, const uint8_t *data) {
  if (cardFailed || fileChanged)
    return false;
  pixFlashLock();
  if (verifyBeforeWrite && savedCrcKnown[page]) {
    bool got = romFile && romFile.seek((uint32_t)page * PIX_PAGE_BYTES) && romFile.read(scratch, PIX_PAGE_BYTES) == PIX_PAGE_BYTES;
    if (!got && cardRemount("read-back failed"))
      got = romFile.seek((uint32_t)page * PIX_PAGE_BYTES) && romFile.read(scratch, PIX_PAGE_BYTES) == PIX_PAGE_BYTES;
    if (!got) {
      cardFailed = true;
      pixFlashUnlock();
      Serial.println("[pix] the card does not answer: nothing more is saved");
      return false;
    }
    if (crcOf(scratch) != savedCrc[page]) {
      fileChanged = true;
      pixFlashUnlock();
      Serial.printf("[pix] %s on the card is not the file the toy was running from (page %d differs): nothing is written into it\n",
                    PIX_ROM_PATH, page);
      return false;
    }
    verifyBeforeWrite = false;
  }
  bool ok = false;
  for (int tries = 0; !ok && tries < WRITE_TRIES && !cardFailed; tries++) {
    if (tries && !cardRemount("save failed"))
      continue;
    ok = romFile && romFile.seek((uint32_t)page * PIX_PAGE_BYTES) && romFile.write(data, PIX_PAGE_BYTES) == PIX_PAGE_BYTES;
    if (ok)
      romFile.flush();  // on the card now, not only in the file system's buffer
  }
  savedCrc[page] = crcOf(data);
  savedCrcKnown[page] = ok;  // a failed write may have left anything in the file
  if (!ok) {
    cardFailed = true;
    Serial.printf("[pix] SAVE OF PAGE %d FAILED: the card does not answer, nothing more is saved\n", page);
  }
  pixFlashUnlock();
  if (ok)
    writes++;
  return ok;
}

// A slot for a page: an unused one, else a clean page that is not part of the main code gives its slot up (the core is told to forget
// it). If every slot holds main code or a changed page, a changed page is written back first so that it can go.
static int takeSlot() {
  if (slotsUsed < slotCount)
    return slotsUsed++;
  static uint8_t dirty[PAGES / 8];
  memset(dirty, 0, sizeof dirty);
  for (int n = pix_flash_dirty(0); n >= 0; n = pix_flash_dirty(n + 1))
    dirty[n >> 3] |= (uint8_t)(1 << (n & 7));
  for (int pass = 0; pass < 2; pass++) {
    for (int guard = 0; guard < slotCount; guard++) {
      const int slot = evictNext;
      evictNext = (evictNext + 1) % slotCount;
      const int page = pageOfSlot[slot];
      if (page < 0)
        return slot;
      if (resident(page))
        continue;
      if (dirty[page >> 3] & (1 << (page & 7))) {
        if (!pass || !writePage(page, slotMemory(slot)))
          continue;
        pix_flash_clean(page);
      }
      pix_flash_forget(page);
      slotOfPage[page] = -1;
      pageOfSlot[slot] = -1;
      evictions++;
      return slot;
    }
  }
  return -1;
}

uint8_t *pixFlashPage(void *, uint32_t n) {
  if (n >= (uint32_t)PAGES || cardFailed)
    return nullptr;
  if (slotOfPage[n] >= 0)
    return slotMemory(slotOfPage[n]);
  const int slot = takeSlot();
  if (slot < 0) {
    Serial.printf("[pix] no slot for flash page %u: every one holds main code or an unsaved change\n", (unsigned)n);
    return nullptr;
  }
  uint8_t *p = slotMemory(slot);
  const uint32_t t0 = millis();
  if (!readPage((int)n, p)) {
    savedCrcKnown[n] = 0;
    return nullptr;  // the core stops at this access: it never runs on bytes the card did not give
  }
  loadMs += millis() - t0;
  loads++;
  savedCrc[n] = crcOf(p);
  savedCrcKnown[n] = 1;
  slotOfPage[n] = (int16_t)slot;
  pageOfSlot[slot] = (int16_t)n;
  return p;
}

int pixFlashWriteBack(int maxPages) {
  int done = 0, left = 0;
  for (int n = pix_flash_dirty(0); n >= 0; n = pix_flash_dirty(n + 1)) {
    const int slot = slotOfPage[n];
    if (slot < 0) {  // cannot happen (a changed page keeps its slot), but a page with no contents must not stay "changed" for ever
      pix_flash_clean(n);
      continue;
    }
    if (maxPages >= 0 && done >= maxPages) {
      left++;
      continue;
    }
    const uint8_t *data = slotMemory(slot);
    if (savedCrcKnown[n] && savedCrc[n] == crcOf(data)) {  // the toy wrote back what was there: nothing to save
      pix_flash_clean(n);
      skipped++;
      continue;
    }
    if (writePage(n, data)) {  // only now clean: a page that could not be written stays changed
      pix_flash_clean(n);
      done++;
      Serial.printf("[pix] saved page %d\n", n);
    } else {
      left++;
      if (cardFailed || fileChanged)
        maxPages = 0;  // the rest waits: nothing will go through now
    }
  }
  return left;
}

bool pixFlashWriteDue(uint32_t quietMs) {
  const uint64_t seen = arm_flash_writes() + pix_stat(PIX_STAT_ERASES);
  const uint32_t ms = millis();
  static bool maybeDirty = true;  // the scan of 2048 bits runs every loop pass otherwise: only after the toy wrote
  if (seen != writesSeen) {
    writesSeen = seen;
    writesChangedMs = ms;
    maybeDirty = true;
  }
  if (cardFailed || fileChanged || !maybeDirty)
    return false;
  if (pix_flash_dirty(0) < 0) {
    maybeDirty = false;
    return false;
  }
  return !pix_power() || ms - writesChangedMs >= quietMs;
}

uint32_t pixFlashSettingsCrc() {
  uint32_t crc = 0;
  pixFlashLock();
  for (int page = SETTINGS_FIRST; page <= SETTINGS_LAST; page++) {
    if (!romFile || !romFile.seek((uint32_t)page * PIX_PAGE_BYTES) || romFile.read(scratch, PIX_PAGE_BYTES) != PIX_PAGE_BYTES) {
      crc = 0;
      break;
    }
    crc = esp_rom_crc32_le(crc, scratch, PIX_PAGE_BYTES);
  }
  pixFlashUnlock();
  return crc;
}

// The main code, all 256 pages of it, read ahead on the other processor core while the rest of the board starts (pixFlashBegin starts
// this, pixFlashLoaded waits for it). The toy copies the whole of it at every power-up and wake-up, and asked for a page at a time that
// was 272 reads of 3 ms inside one frame; the card's SPI gives no more than about 1.2 MB a second however it is asked, so the gain is
// only in not making the toy wait for it. Until pixFlashLoaded returns, nothing else touches the cache: the slots are handed out in
// order, so a run of pages is one stretch of the slab. A read that fails stops this; the pages not loaded come through pixFlashPage,
// with its retries.
static TaskHandle_t aheadTask = NULL;
static SemaphoreHandle_t aheadDone = NULL;
static int aheadPages = 0;
static uint32_t aheadMs = 0;

static void loadMainCode() {
  constexpr int RUN = 16;  // 64 KB a read
  const uint32_t t0 = millis();
  pixFlashLock();
  for (int page = WINDOW_FIRST; page <= WINDOW_LAST; page += RUN) {
    const int n = min(RUN, WINDOW_LAST + 1 - page);
    const size_t bytes = (size_t)n * PIX_PAGE_BYTES;
    if (slotsUsed + n > slotCount)
      break;
    uint8_t *p = slotMemory(slotsUsed);
    if (!romFile.seek((uint32_t)page * PIX_PAGE_BYTES) || romFile.read(p, bytes) != bytes)
      break;
    for (int i = 0; i < n; i++, p += PIX_PAGE_BYTES) {
      savedCrc[page + i] = crcOf(p);
      savedCrcKnown[page + i] = 1;
      slotOfPage[page + i] = (int16_t)slotsUsed;
      pageOfSlot[slotsUsed++] = (int16_t)(page + i);
    }
    aheadPages += n;
  }
  pixFlashUnlock();
  aheadMs = millis() - t0;
}

// The pages of the image the game used the last times it ran, other than the main code (pixFlashRemember keeps the list in NVS, a bit
// a page, by game): read ahead after the main code, in runs, into the next slots. Without this the first opening of every screen
// after a start fetched its pages from the card inside the frame that loads the screen: 13 reads, 44 ms, in the frame the toy was
// already 90 ms behind for (v3's FEED, 13 November), and the confirm jingle ran dry. Some slots are left free for new pages.
constexpr int REMEMBER_MAX = 400, REMEMBER_FREE_SLOTS = 64;
constexpr const char *REMEMBER_KEY = "pxpg";
static uint8_t remembered[PAGES / 8];
static int rememberedLoaded = 0;
static uint32_t rememberedMs = 0;

static bool isRemembered(int page) {
  return page < PAGES && (remembered[page >> 3] >> (page & 7) & 1) && !resident(page) && slotOfPage[page] < 0;
}

static void loadRemembered() {
  constexpr int RUN = 16;
  const uint32_t t0 = millis();
  pixFlashLock();
  for (int page = 0; page < PAGES; page++) {
    if (!isRemembered(page))
      continue;
    int n = 1;
    while (n < RUN && isRemembered(page + n))
      n++;
    const size_t bytes = (size_t)n * PIX_PAGE_BYTES;
    if (slotsUsed + n + REMEMBER_FREE_SLOTS > slotCount)
      break;
    uint8_t *p = slotMemory(slotsUsed);
    if (!romFile.seek((uint32_t)page * PIX_PAGE_BYTES) || romFile.read(p, bytes) != bytes)
      break;  // the rest comes as the toy asks, with pixFlashPage's retries
    for (int i = 0; i < n; i++, p += PIX_PAGE_BYTES) {
      savedCrc[page + i] = crcOf(p);
      savedCrcKnown[page + i] = 1;
      slotOfPage[page + i] = (int16_t)slotsUsed;
      pageOfSlot[slotsUsed++] = (int16_t)(page + i);
    }
    rememberedLoaded += n;
    page += n - 1;
  }
  pixFlashUnlock();
  rememberedMs = millis() - t0;
}

// The list for the next start: the pages in the cache now, with those remembered before as long as that stays a list the slots can
// hold (else only those in the cache now). Written to NVS only when it changed. From the loop task, the toy off or being left.
void pixFlashRemember() {
  extern Preferences prefs;  // pix.ino
  static uint8_t now[PAGES / 8], both[PAGES / 8];
  if (!slotOfPage || cardFailed)
    return;
  int inCache = 0, inBoth = 0;
  memset(now, 0, sizeof now);
  for (int page = 0; page < PAGES; page++) {
    if (slotOfPage[page] >= 0 && !resident(page)) {
      now[page >> 3] |= (uint8_t)(1 << (page & 7));
      inCache++;
    }
  }
  for (int i = 0; i < PAGES / 8; i++) {
    both[i] = now[i] | remembered[i];
    inBoth += __builtin_popcount(both[i]);
  }
  const uint8_t *keep = inBoth <= REMEMBER_MAX ? both : now;
  if (inCache > REMEMBER_MAX || !memcmp(keep, remembered, sizeof remembered))
    return;  // (more in use than the list may hold: it stays as it was)
  memcpy(remembered, keep, sizeof remembered);
  prefs.putBytes(gameKey(REMEMBER_KEY), remembered, sizeof remembered);
  Serial.printf("[pix] flash pages remembered for the next start: %d\n", inBoth <= REMEMBER_MAX ? inBoth : inCache);
}

static void aheadMain(void *) {
  loadMainCode();
  loadRemembered();
  xSemaphoreGive(aheadDone);
  vTaskSuspend(NULL);  // pixFlashLoaded deletes it: a task deleted from outside gives its stack back at once
}

void pixFlashLoaded() {
  if (!aheadDone)
    return;
  if (aheadTask) {
    xSemaphoreTake(aheadDone, portMAX_DELAY);
    delay(2);  // it is suspended by now
    vTaskDelete(aheadTask);
    aheadTask = NULL;
  }
  vSemaphoreDelete(aheadDone);
  aheadDone = NULL;
  loads += aheadPages + rememberedLoaded;
  loadMs += aheadMs + rememberedMs;
  Serial.printf("[pix] pages the game used before: %d read ahead in %u ms\n", rememberedLoaded, (unsigned)rememberedMs);
  Serial.printf("[pix] main code: %d of %d pages read ahead in %u ms\n", aheadPages, WINDOW_LAST + 1 - WINDOW_FIRST, (unsigned)aheadMs);
}

PixRomStatus pixFlashBegin(int slots) {
  cardMutex = xSemaphoreCreateRecursiveMutex();
  slab = (uint8_t *)heap_caps_malloc((size_t)slots * PIX_PAGE_BYTES, MALLOC_CAP_SPIRAM);
  slotOfPage = (int16_t *)heap_caps_malloc(PAGES * sizeof(int16_t), MALLOC_CAP_SPIRAM);  // internal RAM is the program RAM's
  pageOfSlot = (int16_t *)heap_caps_malloc((size_t)slots * sizeof(int16_t), MALLOC_CAP_SPIRAM);
  savedCrc = (uint32_t *)heap_caps_calloc(PAGES, sizeof(uint32_t), MALLOC_CAP_SPIRAM);
  savedCrcKnown = (uint8_t *)heap_caps_calloc(PAGES, 1, MALLOC_CAP_SPIRAM);
  scratch = (uint8_t *)heap_caps_malloc(PIX_PAGE_BYTES, MALLOC_CAP_SPIRAM);
  if (!slab || !slotOfPage || !pageOfSlot || !savedCrc || !savedCrcKnown || !scratch)
    return PixRomStatus::NoMemory;
  slotCount = slots;
  for (int i = 0; i < PAGES; i++)
    slotOfPage[i] = -1;
  for (int i = 0; i < slots; i++)
    pageOfSlot[i] = -1;

  cardSpi.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  if (!SD.begin(SD_CS, cardSpi, CARD_CLOCK_HZ)) {  // never formats (format_if_empty is false)
    Serial.println("[pix] no microSD card");
    cardSpi.end();
    return PixRomStatus::NoCard;
  }
  if (!SD.exists(PIX_ROM_PATH)) {
    Serial.printf("[pix] %s is not on the card\n", PIX_ROM_PATH);
    return PixRomStatus::FileMissing;
  }
  romFile = SD.open(PIX_ROM_PATH, "r+");  // the one handle: reads and saves (a second one per save cost internal RAM on the Smart)
  const uint32_t size = romFile ? romFile.size() : 0;
  Serial.printf("[pix] %s: %u bytes; cache %d pages (%u KB)\n", PIX_ROM_PATH, (unsigned)size, slots, (unsigned)(slots * 4));
  if (size != PIX_ROM_BYTES) {
    if (romFile)
      romFile.close();
    return PixRomStatus::WrongSize;
  }
  {
    Preferences p;  // its own handle: pix.ino opens the shared one after the card
    memset(remembered, 0, sizeof remembered);
    if (p.begin("tama", true)) {
      if (p.getBytes(gameKey(REMEMBER_KEY), remembered, sizeof remembered) != sizeof remembered)
        memset(remembered, 0, sizeof remembered);
      p.end();
    }
  }
  aheadDone = xSemaphoreCreateBinary();
  if (!aheadDone || xTaskCreatePinnedToCore(aheadMain, "pixahead", 4096, nullptr, 1, &aheadTask, 0) != pdPASS) {
    aheadTask = NULL;  // no memory for the task: the pages come as the toy asks for them
    if (aheadDone)
      xSemaphoreGive(aheadDone);
  }
  return PixRomStatus::Ready;
}

const char *pixFlashStatusText(PixRomStatus status) {
  static char line[48];
  switch (status) {
    case PixRomStatus::Ready:
      snprintf(line, sizeof line, "%s found", PIX_ROM_PATH);
      return line;
    case PixRomStatus::NoCard:
      return "No microSD card";
    case PixRomStatus::FileMissing:
      snprintf(line, sizeof line, "%s is not on the card", PIX_ROM_PATH);
      return line;
    case PixRomStatus::WrongSize:
      snprintf(line, sizeof line, "%s is not 8 MB", PIX_ROM_PATH);
      return line;
    default:
      return "No memory for the flash cache";
  }
}

PixFlashStats pixFlashStats() {
  int residentNow = 0;
  for (int p = WINDOW_FIRST; p <= WINDOW_LAST; p++)
    residentNow += slotOfPage[p] >= 0;
  return {slotCount, slotsUsed, residentNow, loads, loadMs, evictions, writes, skipped, remounts};
}
