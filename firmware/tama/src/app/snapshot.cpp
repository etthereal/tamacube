#include "snapshot.h"

#include <SD.h>
#include <esp_heap_caps.h>
#include <esp_partition.h>
#include <esp_rom_crc.h>

#include "app.h"
#include "romcard.h"

constexpr uint32_t SLOT_SIZE = 0x20000;
constexpr int SLOT_COUNT = 2;
constexpr uint32_t PLACE_BASE = 0x100000;  // places 0-3 keep their old offsets; 4-9 use the first megabyte, once the old built-in games'
constexpr uint32_t PLACE_SIZE = SLOT_COUNT * SLOT_SIZE;
constexpr int PLACE_COUNT = 10;
constexpr int FIRST_ONE_SLOT_PLACE = 6;  // the partition is full at six places of two slots and four of one: losing power during a save loses those games' snapshot, never their saves on the card
constexpr esp_partition_subtype_t STATE_SUBTYPE = (esp_partition_subtype_t)0x41;
constexpr size_t FLASH_SECTOR = 4096;

struct SnapshotHeader {
  char magic[4];  // "TAMA"
  uint32_t seq;   // grows with every save: the highest valid one is the newest
  uint32_t emuSize;
  uint32_t length;  // compressed bytes after the header
  uint32_t crc;
};

// The fields of Emu that point at host memory. They stay valid across a restore, so they are saved and put back.
struct HostPointers {
  uint8_t *rom;
  uint8_t *overlay[128];
  uint8_t dirty[128];
  uint16_t pages[128];
  struct Link *link;
  struct Emu *peer;
  NfcPeer *virtualPeer;
  FILE *traceFile, *lcdLog;
};

static const esp_partition_t *statePartition;
static uint32_t placeBase = PLACE_BASE;
static int placeSlots = SLOT_COUNT;

static void saveHostPointers(Emu *e, HostPointers *k) {
  k->rom = e->rom;
  memcpy(k->overlay, e->ovl, sizeof k->overlay);
  memcpy(k->dirty, e->ovl_dirty, sizeof k->dirty);
  memcpy(k->pages, e->ovl_pages, sizeof k->pages);
  k->link = e->link;
  k->peer = e->nfc_peer;
  k->virtualPeer = e->nfc_vpeer;
  k->traceFile = e->tracef;
  k->lcdLog = e->lcd.logf;
}

static void restoreHostPointers(Emu *e, const HostPointers *k) {
  e->rom = k->rom;
  memcpy(e->ovl, k->overlay, sizeof k->overlay);
  memcpy(e->ovl_dirty, k->dirty, sizeof k->dirty);
  memcpy(e->ovl_pages, k->pages, sizeof k->pages);
  e->link = k->link;
  e->nfc_peer = k->peer;
  e->nfc_vpeer = k->virtualPeer;
  e->tracef = k->traceFile;
  e->lcd.logf = k->lcdLog;
  // debugging switches a saved game must not bring back
  e->trace = false;
  e->io_log = false;
  e->ir_log = false;
  e->nfc_log = false;
  e->nfc_log_rf = false;
  e->watch_hi = e->watch_lo = 0;
  e->fwatch_hi = e->fwatch_lo = 0;
  e->rwatch_n = 0;
  e->n_pc_hook = 0;
  e->call_nranges = 0;
}

// ---- compression: [u16 zeros][u16 literal length][literals] repeated ----------------------------------------------------

static size_t zrleEncode(const uint8_t *in, size_t n, uint8_t *out, size_t capacity) {
  size_t i = 0, o = 0;
  while (i < n) {
    size_t zeros = 0;
    while (i + zeros < n && in[i + zeros] == 0 && zeros < 0xFFFF)
      zeros++;
    i += zeros;
    size_t literal = 0;  // a literal run ends when 8 zeros in a row are seen
    while (i + literal < n && literal < 0xFFFF) {
      if (in[i + literal] == 0) {
        size_t run = 0;
        while (i + literal + run < n && in[i + literal + run] == 0 && run < 8)
          run++;
        if (run >= 8)
          break;
        literal += run;
      } else {
        literal++;
      }
    }
    if (o + 4 + literal > capacity)
      return 0;
    out[o++] = zeros;
    out[o++] = zeros >> 8;
    out[o++] = literal;
    out[o++] = literal >> 8;
    memcpy(out + o, in + i, literal);
    o += literal;
    i += literal;
  }
  return o;
}

static bool zrleDecode(const uint8_t *in, size_t n, uint8_t *out, size_t outSize) {
  size_t i = 0, o = 0;
  while (i + 4 <= n) {
    const size_t zeros = in[i] | (in[i + 1] << 8), literal = in[i + 2] | (in[i + 3] << 8);
    i += 4;
    if (o + zeros + literal > outSize || i + literal > n)
      return false;
    memset(out + o, 0, zeros);
    o += zeros;
    memcpy(out + o, in + i, literal);
    o += literal;
    i += literal;
  }
  return o == outSize;
}

