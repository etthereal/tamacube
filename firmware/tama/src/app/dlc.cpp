#include "dlc.h"

#include <SD.h>
#include <esp_heap_caps.h>
#include <esp_rom_crc.h>

#include "app.h"
#include "game.h"
#include "romcard.h"

constexpr size_t MAX_FILE_BYTES = 128 * 1024;
constexpr size_t MIN_RECORD_BYTES = 0x60;
constexpr int MAX_TRAILING_BYTES = 16;  // a record's end may be padded by this much when its length field is wrong
constexpr size_t NAME_OFFSET = 0x06, NAME_END = 0x34, ID_OFFSET = 0x34, LENGTH_OFFSET = 0x48;
constexpr size_t TYPE_OFFSET = 0x4E, CATEGORY_OFFSET = 0x50, FLAG_OFFSET = 0x51;
constexpr uint32_t ROM_PAGE_BYTES = 4096;
constexpr size_t MAX_NAMES_BYTES = 128 * 1024;
constexpr int NO_STORE = -1;

struct Store {
  const char *name;
  uint32_t base, slotBytes;
  int slots;
};
// A store this game doesn't have has no slots.
static const Store PS_STORES[DLC_STORE_COUNT] = {
    {"Meals", 0x5A0000, 0x0800, 20},       {"Snacks", 0x5B0000, 0x0800, 15},      {"Clothing", 0x610000, 0x4000, 5},
    {"Accessories", 0x660000, 0x2000, 10}, {"Items", 0x6B0000, 0x2000, 10},       {"Wallpapers", 0x6F0000, 0x2000, 10},
    {"Games", 0x710000, 0x8000, 2},        {"Destinations", 0x720000, 0x8000, 2}, {"VDP recipes", 0x750000, 0x8000, 4},
    {"", 0, 0, 0},                         {"", 0, 0, 0},                         {"", 0, 0, 0},
    {"", 0, 0, 0},                         {"", 0, 0, 0},                         {"", 0, 0, 0},
    {"", 0, 0, 0},                         {"", 0, 0, 0},
};
static const Store IDL_STORES[DLC_STORE_COUNT] = {
    {"Meals", 0x590000, 0x0800, 20},       {"Snacks", 0x5A0000, 0x0800, 20},      {"Clothing", 0x600000, 0x4000, 5},
    {"Accessories", 0x650000, 0x2000, 10}, {"Items", 0x6A0000, 0x2000, 10},       {"Wallpapers", 0x780000, 0x2000, 10},
    {"Games", 0x7A0000, 0x8000, 2},        {"Destinations", 0x7B0000, 0x8000, 2}, {"", 0, 0, 0},
    {"Daily Items", 0x740000, 0x8000, 5},  {"Letters", 0x7C0000, 0x0800, 20},     {"", 0, 0, 0},
    {"", 0, 0, 0},                         {"", 0, 0, 0},                         {"", 0, 0, 0},
    {"", 0, 0, 0},                         {"", 0, 0, 0},
};
static const Store ID_STORES[DLC_STORE_COUNT] = {
    {"Meals", 0x3C0000, 0x0800, 6},        {"Snacks", 0x3C3800, 0x0800, 3},       {"Outfits", 0x380000, 0x2000, 5},
    {"Accessories", 0x3B0000, 0x2000, 3},  {"Toys", 0x370000, 0x1800, 4},         {"Interior", 0x390000, 0x2000, 4},
    {"Games", 0x360000, 0x8000, 2},        {"Destinations", 0x0E0000, 0x8000, 2}, {"", 0, 0, 0},
    {"", 0, 0, 0},                         {"Letters", 0x3A0000, 0x0800, 10},     {"Backdrops", 0x38E000, 0x2000, 1},
    {"", 0, 0, 0},                         {"", 0, 0, 0},                         {"", 0, 0, 0},
    {"", 0, 0, 0},                         {"", 0, 0, 0},
};
static const Store FOURU_STORES[DLC_STORE_COUNT] = {  // the firmware's own geometry; TamaDepa's 15 slots run on into a store nothing is routed to
    {"Meals", 0x5B0000, 0x0800, 20},       {"Snacks", 0x5C0000, 0x0800, 20},      {"Clothes", 0x610000, 0x4000, 5},
    {"Accessories", 0x660000, 0x2000, 10}, {"TamaDepa", 0x6C0000, 0x2000, 15},    {"Interior", 0x6F0000, 0x2000, 10},
    {"Game Center", 0x710000, 0x8000, 2},  {"Door Icon", 0x720000, 0x8000, 4},    {"", 0, 0, 0},
    {"", 0, 0, 0},                         {"", 0, 0, 0},                         {"", 0, 0, 0},
    {"Decorations", 0x5A0000, 0x2000, 4},  {"Coupon", 0x740000, 0x2000, 1},       {"Bingo", 0x750000, 0x8000, 1},
    {"Gashapon", 0x760000, 0x8000, 1},     {"Characters", 0x780000, 0x8000, 8},
};

