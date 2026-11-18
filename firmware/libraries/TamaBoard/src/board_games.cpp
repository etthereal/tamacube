#include "board_games.h"

#include <SD.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>

// Which handheld a ROM image is: its reset vector, read from the image's vector table. The titles, vectors and their order are the
// Tamagotchi app's ROM_PROFILES (firmware/tama/src/app/romcard.cpp): a row added there is added here.
struct KnownRom {
  const char *title;
  uint32_t resetVector;
  uint32_t vectorOffset;  // where the vector table sits in the file
};
static const KnownRom KNOWN_ROMS[] = {
    {"P's", 0x024FDFE6u, 0x400000},
    {"iD L", 0x024CA8FEu, 0x400000},
    {"iD L", 0x024CAA72u, 0x400000},
    {"iD L 15th", 0x024BD18Au, 0x400000},
    {"Spacey", 0x024C14F6u, 0x400000},
    {"iD", 0x00C907FAu, 0},
    {"iD Melody", 0x00C939EAu, 0},
    {"4U+", 0x024F6256u, 0x400000},
    {"4U", 0x024C680Au, 0x400000},
    {"Plus Color", 0x00C2F0ECu, 0},
    {"Hexagontchi", 0x00C4215Eu, 0},
    {"Meets", 0x49495053u, 0},
};
constexpr size_t MIN_FLAT_ROM_SIZE = 0x100000;    // an image with its vector table at offset 0 is at least 1 MB
constexpr size_t MIN_OFFSET_ROM_SIZE = 0x400010;  // ... and with the table at 0x400000 a little more than 4 MB
constexpr int ROMS_MAX = 32;                      // the Tamagotchi app's CARD_ROM_MAX
constexpr size_t LISTED_NAME = 17;                // the Tamagotchi app lists 16 characters of a name
constexpr const char *FLASH_ROM_PATH = "/flash/Built-in.bin";  // not a file: the Tamagotchi app's name for the "rom" partition's game
constexpr esp_partition_subtype_t ROM_SUBTYPE = (esp_partition_subtype_t)0x42;
constexpr uint8_t IMAGE_MAGIC = 0xE9;  // first byte of an app image

static const char *titleOf(size_t size, uint32_t vectorAtStart, uint32_t vectorAt4M) {
  for (const KnownRom &k : KNOWN_ROMS) {
    const bool offset = k.vectorOffset != 0;
    if (k.resetVector == (offset ? vectorAt4M : vectorAtStart) && size >= (offset ? MIN_OFFSET_ROM_SIZE : MIN_FLAT_ROM_SIZE))
      return k.title;
  }
  return nullptr;
}

// The ROMs the Tamagotchi app recognises by size and content instead of a reset vector (its tamago.cpp and e0c6.cpp do the same).
static const char *titleOfSmallRom(File &f, size_t size) {
  uint8_t v[4] = {0};
  if (size == 0xA0000) {  // Tama-Go: 640 KB, NMI $D26B and reset $CC00 at 3FFA
    f.seek(0x3FFA);
    f.read(v, 4);
    return v[0] == 0x6B && v[1] == 0xD2 && v[2] == 0x00 && v[3] == 0xCC ? "Tama-Go" : nullptr;
  }
  if (size == 0xC0000) {  // Tamagotchi Friends: 768 KB, NMI $D224 and reset $CC00 at FFFA
    f.seek(0xFFFA);
    f.read(v, 4);
    return v[0] == 0x24 && v[1] == 0xD2 && v[2] == 0x00 && v[3] == 0xCC ? "Friends" : nullptr;
  }
  if (size != 12288 && size != 16384)  // the first generation: 12-bit words stored big-endian in 16 bits
    return nullptr;
  uint8_t buffer[512];
  f.seek(0);
  for (size_t done = 0; done < size;) {
    const size_t got = f.read(buffer, sizeof buffer);
    if (!got)
      return nullptr;
    for (size_t i = 0; i + 1 < got; i += 2) {
      if (buffer[i] & 0xF0)
        return nullptr;
    }
    done += got;
  }
  return "Classic";
}

uint8_t boardGameGroup(const char *title, const char *path, const uint8_t head[4]) {
  if (!strcmp(title, "Meets"))
    return BOARD_GROUP_MEETS;
  if (strcmp(title, "Classic"))
    return BOARD_GROUP_NONE;
  static const uint8_t DIGIMON_HEAD[4] = {0x71, 0x0B, 0x87, 0x05};
  if (head && !memcmp(head, DIGIMON_HEAD, 4))
    return BOARD_GROUP_DIGIMON;
  for (const char *p = path; *p; p++) {
    if (!strncasecmp(p, "digimon", 7))
      return BOARD_GROUP_DIGIMON;
  }
  return BOARD_GROUP_CLASSIC;
}

const char *boardGroupName(uint8_t group) {
  static const char *const NAMES[BOARD_GROUP_COUNT] = {"", "Meets", "Classic", "Digimon"};
  return group < BOARD_GROUP_COUNT ? NAMES[group] : "";
}

int boardGroupSize(const uint8_t *groupOf, int n, uint8_t group) {
  int size = 0;
  for (int i = 0; i < n; i++)
    size += groupOf[i] == group;
  return size;
}

