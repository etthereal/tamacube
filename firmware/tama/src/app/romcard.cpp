#include "romcard.h"

#include <SD.h>
#include <SPI.h>
#include <esp_heap_caps.h>
#include <esp_partition.h>
#include <esp_rom_crc.h>

#include "app.h"
#include "core_exports.h"
#include "display.h"

// Which handheld a ROM file is: its reset vector, read from the file's vector table.
const RomProfile ROM_PROFILES[] = {
    {"ps", "P's", 0x024FDFE6u, 0x400000, 2},
    {"idl", "iD L", 0x024CA8FEu, 0x400000, 1},  // Japanese
    {"idl", "iD L", 0x024CAA72u, 0x400000, 1},  // English
    {"idl-15", "iD L 15th", 0x024BD18Au, 0x400000, 4},
    {"idl-spacey", "Spacey", 0x024C14F6u, 0x400000, 4},
    {"id", "iD", 0x00C907FAu, 0, 4},
    {"id-melody", "iD Melody", 0x00C939EAu, 0, 4},
    {"4u", "4U+", 0x024F6256u, 0x400000, 4},
    {"4u-plain", "4U", 0x024C680Au, 0x400000, 4},
    {"plus-color", "Plus Color", 0x00C2F0ECu, 0, 0},
    {"plus-color-hexa", "Hexagontchi", 0x00C4215Eu, 0, 0},
    // "SPII": the GeneralPlus firmware image header. The Meets has an ARM chip and its own core (meets_glue.cpp).
    {"meets", "Meets", 0x49495053u, 0, 3},
};
const int ROM_PROFILE_COUNT = sizeof ROM_PROFILES / sizeof ROM_PROFILES[0];

CardRom cardRoms[CARD_ROM_MAX];
int cardRomCount = 0;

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

static const esp_partition_t *flashRomPartition() {
  return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ROM_SUBTYPE, "rom");
}

// True while the running game keeps the card mounted.
static bool cardHeldByRom() {
  return romOpened && !romInFlash;
}

bool cardMount() {
  cardSpi.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  if (!SD.begin(SD_CS, cardSpi, CARD_CLOCK_HZ)) {
    cardSpi.end();
    return false;
  }
  return true;
}

void cardUnmount() {
  SD.end();
  cardSpi.end();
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
  size_t length = strlen(base);
  if (length > 4 && !strcasecmp(base + length - 4, ".bin"))
    length -= 4;
  if (length >= size)
    length = size - 1;
  memcpy(out, base, length);
  out[length] = 0;
}

// Which ROM_PROFILES row an image of this size with these vectors is, or -1.
static int identifyVectors(size_t size, uint32_t vectorAtStart, uint32_t vectorAt4M) {
  for (int i = 0; i < ROM_PROFILE_COUNT; i++) {
    const RomProfile &p = ROM_PROFILES[i];
    const bool offset = p.vectorOffset != 0;
    if (p.resetVector == (offset ? vectorAt4M : vectorAtStart) &&
        size >= (offset ? MIN_OFFSET_ROM_SIZE : MIN_FLAT_ROM_SIZE)) {
      return i;
    }
  }
  return -1;
}

// Which ROM_PROFILES row this file is, or -1.
static int identify(File &f) {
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
  return identifyVectors(size, vectorAtStart, vectorAt4M);
}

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

static void scanDirectory(const char *dir) {
  File d = SD.open(dir);
  if (!d)
    return;
  if (!d.isDirectory()) {
    d.close();
    return;
  }
  for (File f = d.openNextFile(); f && cardRomCount < CARD_ROM_MAX; f = d.openNextFile()) {
    const char *name = f.name();
    const size_t length = strlen(name);
    if (!f.isDirectory() && name[0] != '.' && length > 4 && !strcasecmp(name + length - 4, ".bin") &&
        strlen(f.path()) < sizeof cardRoms[0].path) {
      const int profile = identify(f);
      if (profile >= 0) {  // files that are not a ROM we know are not listed
        CardRom &r = cardRoms[cardRomCount++];
        strcpy(r.path, f.path());
        r.profile = (int8_t)profile;
      }
    }
    f.close();
  }
  d.close();
}

bool cardScan() {
  cardRomCount = 0;
  const int flashProfile = identifyFlashRom(flashRomPartition());
  if (flashProfile >= 0) {
    CardRom &r = cardRoms[cardRomCount++];
    strcpy(r.path, FLASH_ROM_PATH);
    r.profile = (int8_t)flashProfile;
  }
  const bool alreadyMounted = cardHeldByRom();
  if (!alreadyMounted && !cardMount())
    return false;
  scanDirectory("/");
  scanDirectory("/roms");
  if (!alreadyMounted)
    cardUnmount();
  return true;
}