static const Store *storesOfGame() {
  return gameIsIdl() ? IDL_STORES : gameIsId() ? ID_STORES : gameIs4U() ? FOURU_STORES : PS_STORES;
}
#define STORES storesOfGame()

static const char *cardFolder() {
  return gameIsIdl() ? "/dlc_idl" : gameIsId() ? "/dlc_id" : gameIs4U() ? "/dlc_4u" : "/dlc";
}

static const char *namesPath() {
  static char path[24];
  snprintf(path, sizeof path, "%s/names.txt", cardFolder());
  return path;
}

static bool runningFromCard() {
  return (gameIsPs() || gameIsIdl() || gameIsId() || gameIs4U()) && strcmp(game.path, FLASH_ROM_PATH) != 0;
}

bool dlcAvailable() {
  return runningFromCard() && SD.exists(cardFolder());
}

const char *dlcStoreName(int store) {
  return STORES[store].name;
}
int dlcStoreSlots(int store) {
  return STORES[store].slots;
}

static uint32_t slotOffset(const Store &store, int slot) {
  return store.base + (uint32_t)slot * store.slotBytes;
}

bool dlcSlotUsed(int store, int slot) {
  return !memcmp(rom_ptr(E, slotOffset(STORES[store], slot)), "TAMAGO", 6);
}

int dlcStoreUsed(int store) {
  int used = 0;
  for (int slot = 0; slot < STORES[store].slots; slot++)
    used += dlcSlotUsed(store, slot);
  return used;
}

// Records end with a big-endian 16-bit sum of the bytes before it.
static bool checksumOk(const uint8_t *record, size_t length) {
  if (length < 3)
    return false;
  uint32_t sum = 0;
  for (size_t i = 0; i < length - 2; i++)
    sum += record[i];
  return (sum & 0xFFFF) == (uint32_t)((record[length - 2] << 8) | record[length - 1]);
}

static size_t declaredLength(const uint8_t *record, size_t available) {
  if (available < LENGTH_OFFSET + 4)
    return 0;
  const uint8_t *l = record + LENGTH_OFFSET;
  const size_t length = ((size_t)l[0] << 24) | ((size_t)l[1] << 16) | ((size_t)l[2] << 8) | l[3];
  return length >= MIN_RECORD_BYTES && length <= available ? length : 0;
}

// Where the record starts in the file, and how long it is. NULL when there is no intact record.
static const uint8_t *findRecord(const uint8_t *file, size_t size, size_t *lengthOut) {
  const uint8_t *from = file;
  if (size < 6 || memcmp(file, "TAMAGO", 6)) {
    static const uint8_t END_OF_IMAGE[2] = {0xFF, 0xD9};
    const uint8_t *end = (const uint8_t *)memmem(file, size, END_OF_IMAGE, 2);
    if (end)
      from = end + 2;
    from = (const uint8_t *)memmem(from, size - (size_t)(from - file), "TAMAGO", 6);
    if (!from)
      return NULL;
  }
  const size_t available = size - (size_t)(from - file);
  const size_t declared = declaredLength(from, available);
  if (declared && checksumOk(from, declared)) {
    *lengthOut = declared;
    return from;
  }
  for (int trailing = 0; trailing <= MAX_TRAILING_BYTES && (size_t)trailing < available; trailing++) {
    const size_t length = available - trailing;
    if (length >= MIN_RECORD_BYTES && length >= declared && checksumOk(from, length)) {
      *lengthOut = length;
      return from;
    }
  }
  return NULL;
}