int boardGamesView(const uint8_t *groupOf, int n, uint8_t open, int16_t *rows, int max) {
  int count = 0;
  bool shown[BOARD_GROUP_COUNT] = {};
  for (int i = 0; i < n && count < max; i++) {
    const uint8_t g = groupOf[i];
    if (open != BOARD_GROUP_NONE) {
      if (g == open)
        rows[count++] = (int16_t)i;
    } else if (g == BOARD_GROUP_NONE || boardGroupSize(groupOf, n, g) < 2) {
      rows[count++] = (int16_t)i;
    } else if (!shown[g]) {
      shown[g] = true;
      rows[count++] = (int16_t)-g;
    }
  }
  return count;
}

static void add(BoardGame *out, int *count, const char *path, const char *title, const uint8_t head[4]) {
  BoardGame &g = out[(*count)++];
  memset(&g, 0, sizeof g);
  const char *base = strrchr(path, '/');  // "/roms/My Tama.bin" -> "My Tama"
  base = base ? base + 1 : path;
  size_t length = strlen(base);
  if (length > 4 && !strcasecmp(base + length - 4, ".bin"))
    length -= 4;
  if (length >= LISTED_NAME)
    length = LISTED_NAME - 1;
  memcpy(g.name, base, length);
  strlcpy(g.tag, title, sizeof g.tag);
  strlcpy(g.path, path, sizeof g.path);
  g.app = BOARD_APP_TAMA;
  g.group = boardGameGroup(title, path, head);
  if (g.group == BOARD_GROUP_DIGIMON)
    strlcpy(g.tag, "Digimon", sizeof g.tag);  // the same chip as the classics, but not a Tamagotchi
}

static void scanDirectory(const char *dir, BoardGame *out, int *count, int max) {
  File d = SD.open(dir);
  if (!d)
    return;
  if (!d.isDirectory()) {
    d.close();
    return;
  }
  for (File f = d.openNextFile(); f && *count < max; f = d.openNextFile()) {
    const char *name = f.name();
    const size_t length = strlen(name);
    if (!f.isDirectory() && name[0] != '.' && length > 4 && !strcasecmp(name + length - 4, ".bin") &&
        strlen(f.path()) < sizeof out[0].path) {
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
      const char *title = titleOf(size, vectorAtStart, vectorAt4M);
      if (!title)
        title = titleOfSmallRom(f, size);
      if (title)  // files that are not a ROM the Tamagotchi app knows are not listed
        add(out, count, f.path(), title, (const uint8_t *)&vectorAtStart);
    }
    f.close();
  }
  d.close();
}

// An app's slot, only if an app image is really in it. The Pix slot (app2) is the old end of app0 and may still hold the tail of an
// older, larger Tamagotchi app: there the image's description block must be readable too (as the Tamagotchi app checks it).
static const esp_partition_t *appPartition(BoardApp app) {
  const esp_partition_subtype_t subtype = app == BOARD_APP_SMART ? ESP_PARTITION_SUBTYPE_APP_OTA_1
                                          : app == BOARD_APP_PIX ? ESP_PARTITION_SUBTYPE_APP_OTA_2
                                                                 : ESP_PARTITION_SUBTYPE_APP_OTA_0;
  const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_APP, subtype, NULL);
  uint8_t first = 0;
  if (!p || esp_partition_read(p, 0, &first, 1) != ESP_OK || first != IMAGE_MAGIC)
    return NULL;
  esp_app_desc_t description;
  if (app == BOARD_APP_PIX && esp_ota_get_partition_description(p, &description) != ESP_OK)
    return NULL;
  return p;
}

int boardGamesList(BoardGame *out, int max) {
  int count = 0;
  const int romsMax = min(max, ROMS_MAX);
  const esp_partition_t *rom = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ROM_SUBTYPE, "rom");
  uint32_t vectorAtStart = 0, vectorAt4M = 0;
  if (rom && count < romsMax && esp_partition_read(rom, 0, &vectorAtStart, 4) == ESP_OK) {
    if (rom->size >= 0x400004)
      esp_partition_read(rom, 0x400000, &vectorAt4M, 4);
    const char *title = titleOf(rom->size, vectorAtStart, vectorAt4M);
    if (title)
      add(out, &count, FLASH_ROM_PATH, title, (const uint8_t *)&vectorAtStart);
  }
  scanDirectory("/", out, &count, romsMax);
  scanDirectory("/roms", out, &count, romsMax);
  for (const BoardApp app : {BOARD_APP_SMART, BOARD_APP_PIX}) {
    if (count < max && appPartition(app)) {
      BoardGame &g = out[count++];
      memset(&g, 0, sizeof g);
      strcpy(g.name, app == BOARD_APP_SMART ? "smart" : "pix");
      strcpy(g.tag, app == BOARD_APP_SMART ? "Smart" : "Pix");
      g.app = app;
    }
  }
  return count;
}

bool boardGamesInstalled(const BoardGame &game) {
  return appPartition(game.app) != NULL;
}

bool boardGamesStart(const BoardGame &game, Preferences &prefs) {
  const esp_partition_t *p = appPartition(game.app);
  if (!p || esp_ota_set_boot_partition(p) != ESP_OK)
    return false;
  prefs.putBool("pickgame", false);  // straight into the game: the list has been shown here
  prefs.putBool("fromsmart", false);
  prefs.putBool("frompix", false);
  // A ROM other than the one the Tamagotchi app played last starts with a reset-button press, as when that app switches games
  // itself (its lifecycleBootPick); the one it played last goes on from where it was left.
  if (game.app == BOARD_APP_TAMA && prefs.getString("sdpath", "") != game.path) {
    prefs.putString("sdpath", game.path);
    prefs.putBool("rst", true);
  }
  return true;
}