void cardPrintFiles() {
  const bool alreadyMounted = cardHeldByRom();
  if (!alreadyMounted && !cardMount())
    return;
  for (const char *dir : {"/", "/roms"}) {
    File d = SD.open(dir);
    if (!d)
      continue;
    if (d.isDirectory()) {
      for (File f = d.openNextFile(); f; f = d.openNextFile()) {
        if (!f.isDirectory())
          Serial.printf("[card]   %s %u\n", f.path(), (unsigned)f.size());
        f.close();
      }
    }
    d.close();
  }
  if (!alreadyMounted)
    cardUnmount();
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

bool romLoad(const char *path, int *profileOut) {
  const esp_partition_t *partition = NULL;
  romInFlash = !strcmp(path, FLASH_ROM_PATH);
  size_t size;
  int profile;
  if (romInFlash) {
    partition = flashRomPartition();
    size = partition ? partition->size : 0;
    profile = identifyFlashRom(partition);
  } else {
    if (!cardMount())
      return failWith("No microSD card found.", NULL);
    romFile = SD.open(path, "r+");  // read and write: the game's saves go back into this file
    if (!romFile) {
      cardUnmount();
      return failWith("Can't open the ROM file.", path);
    }
    size = romFile.size();
    profile = identify(romFile);
  }
  if (profile < 0) {
    closeRomSource();
    return failWith("Not a ROM I know:", path);
  }
  char message[40];
  snprintf(message, sizeof message, "Loading %s...", ROM_PROFILES[profile].title);
  displayMessage(message, NULL);

  rom_ff_page = (uint8_t *)heap_caps_malloc(ROM_GRAN_SIZE, MALLOC_CAP_SPIRAM);
  if (!rom_ff_page) {
    closeRomSource();
    return failWith("Out of memory.", NULL);
  }
  memset(rom_ff_page, 0xFF, ROM_GRAN_SIZE);

  const uint32_t t0 = millis();
  int used = 0;
  for (int g = 0; g < GRANULES; g++) {
    uint8_t *granule = (uint8_t *)heap_caps_malloc(ROM_GRAN_SIZE, MALLOC_CAP_SPIRAM);
    if (!granule) {
      closeRomSource();
      return failWith("Out of memory.", NULL);
    }
    memset(granule, 0xFF, ROM_GRAN_SIZE);
    const size_t offset = (size_t)g * ROM_GRAN_SIZE;
    const size_t n = offset < size ? min<size_t>(size - offset, ROM_GRAN_SIZE) : 0;
    if (n && romInFlash) {
      esp_partition_read(partition, offset, granule, n);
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
    if (erased) {  // an erased granule needs no memory of its own
      free(granule);
      E->ovl[g] = rom_ff_page;
    } else {
      E->ovl[g] = granule;
      used++;
    }
    if ((g & 15) == 15)
      gfx->fillRect(30, 270, (g + 1) * 3, 12, 0xFFFF);  // progress bar
  }
  romOpened = true;  // the file stays open: saves are written back into it
  strlcpy(romOpenPath, path, sizeof romOpenPath);
  Serial.printf("[sd] %s (%s) loaded: %d of %d granules in use (%.1f MB) in %u ms, PSRAM free %u\n", path,
                ROM_PROFILES[profile].title, used, GRANULES, used * 64.0 / 1024.0, (unsigned)(millis() - t0),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
  *profileOut = profile;
  return true;
}

bool romIsOpen() {
  return romOpened;
}

void romClose() {
  if (!romOpened)
    return;
  if (!romInFlash) {
    romFile.flush();
    romFile.close();
  }
  romOpened = false;
}

// A page past the partition's end (a game larger than the partition) fails and is reported, not written.
static bool flashWritePage(size_t offset, const uint8_t *data) {
  const esp_partition_t *partition = flashRomPartition();
  return partition && offset + NOR_PAGE <= partition->size &&
         esp_partition_erase_range(partition, offset, NOR_PAGE) == ESP_OK &&
         esp_partition_write(partition, offset, data, NOR_PAGE) == ESP_OK;
}

bool romWritePage(size_t offset, const uint8_t *data) {
  if (!romOpened)
    return false;
  const uint32_t t0 = millis();
  bool ok;
  if (romInFlash) {
    ok = flashWritePage(offset, data);
  } else {
    romFile.seek(offset);
    ok = romFile.write(data, NOR_PAGE) == NOR_PAGE;
    romFile.flush();
  }
  Serial.printf("[%s] saved ROM page %06x (%s, %u ms)\n", romInFlash ? "flash" : "sd", (unsigned)offset,
                ok ? "ok" : "WRITE FAILED", (unsigned)(millis() - t0));
  return true;
}

bool romPersistStep() {
  if (!romOpened)
    return false;
  for (int g = 0; g < GRANULES; g++) {
    if (!E->ovl[g] || !E->ovl_pages[g])
      continue;
    const int page = __builtin_ctz(E->ovl_pages[g]);
    romWritePage(((size_t)g << ROM_GRAN_SHIFT) + (size_t)page * NOR_PAGE, E->ovl[g] + (size_t)page * NOR_PAGE);
    E->ovl_pages[g] &= (uint16_t)~(1u << page);
    if (!E->ovl_pages[g])
      E->ovl_dirty[g] = 0;
    return true;
  }
  return false;
}

void cardReceiveFile() {
  String line = Serial.readStringUntil('\n');
  line.trim();
  const int comma = line.lastIndexOf(',');
  const uint32_t size = comma > 0 ? (uint32_t)strtoul(line.c_str() + comma + 1, 0, 10) : 0;
  const String path = comma > 0 ? line.substring(0, comma) : String("");
  const bool alreadyMounted = cardHeldByRom();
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
    static uint8_t buffer[4096];
    uint32_t left = size, crc = 0;
    const uint32_t t0 = millis();
    bool ok = true;
    Serial.println("[sdput] ready");
    Serial.setTimeout(5000);
    while (left) {
      const size_t chunk = min<size_t>(left, sizeof buffer);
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
    Serial.printf("[sdput] %s %s: %u of %u bytes, crc %08x, %u ms\n", ok ? "done" : "FAILED", path.c_str(),
                  (unsigned)(size - left), (unsigned)size, (unsigned)crc, (unsigned)(millis() - t0));
  }
  if (!alreadyMounted)
    cardUnmount();
}