static int idlStoreFor(const uint8_t *record, const char **refusal) {
  static const struct {
    uint8_t type, category, flag;
    int8_t store;
  } ROUTES[] = {
      {0x81, 0x02, 0x01, DLC_MEALS},      {0x81, 0x0C, 0x02, DLC_SNACKS},      {0x81, 0x0D, 0x02, DLC_SNACKS},      {0x81, 0x1F, 0x00, DLC_WALLPAPERS},
      {0x81, 0x29, 0x00, DLC_DAILY_ITEMS}, {0x81, 0x29, 0x02, DLC_DAILY_ITEMS}, {0x81, 0x2A, 0x01, DLC_ITEMS},       {0x81, 0x33, 0x00, DLC_CLOTHING},
      {0x81, 0x34, 0x00, DLC_ACCESSORIES}, {0x81, 0x35, 0x00, DLC_ACCESSORIES}, {0x94, 0x47, 0x02, DLC_DESTINATIONS}, {0x94, 0x5B, 0x01, DLC_GAMES},
      {0x81, 0x51, 0x01, DLC_LETTERS},
  };
  *refusal = "Not an iD L download";  // also the 15th and Princess Spacey: their records and stores are the same
  for (const auto &route : ROUTES) {
    if (route.type == record[TYPE_OFFSET] && route.category == record[CATEGORY_OFFSET] && route.flag == record[FLAG_OFFSET])
      return route.store;
  }
  if (record[TYPE_OFFSET] == 0x81 && record[CATEGORY_OFFSET] == 0x52)
    *refusal = "Happy Mail can't be installed yet";
  return NO_STORE;
}

// The iD keys on the byte before the others' category, and its games and outings share a header: byte 0x64 tells them apart.
static int idStoreFor(const uint8_t *record, size_t length, const char **refusal) {
  static const struct {
    uint8_t type, category, flag;
    int8_t store;
  } ROUTES[] = {
      {0x01, 0x01, 0x01, DLC_MEALS},      {0x01, 0x01, 0x03, DLC_SNACKS},      {0x01, 0x04, 0x01, DLC_ITEMS},    {0x01, 0x06, 0x00, DLC_LETTERS},
      {0x01, 0x07, 0x00, DLC_WALLPAPERS}, {0x01, 0x02, 0x00, DLC_ACCESSORIES}, {0x02, 0x03, 0x01, DLC_CLOTHING}, {0x02, 0x03, 0x02, DLC_BACKDROPS},
  };
  const int type = record[TYPE_OFFSET], category = record[TYPE_OFFSET + 1], flag = record[FLAG_OFFSET];
  *refusal = "Not an iD download";
  if (type == 0x14 && category == 0x02 && flag == 0x00)
    return length <= 0x64 ? NO_STORE : record[0x64] == 0x37 ? DLC_GAMES : DLC_DESTINATIONS;
  if (type == 0x01 && category == 0x01 && flag == 0x02)
    *refusal = "Doughnuts have no known store";
  for (const auto &route : ROUTES) {
    if (route.type == type && route.category == category && route.flag == flag)
      return route.store;
  }
  return NO_STORE;
}

// The first run of two or more digits in the record's id ("t4u_rec01301_1"): one digit would be the 4 of "t4u".
static int fourUItemId(const uint8_t *record) {
  for (size_t i = ID_OFFSET; i + 1 < LENGTH_OFFSET && record[i]; i++) {
    if (isdigit(record[i]) && isdigit(record[i + 1])) {
      int number = 0;
      for (; i < LENGTH_OFFSET && isdigit(record[i]); i++) {
        number = number * 10 + (record[i] - '0');
        if (number > 0xFFFF)
          return -1;
      }
      return number;
    }
  }
  return -1;
}

