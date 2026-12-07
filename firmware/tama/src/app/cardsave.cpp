#include "cardsave.h"

#include <SD.h>
#include <esp_heap_caps.h>
#include <esp_rom_crc.h>

struct CardSaveHeader {
  char magic[4];   // "TSAV"
  uint32_t seq;    // grows with every save: the highest whole one is the newest
  uint32_t length; // the state's bytes after the header
  uint32_t crc;    // of those bytes
};
static const char MAGIC[4] = {'T', 'S', 'A', 'V'};

// What is known about the game being played: which slot holds its newest good save (-1: none) and the number the next save gets.
static char knownFor[64];
static int goodSlot = -1;
static uint32_t nextSeq = 1;

void cardSavePath(const char *romPath, int slot, char *out, size_t size) {
  strlcpy(out, romPath, size);
  const size_t length = strlen(out);
  if (length > 4 && !strcasecmp(out + length - 4, ".bin"))
    out[length - 4] = 0;
  strlcat(out, slot ? ".sav2" : ".sav", size);
}

// One slot: true when it holds a whole state of this size (read into `state`). `seq` is its number whenever it has a header, even one of
// another build's size, so that a new save is numbered above it; 0 for a save from before the slots.
static bool readSlot(const char *romPath, int slot, uint8_t *state, uint32_t size, uint32_t *seq) {
  char path[80];
  cardSavePath(romPath, slot, path, sizeof path);
  *seq = 0;
  File f = SD.open(path, FILE_READ);
  if (!f)
    return false;
  const size_t fileSize = f.size();
  CardSaveHeader h;
  bool ok = false;
  if (fileSize == size) {
    ok = f.read(state, size) == size;  // a save from before the slots: the state alone
  } else if (fileSize >= sizeof h && f.read((uint8_t *)&h, sizeof h) == sizeof h && !memcmp(h.magic, MAGIC, 4)) {
    *seq = h.seq;
    ok = h.length == size && fileSize == sizeof h + size && f.read(state, size) == size && esp_rom_crc32_le(0, state, size) == h.crc;
  }
  f.close();
  return ok;
}

// A save this build cannot take (another build's state size, a header or checksum that does not fit) is kept as "<save>.old", the one
// before it as ".old2", instead of being left for the next save to overwrite: a firmware update that changed the state's size used to
// wipe the game a minute after the start (22 November). The state can be loaded again by the build that wrote it, or by hand.
static void moveAside(const char *path) {
  char old[96], older[96];
  snprintf(old, sizeof old, "%s.old", path);
  snprintf(older, sizeof older, "%s.old2", path);
  if (SD.exists(old)) {
    SD.remove(older);
    SD.rename(old, older);
  }
  const bool moved = SD.rename(path, old);
  Serial.printf("[save] %s is not for this build: %s %s\n", path, moved ? "kept as" : "COULD NOT KEEP as", old);
}

bool cardSaveLoad(const char *romPath, uint32_t size, bool (*accept)(const uint8_t *state, uint32_t size)) {
  strlcpy(knownFor, romPath, sizeof knownFor);
  goodSlot = -1;
  uint8_t *buffer[2];
  uint32_t seq[2];
  bool whole[2];
  for (int s = 0; s < 2; s++) {
    buffer[s] = (uint8_t *)heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    whole[s] = buffer[s] && readSlot(romPath, s, buffer[s], size, &seq[s]);
  }
  nextSeq = max(seq[0], seq[1]) + 1;
  const int newest = whole[1] && (!whole[0] || seq[1] > seq[0]) ? 1 : 0;
  char path[80];
  for (int s : {newest, 1 - newest}) {
    if (!whole[s])
      continue;
    cardSavePath(romPath, s, path, sizeof path);
    if (accept(buffer[s], size)) {
      goodSlot = s;
      Serial.printf("[save] resumed from %s (save %u)\n", path, (unsigned)seq[s]);
      break;
    }
    Serial.printf("[save] %s ignored (not for this build)\n", path);
  }
  if (goodSlot < 0) {
    for (int s = 0; s < 2; s++) {
      cardSavePath(romPath, s, path, sizeof path);
      if (SD.exists(path))
        moveAside(path);
    }
    Serial.printf("[save] no saved game for %s: a fresh start\n", romPath);
  }
  for (uint8_t *b : buffer)
    free(b);
  return goodSlot >= 0;
}

// True when the file at `path` is this save, read back from the card: its header, its length and its checksum.
static bool slotHolds(const char *path, const CardSaveHeader &h) {
  File f = SD.open(path, FILE_READ);
  if (!f)
    return false;
  CardSaveHeader stored;
  bool ok = f.size() == sizeof h + h.length && f.read((uint8_t *)&stored, sizeof stored) == sizeof stored && !memcmp(&stored, &h, sizeof h);
  uint32_t crc = 0;
  uint8_t piece[256];
  for (uint32_t left = h.length; ok && left;) {
    const size_t n = min<size_t>(left, sizeof piece);
    ok = f.read(piece, n) == n;
    crc = esp_rom_crc32_le(crc, piece, n);
    left -= n;
  }
  f.close();
  return ok && crc == h.crc;
}

int cardSaveWrite(const char *romPath, const uint8_t *state, uint32_t size) {
  if (strcmp(knownFor, romPath)) {  // not loaded first (not expected): number the save above whatever the slots hold
    uint8_t *scratch = (uint8_t *)heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    uint32_t seq[2] = {0, 0};
    bool whole[2] = {false, false};
    for (int s = 0; s < 2 && scratch; s++)
      whole[s] = readSlot(romPath, s, scratch, size, &seq[s]);
    free(scratch);
    strlcpy(knownFor, romPath, sizeof knownFor);
    nextSeq = max(seq[0], seq[1]) + 1;
    goodSlot = whole[0] || whole[1] ? (whole[1] && (!whole[0] || seq[1] > seq[0]) ? 1 : 0) : -1;
  }
  const int slot = goodSlot == 0 ? 1 : 0;
  const CardSaveHeader h = {{MAGIC[0], MAGIC[1], MAGIC[2], MAGIC[3]}, nextSeq, size, esp_rom_crc32_le(0, state, size)};
  char path[80];
  cardSavePath(romPath, slot, path, sizeof path);
  File f = SD.open(path, FILE_WRITE);
  if (!f)
    return -1;
  const bool ok = f.write((const uint8_t *)&h, sizeof h) == sizeof h && f.write(state, size) == size;
  f.close();
  // The file layer says "written" for bytes it only holds in its own buffer, and closing says nothing when they then do not arrive (a
  // card pulled out, or hung). Counted as the good save, such a slot made the NEXT save overwrite the one that really was good: the
  // slot counts once the card gives it back whole.
  if (!ok || !slotHolds(path, h))
    return -1;
  goodSlot = slot;
  nextSeq++;
  return slot;
}

bool cardSaveWipe(const char *romPath) {
  char path[80];
  bool any = false;
  for (int s = 0; s < 2; s++) {
    cardSavePath(romPath, s, path, sizeof path);
    any |= SD.remove(path);
  }
  if (!strcmp(knownFor, romPath)) {
    goodSlot = -1;
    nextSeq = 1;
  }
  return any;
}