// ---- slots --------------------------------------------------------------------------------------------------------------

static uint32_t slotOffset(int slot) {
  return placeBase + (uint32_t)slot * SLOT_SIZE;
}

// The valid slot with the highest sequence number, or -1.
static int newestSlot(uint32_t *seqOut) {
  int best = -1;
  uint32_t bestSeq = 0;
  for (int s = 0; s < placeSlots; s++) {
    SnapshotHeader h;
    if (esp_partition_read(statePartition, slotOffset(s), &h, sizeof h) != ESP_OK)
      continue;
    if (memcmp(h.magic, "TAMA", 4) || h.emuSize != sizeof(Emu) || h.length == 0 || h.length > SLOT_SIZE - sizeof h) {
      continue;
    }
    if (best < 0 || h.seq > bestSeq) {
      best = s;
      bestSeq = h.seq;
    }
  }
  *seqOut = bestSeq;
  return best;
}

bool snapshotInit() {
  statePartition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, STATE_SUBTYPE, "state");
  return statePartition != nullptr;
}

static uint32_t placeOffset(int place) {
  if (place < 4)
    return PLACE_BASE + (uint32_t)place * PLACE_SIZE;
  if (place < FIRST_ONE_SLOT_PLACE)
    return (uint32_t)(place - 4) * PLACE_SIZE;
  return (uint32_t)(FIRST_ONE_SLOT_PLACE - 4) * PLACE_SIZE + (uint32_t)(place - FIRST_ONE_SLOT_PLACE) * SLOT_SIZE;
}

// ---- a place given up keeps its snapshot on the card ------------------------------------------------------------------------
// Until 28 November the eleventh game wiped a place in turn (0, 1, 2 ...), however lately that game had been played, and its snapshot was
// gone: the game then started as a real one does after a battery pull (its own save, in its file on the card, was kept). Now the place
// played longest ago is the one given up, and its newest snapshot is copied to the card first (/snapshots/<path hash>.bin, a plain copy of
// the slot: header and data). When that game is played again it gets a place and the copy goes back into it (and off the card).
static const char *SNAPSHOT_DIR = "/snapshots";

static void cardSnapshotPath(uint32_t pathHash, char *out, size_t size) {
  snprintf(out, size, "%s/%08x.bin", SNAPSHOT_DIR, (unsigned)pathHash);
}

static int newestSlotAt(uint32_t base, int slots, SnapshotHeader *out) {
  int best = -1;
  for (int s = 0; s < slots; s++) {
    SnapshotHeader h;
    if (esp_partition_read(statePartition, base + (uint32_t)s * SLOT_SIZE, &h, sizeof h) != ESP_OK)
      continue;
    if (memcmp(h.magic, "TAMA", 4) || h.emuSize != sizeof(Emu) || h.length == 0 || h.length > SLOT_SIZE - sizeof h)
      continue;
    if (best < 0 || h.seq > out->seq) {
      best = s;
      *out = h;
    }
  }
  return best;
}

static bool copyPlaceToCard(int place, uint32_t pathHash) {
  const uint32_t base = placeOffset(place);
  SnapshotHeader h;
  const int slot = newestSlotAt(base, place < FIRST_ONE_SLOT_PLACE ? SLOT_COUNT : 1, &h);
  if (slot < 0)
    return true;  // nothing saved there: nothing to keep
  const bool mounted = SD.cardType() != CARD_NONE;  // a game from the card keeps it mounted
  if (!mounted && !cardMount())
    return false;
  SD.mkdir(SNAPSHOT_DIR);
  char path[40];
  cardSnapshotPath(pathHash, path, sizeof path);
  File f = SD.open(path, FILE_WRITE);
  if (!f) {
    if (!mounted)
      cardUnmount();
    return false;
  }
  uint8_t *buffer = (uint8_t *)heap_caps_malloc(FLASH_SECTOR, MALLOC_CAP_SPIRAM);
  bool ok = buffer != nullptr;
  const uint32_t from = base + (uint32_t)slot * SLOT_SIZE, total = sizeof h + h.length;
  for (uint32_t done = 0; ok && done < total; done += FLASH_SECTOR) {
    const uint32_t n = min<uint32_t>(FLASH_SECTOR, total - done);
    ok = esp_partition_read(statePartition, from + done, buffer, n) == ESP_OK && f.write(buffer, n) == n;
  }
  free(buffer);
  f.close();
  if (!ok)
    SD.remove(path);
  if (!mounted)
    cardUnmount();
  return ok;
}