// Toys, coupons and decorations share a header, as bingo and gashapon do: the firmware tells them apart by the id's number.
static int fourUStoreFor(const uint8_t *record, const char **refusal) {
  static const struct {
    uint8_t type, category, flag;
    int8_t store;
  } ROUTES[] = {
      {0x81, 0x01, 0x01, DLC_MEALS},      {0x81, 0x02, 0x01, DLC_MEALS},        {0x81, 0x01, 0x02, DLC_SNACKS},       {0x81, 0x0D, 0x02, DLC_SNACKS},
      {0x81, 0x1F, 0x00, DLC_WALLPAPERS}, {0x81, 0x33, 0x00, DLC_CLOTHING},     {0x81, 0x34, 0x00, DLC_ACCESSORIES},  {0x81, 0x35, 0x00, DLC_ACCESSORIES},
      {0x94, 0x5B, 0x01, DLC_GAMES},      {0x94, 0x5B, 0x02, DLC_DESTINATIONS}, {0x94, 0x47, 0x02, DLC_DESTINATIONS}, {0x94, 0x48, 0x03, DLC_CHARACTERS},
  };
  const int type = record[TYPE_OFFSET], category = record[CATEGORY_OFFSET], flag = record[FLAG_OFFSET];
  const int id = fourUItemId(record), within = id < 0 ? -1 : id % 1000;
  *refusal = "Not a 4U download";
  if (type == 0x81 && category == 0x2A && flag == 0x01) {
    if (id < 0)
      return NO_STORE;
    return within >= 601 && within <= 749 ? DLC_COUPONS : within >= 801 && within <= 949 ? DLC_DECORATIONS : DLC_ITEMS;
  }
  if (type == 0x81 && category == 0x29 && flag == 0x00)
    return within >= 301 && within <= 449 ? DLC_BINGO : within >= 601 && within <= 749 ? DLC_GASHAPON : NO_STORE;
  for (const auto &route : ROUTES) {
    if (route.type == type && route.category == category && route.flag == flag)
      return route.store;
  }
  return NO_STORE;
}

// Which store a record belongs in. *refusal says why when there is none.
static int storeFor(const uint8_t *record, size_t length, const char **refusal) {
  if (gameIsIdl())
    return idlStoreFor(record, refusal);
  if (gameIsId())
    return idStoreFor(record, length, refusal);
  if (gameIs4U())
    return fourUStoreFor(record, refusal);
  const int type = record[TYPE_OFFSET], category = record[CATEGORY_OFFSET], flag = record[FLAG_OFFSET];
  *refusal = "Not a P's download";
  if (type == 0x94) {
    if (category == 0x5B)
      return flag == 0x01 ? DLC_GAMES : DLC_DESTINATIONS;
    return category == 0x47 ? DLC_DESTINATIONS : NO_STORE;
  }
  if (type != 0x81)
    return NO_STORE;
  switch (category) {
    case 0x02:
      return DLC_MEALS;
    case 0x0D:
      return DLC_SNACKS;
    case 0x33:
      return DLC_CLOTHING;
    case 0x34:
    case 0x35:
      return DLC_ACCESSORIES;
    case 0x2A:
      return DLC_ITEMS;
    case 0x1F:
      return DLC_WALLPAPERS;
    case 0x29:
      if (!memcmp(record + ID_OFFSET, "idn_rec", 7)) {
        *refusal = "Recipes can't be installed yet";
        return NO_STORE;
      }
      return DLC_RECIPES;
    case 0x52:
      *refusal = "Stamp cards can't be installed yet";
      return NO_STORE;
  }
  return NO_STORE;
}

static bool slotHolds(const Store &store, int slot, const uint8_t *record, size_t length) {
  const uint32_t at = slotOffset(store, slot);
  for (size_t i = 0; i < length; i++) {
    if (*rom_ptr(E, at + i) != record[i])
      return false;
  }
  return true;
}

static bool slotErased(const Store &store, int slot, size_t length) {
  const uint32_t at = slotOffset(store, slot);
  for (size_t i = 0; i < length; i++) {
    if (*rom_ptr(E, at + i) != 0xFF)
      return false;
  }
  return true;
}

static bool recordInStore(const Store &store, const uint8_t *record, size_t length) {
  for (int slot = 0; slot < store.slots; slot++) {
    if (slotHolds(store, slot, record, length))
      return true;
  }
  return false;
}