// Into slot 0 of the place just taken (already erased). The copy is checked whole (header, size, CRC) before anything is written.
static void copyCardToPlace(uint32_t pathHash) {
  char path[40];
  cardSnapshotPath(pathHash, path, sizeof path);
  const bool mounted = SD.cardType() != CARD_NONE;
  if (!mounted && !cardMount())
    return;
  if (!SD.exists(path)) {
    if (!mounted)
      cardUnmount();
    return;
  }
  File f = SD.open(path, FILE_READ);
  SnapshotHeader h;
  bool ok = f && f.read((uint8_t *)&h, sizeof h) == sizeof h && !memcmp(h.magic, "TAMA", 4) && h.emuSize == sizeof(Emu) && h.length > 0 &&
            h.length <= SLOT_SIZE - sizeof h && f.size() == sizeof h + h.length;
  uint8_t *data = ok ? (uint8_t *)heap_caps_malloc(h.length, MALLOC_CAP_SPIRAM) : nullptr;
  ok = ok && data && f.read(data, h.length) == h.length && esp_rom_crc32_le(0, data, h.length) == h.crc;
  if (f)
    f.close();
  if (ok) {
    const size_t total = (h.length + 3) & ~(size_t)3;
    ok = esp_partition_write(statePartition, placeBase + sizeof h, data, total) == ESP_OK &&
         esp_partition_write(statePartition, placeBase, &h, sizeof h) == ESP_OK;  // the header last, as in snapshotStep
  }
  free(data);
  Serial.printf("[state] snapshot from the card (%s): %s\n", path, ok ? "put back" : "unreadable, left on the card");
  if (ok)
    SD.remove(path);
  if (!mounted)
    cardUnmount();
}

void snapshotSelectGame(uint32_t pathHash) {
  int place = -1;
  char key[8];
  for (int i = 0; i < PLACE_COUNT && place < 0; i++) {
    snprintf(key, sizeof key, "sdh%d", i);
    if (prefs.getUInt(key, 0) == pathHash)
      place = i;
  }
  bool fresh = false;
  if (place < 0) {  // a ROM seen for the first time, or one whose place was given up
    for (int i = 0; i < PLACE_COUNT && place < 0; i++) {
      snprintf(key, sizeof key, "sdh%d", i);
      if (prefs.getUInt(key, 0) == 0)
        place = i;
    }
    if (place < 0) {  // all are taken: the one played longest ago makes room (a place with no stamp counts as oldest)
      uint32_t oldest = UINT32_MAX;
      for (int i = 0; i < PLACE_COUNT; i++) {
        snprintf(key, sizeof key, "sdu%d", i);
        const uint32_t used = prefs.getUInt(key, 0);
        if (used < oldest) {
          oldest = used;
          place = i;
        }
      }
      snprintf(key, sizeof key, "sdh%d", place);
      const uint32_t leaving = prefs.getUInt(key, 0);
      const bool kept = copyPlaceToCard(place, leaving);
      Serial.printf("[state] more than %d games keep snapshots: place %d (game %08x, played longest ago) is given up, its snapshot %s\n", PLACE_COUNT,
                    place, (unsigned)leaving, kept ? "kept on the card" : "COULD NOT BE KEPT");
    }
    snprintf(key, sizeof key, "sdh%d", place);
    prefs.putUInt(key, pathHash);
    esp_partition_erase_range(statePartition, placeOffset(place), (place < FIRST_ONE_SLOT_PLACE ? SLOT_COUNT : 1) * SLOT_SIZE);  // starts fresh
    fresh = true;
  }
  const uint32_t stamp = prefs.getUInt("sduc", 0) + 1;  // when each place was last played
  prefs.putUInt("sduc", stamp);
  snprintf(key, sizeof key, "sdu%d", place);
  prefs.putUInt(key, stamp);
  placeBase = placeOffset(place);
  placeSlots = place < FIRST_ONE_SLOT_PLACE ? SLOT_COUNT : 1;
  if (fresh)
    copyCardToPlace(pathHash);
}

bool snapshotRenameGame(uint32_t fromHash, uint32_t toHash) {
  char key[8];
  for (int i = 0; i < PLACE_COUNT; i++) {  // the new path already has a place: nothing to take over
    snprintf(key, sizeof key, "sdh%d", i);
    if (prefs.getUInt(key, 0) == toHash)
      return false;
  }
  for (int i = 0; i < PLACE_COUNT; i++) {
    snprintf(key, sizeof key, "sdh%d", i);
    if (prefs.getUInt(key, 0) == fromHash) {
      prefs.putUInt(key, toHash);
      return true;
    }
  }
  return false;
}