// Page by page: each page written has to be marked for saving.
static bool writeToRom(uint32_t at, const uint8_t *data, size_t length, bool erase) {
  while (length) {
    const size_t chunk = min<size_t>(length, ROM_PAGE_BYTES - (at % ROM_PAGE_BYTES));
    uint8_t *target = rom_wptr(E, at);
    if (!target)
      return false;
    if (erase) {
      memset(target, 0xFF, chunk);
    } else {
      memcpy(target, data, chunk);
      data += chunk;
    }
    at += chunk;
    length -= chunk;
  }
  return true;
}

static uint8_t *readWholeFile(const char *path, size_t *sizeOut) {
  File f = SD.open(path, FILE_READ);
  if (!f)
    return NULL;
  const size_t size = f.size();
  uint8_t *data = size && size <= MAX_FILE_BYTES ? (uint8_t *)heap_caps_malloc(size + 1, MALLOC_CAP_SPIRAM) : NULL;
  if (data && f.read(data, size) != size) {
    free(data);
    data = NULL;
  }
  f.close();
  if (data) {
    data[size] = 0;
    *sizeOut = size;
  }
  return data;
}

struct Part {
  uint8_t *file;
  const uint8_t *record;
  size_t length;
  int store, slot;  // slot: -1 when it is already installed
};

static void freeParts(Part *parts, int count) {
  for (int i = 0; i < count; i++) {
    free(parts[i].file);
    parts[i].file = NULL;
  }
}

// Reads and checks every file. False with the reason in `message`; what was read is freed.
static bool loadParts(const char *const *paths, int count, Part *parts, char *message, size_t messageSize) {
  memset(parts, 0, sizeof(Part) * DLC_MAX_PARTS);
  for (int i = 0; i < count; i++) {
    size_t size = 0;
    parts[i].file = readWholeFile(paths[i], &size);
    if (!parts[i].file) {
      snprintf(message, messageSize, "Can't read that file");
      freeParts(parts, i + 1);
      return false;
    }
    parts[i].record = findRecord(parts[i].file, size, &parts[i].length);
    const char *refusal = "";
    parts[i].store = parts[i].record ? storeFor(parts[i].record, parts[i].length, &refusal) : NO_STORE;
    if (!parts[i].record || parts[i].store == NO_STORE || parts[i].length > STORES[parts[i].store].slotBytes) {
      snprintf(message, messageSize, "%s", parts[i].record && parts[i].store == NO_STORE ? refusal : "That file is damaged");
      freeParts(parts, i + 1);
      return false;
    }
  }
  return true;
}

bool dlcInstallFiles(const char *const *paths, int count, char *message, size_t messageSize) {
  if (count < 1 || count > DLC_MAX_PARTS) {
    snprintf(message, messageSize, "Too many parts");
    return false;
  }
  Part parts[DLC_MAX_PARTS];
  if (!loadParts(paths, count, parts, message, messageSize))
    return false;
  // Plan every part first: nothing is written unless all of them fit.
  uint32_t taken[DLC_STORE_COUNT] = {};
  int toWrite = 0;
  bool ok = true;
  for (int i = 0; i < count && ok; i++) {
    const Store &store = STORES[parts[i].store];
    parts[i].slot = -1;
    if (recordInStore(store, parts[i].record, parts[i].length))
      continue;
    for (int slot = 0; slot < store.slots && parts[i].slot < 0; slot++) {
      if (!(taken[parts[i].store] & (1u << slot)) && !dlcSlotUsed(parts[i].store, slot) && slotErased(store, slot, parts[i].length))
        parts[i].slot = slot;
    }
    if (parts[i].slot < 0) {
      snprintf(message, messageSize, "%s is full: remove one first", store.name);
      ok = false;
    } else {
      taken[parts[i].store] |= 1u << parts[i].slot;
      toWrite++;
    }
  }
  for (int i = 0; i < count && ok; i++) {
    if (parts[i].slot >= 0 && !writeToRom(slotOffset(STORES[parts[i].store], parts[i].slot), parts[i].record, parts[i].length, false)) {
      snprintf(message, messageSize, "Out of memory");
      ok = false;
    }
  }
  if (ok)
    snprintf(message, messageSize, toWrite ? "Installed" : "Already installed");
  freeParts(parts, count);
  return ok;
}

bool dlcFilesInstalled(const char *const *paths, int count) {
  Part parts[DLC_MAX_PARTS];
  char message[48];
  if (count < 1 || count > DLC_MAX_PARTS || !loadParts(paths, count, parts, message, sizeof message))
    return false;
  bool all = true;
  for (int i = 0; i < count && all; i++)
    all = recordInStore(STORES[parts[i].store], parts[i].record, parts[i].length);
  freeParts(parts, count);
  return all;
}

bool dlcRemoveSlot(int store, int slot) {
  if (store < 0 || store >= DLC_STORE_COUNT || slot < 0 || slot >= STORES[store].slots)
    return false;
  return writeToRom(slotOffset(STORES[store], slot), NULL, STORES[store].slotBytes, true);
}

// The name in a record is UTF-16, big-endian: anything outside ASCII comes out as '?'.
static void recordName(uint32_t at, char *out, size_t size) {
  size_t n = 0;
  for (size_t i = NAME_OFFSET; i + 1 < NAME_END && n + 1 < size; i += 2) {
    const uint8_t high = *rom_ptr(E, at + i), low = *rom_ptr(E, at + i + 1);
    if (!high && !low)
      break;
    out[n++] = !high && low >= 0x20 && low < 0x7F ? (char)low : '?';
  }
  out[n] = 0;
}

static char *names = NULL;

void dlcForgetNames() {
  free(names);
  names = NULL;
}

bool dlcSlotName(int store, int slot, char *out, size_t size) {
  const Store &s = STORES[store];
  const uint32_t at = slotOffset(s, slot);
  recordName(at, out, size);
  if (!names) {
    size_t bytes = 0;
    File f = SD.open(namesPath(), FILE_READ);
    const size_t length = f ? f.size() : 0;
    if (f)
      f.close();
    if (length && length <= MAX_NAMES_BYTES)
      names = (char *)readWholeFile(namesPath(), &bytes);
    if (!names)
      return false;
  }
  uint8_t header[LENGTH_OFFSET + 4];
  for (size_t i = 0; i < sizeof header; i++)
    header[i] = *rom_ptr(E, at + i);
  const size_t length = declaredLength(header, s.slotBytes);
  if (!length)
    return false;
  uint32_t crc = 0;
  for (uint32_t done = 0; done < length;) {  // the record can cross pages: each page is its own run of memory
    const size_t chunk = min<size_t>(length - done, ROM_PAGE_BYTES - ((at + done) % ROM_PAGE_BYTES));
    crc = esp_rom_crc32_le(crc, rom_ptr(E, at + done), chunk);
    done += chunk;
  }
  char key[12];
  snprintf(key, sizeof key, "%08x\t", (unsigned)crc);
  const char *line = strstr(names, key);
  if (!line)
    return false;
  line += 9;
  size_t n = 0;
  while (line[n] && line[n] != '\n' && line[n] != '\r' && n + 1 < size) {
    out[n] = line[n];
    n++;
  }
  out[n] = 0;
  return true;
}

void dlcInstallFile(const char *path) {
  if (!runningFromCard()) {
    Serial.println("[dlc] a ROM with downloads must be running from the card");
    return;
  }
  char message[48];
  const bool ok = dlcInstallFiles(&path, 1, message, sizeof message);
  Serial.printf("[dlc] %s: %s\n", ok ? "ok" : "refused", message);
}

void dlcPrintStores() {
  if (!runningFromCard()) {
    Serial.println("[dlc] a ROM with downloads must be running from the card");
    return;
  }
  for (int store = 0; store < DLC_STORE_COUNT; store++) {
    if (!STORES[store].slots)
      continue;
    Serial.printf("[dlc] %s: %d of %d\n", STORES[store].name, dlcStoreUsed(store), STORES[store].slots);
    for (int slot = 0; slot < STORES[store].slots; slot++) {
      if (!dlcSlotUsed(store, slot))
        continue;
      char name[56];
      const bool known = dlcSlotName(store, slot, name, sizeof name);
      Serial.printf("[dlc]   %d: %s%s\n", slot, name, known ? "" : " (not from the card)");
    }
  }
  dlcForgetNames();
}