void snapshotForgetGame(uint32_t pathHash) {
  char key[8];
  for (int i = 0; i < PLACE_COUNT; i++) {
    snprintf(key, sizeof key, "sdh%d", i);
    if (prefs.getUInt(key, 0) == pathHash) {
      prefs.putUInt(key, 0);
      Serial.printf("[state] place %d is free again\n", i);
    }
  }
}

bool snapshotLoad() {
  uint32_t seq;
  const int slot = newestSlot(&seq);
  if (slot < 0)
    return false;
  SnapshotHeader h;
  esp_partition_read(statePartition, slotOffset(slot), &h, sizeof h);
  uint8_t *buf = (uint8_t *)heap_caps_malloc(h.length, MALLOC_CAP_SPIRAM);
  if (!buf)
    return false;
  esp_partition_read(statePartition, slotOffset(slot) + sizeof h, buf, h.length);
  bool ok = esp_rom_crc32_le(0, buf, h.length) == h.crc;
  if (ok) {
    HostPointers keep;
    saveHostPointers(E, &keep);
    ok = zrleDecode(buf, h.length, (uint8_t *)E, sizeof(Emu));
    restoreHostPointers(E, &keep);
    if (!ok)
      memset(E, 0, sizeof(Emu));
  }
  free(buf);
  return ok;
}

// ---- writing, spread over many calls ------------------------------------------------------------------------------------

struct WriteJob {
  bool active;
  uint8_t *data;  // compressed state
  size_t length, eraseTotal, erased, written;
  int slot;
  SnapshotHeader header;
};
static WriteJob job;

void snapshotBegin() {
  if (job.active)
    return;
  uint32_t seq;
  const int newest = newestSlot(&seq);
  const int target = (newest < 0) ? 0 : (newest + 1) % placeSlots;
  const size_t capacity = SLOT_SIZE - sizeof(SnapshotHeader);
  uint8_t *copy = (uint8_t *)heap_caps_malloc(sizeof(Emu) + 64, MALLOC_CAP_SPIRAM);
  uint8_t *out = (uint8_t *)heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM);
  if (!copy || !out) {
    free(copy);
    free(out);
    Serial.println("[state] no memory for a snapshot, skipped");
    return;
  }
  memcpy(copy, E, sizeof(Emu));
  Emu *c = (Emu *)copy;  // scrub the host pointers in the copy
  c->rom = NULL;
  memset(c->ovl, 0, sizeof c->ovl);
  memset(c->ovl_dirty, 0, sizeof c->ovl_dirty);
  memset(c->ovl_pages, 0, sizeof c->ovl_pages);
  c->link = NULL;
  c->nfc_peer = NULL;
  c->nfc_vpeer = NULL;
  c->tracef = NULL;
  c->lcd.logf = NULL;
  memset(c->pc_hook_name, 0, sizeof c->pc_hook_name);
  const size_t n = zrleEncode(copy, sizeof(Emu), out, capacity);
  free(copy);
  if (!n) {
    free(out);
    Serial.println("[state] snapshot too large, skipped");
    return;
  }
  memcpy(job.header.magic, "TAMA", 4);
  job.header.seq = seq + 1;
  job.header.emuSize = sizeof(Emu);
  job.header.length = n;
  job.header.crc = esp_rom_crc32_le(0, out, n);
  job.data = out;
  job.length = n;
  job.slot = target;
  job.erased = 0;
  job.written = 0;
  job.eraseTotal = (sizeof(SnapshotHeader) + n + FLASH_SECTOR - 1) & ~(FLASH_SECTOR - 1);
  job.active = true;
}

void snapshotStep() {
  if (!job.active)
    return;
  const size_t base = slotOffset(job.slot);
  if (job.erased < job.eraseTotal) {
    esp_partition_erase_range(statePartition, base + job.erased, FLASH_SECTOR);
    job.erased += FLASH_SECTOR;
    return;
  }
  const size_t total = (job.length + 3) & ~(size_t)3;
  if (job.written < total) {
    const size_t chunk = min(total - job.written, FLASH_SECTOR);
    esp_partition_write(statePartition, base + sizeof(SnapshotHeader) + job.written, job.data + job.written, chunk);
    job.written += chunk;
    return;
  }
  // the header goes last: the slot is valid only once everything else is in place
  esp_partition_write(statePartition, base, &job.header, sizeof job.header);
  Serial.printf("[state] saved slot %d, %u bytes\n", job.slot, (unsigned)job.length);
  free(job.data);
  job.data = NULL;
  job.active = false;
}

bool snapshotBusy() {
  return job.active;
}

void snapshotWipe() {
  esp_partition_erase_range(statePartition, placeBase, placeSlots * SLOT_SIZE);
}

void snapshotSaveBlocking(uint32_t timeoutMs) {
  snapshotBegin();
  const uint32_t t0 = millis();
  while (job.active && millis() - t0 < timeoutMs)
    snapshotStep();
}
