#include "cardlabel.h"

#include <Arduino.h>
#include <SD.h>

namespace {

constexpr char NEW_LABEL[11] = {'t', 'a', 'm', 'a', 'c', 'u', 'b', 'e', ' ', ' ', ' '};
uint8_t sector[512];

uint16_t rd16(const uint8_t *p) {
  return (uint16_t)(p[0] | p[1] << 8);
}
uint32_t rd32(const uint8_t *p) {
  return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

// A FAT boot sector with sane numbers: 512-byte sectors, a power-of-two cluster size, reserved sectors, one or two FATs
bool looksLikeBootSector(const uint8_t *s) {
  const uint8_t perCluster = s[13];
  return s[510] == 0x55 && s[511] == 0xAA && (s[0] == 0xEB || s[0] == 0xE9) && rd16(s + 11) == 512 && perCluster &&
         !(perCluster & (perCluster - 1)) && rd16(s + 14) > 0 && (s[16] == 1 || s[16] == 2);
}

void labelText(const uint8_t *l, char *out) {  // the 11 bytes without the padding spaces
  int n = 11;
  while (n > 0 && (l[n - 1] == ' ' || l[n - 1] == 0))
    n--;
  for (int i = 0; i < n; i++)
    out[i] = (l[i] >= 32 && l[i] < 127) ? (char)l[i] : '?';
  out[n] = 0;
}

bool wantsNewName(const char *label) {
  return !label[0] || !strcasecmp(label, "bootfs") || !strcasecmp(label, "NO NAME");
}

}  // namespace

bool cardLabelCheck(bool rename) {
  if (!SD.readRAW(sector, 0)) {
    Serial.println("[card-label] can't read the card's first sector");
    return false;
  }
  // The FAT volume: the first sector itself (a card with no partition table), or the first FAT partition of the table
  uint32_t boot = 0;
  if (!looksLikeBootSector(sector)) {
    if (sector[510] != 0x55 || sector[511] != 0xAA) {
      Serial.println("[card-label] no partition table and no FAT boot sector: left alone");
      return false;
    }
    for (int i = 0; i < 4 && !boot; i++) {
      const uint8_t *e = sector + 0x1BE + 16 * i;
      const uint8_t type = e[4];
      if (type == 0x01 || type == 0x04 || type == 0x06 || type == 0x0B || type == 0x0C || type == 0x0E)
        boot = rd32(e + 8);
    }
    if (!boot || !SD.readRAW(sector, boot) || !looksLikeBootSector(sector)) {
      Serial.println("[card-label] no FAT partition found: left alone");
      return false;
    }
  }
  const bool fat32 = rd16(sector + 0x16) == 0;  // FAT32 keeps its FAT size further on
  const uint32_t reserved = rd16(sector + 14), fats = sector[16], perCluster = sector[13];
  const int labelAt = fat32 ? 0x47 : 0x2B;
  char bootLabel[12];
  labelText(sector + labelAt, bootLabel);
  const uint32_t backup = fat32 ? boot + rd16(sector + 0x32) : 0;  // FAT32's copy of the boot sector (0: none)
  uint32_t rootFirst, rootCount;
  if (fat32) {
    const uint32_t fatSize = rd32(sector + 0x24), rootCluster = rd32(sector + 0x2C);
    const uint32_t dataStart = boot + reserved + fats * fatSize;
    rootFirst = dataStart + (rootCluster - 2) * perCluster;
    rootCount = perCluster;  // the label is in the top folder's first cluster, where formatting puts it
  } else {
    rootFirst = boot + reserved + fats * rd16(sector + 0x16);
    rootCount = (rd16(sector + 0x11) * 32 + 511) / 512;
  }
  // The volume label entry in the top folder (attribute 0x08, not a long-name piece), or a free place for one
  uint32_t entrySector = 0, freeSector = 0;
  int entryAt = -1, freeAt = -1;
  char rootLabel[12] = "";
  bool ended = false;
  for (uint32_t s = 0; s < rootCount && !ended && entryAt < 0; s++) {
    if (!SD.readRAW(sector, rootFirst + s)) {
      Serial.println("[card-label] can't read the top folder");
      return false;
    }
    for (int o = 0; o < 512; o += 32) {
      const uint8_t *e = sector + o;
      if (e[0] == 0x00) {
        if (freeAt < 0)
          freeSector = rootFirst + s, freeAt = o;
        ended = true;
        break;
      }
      if (e[0] == 0xE5) {
        if (freeAt < 0)
          freeSector = rootFirst + s, freeAt = o;
        continue;
      }
      if (e[11] != 0x0F && (e[11] & 0x08)) {
        entrySector = rootFirst + s, entryAt = o;
        labelText(e, rootLabel);
        break;
      }
    }
  }
  const char *current = entryAt >= 0 ? rootLabel : bootLabel;
  Serial.printf("[card-label] FAT%s volume at sector %lu: name \"%s\" in the boot sector, %s%s%s in the top folder (sector %lu, entry %d)\n",
                fat32 ? "32" : "16", (unsigned long)boot, bootLabel, entryAt >= 0 ? "\"" : "", entryAt >= 0 ? rootLabel : "none",
                entryAt >= 0 ? "\"" : "", (unsigned long)(entryAt >= 0 ? entrySector : freeSector), entryAt >= 0 ? entryAt / 32 : freeAt / 32);
  if (!wantsNewName(current)) {
    Serial.printf("[card-label] the card is called \"%s\": left as it is\n", current);
    return false;
  }
  if (!rename) {
    Serial.println("[card-label] would rename it to \"tamacube\" (not done: report only)");
    return false;
  }
  // 1. the top folder's entry (what Windows shows)
  const uint32_t target = entryAt >= 0 ? entrySector : freeSector;
  const int at = entryAt >= 0 ? entryAt : freeAt;
  if (at < 0 || !SD.readRAW(sector, target)) {
    Serial.println("[card-label] no room in the top folder for the name: left alone");
    return false;
  }
  if (entryAt < 0)
    memset(sector + at, 0, 32);
  memcpy(sector + at, NEW_LABEL, 11);
  sector[at + 11] = 0x08;
  if (!SD.writeRAW(sector, target)) {
    Serial.println("[card-label] writing the top folder FAILED");
    return false;
  }
  // 2. the boot sector, and FAT32's copy of it (only if it really is one)
  bool bootOk = SD.readRAW(sector, boot) && looksLikeBootSector(sector);
  if (bootOk) {
    memcpy(sector + labelAt, NEW_LABEL, 11);
    bootOk = SD.writeRAW(sector, boot);
  }
  if (backup && backup != boot && SD.readRAW(sector, backup) && looksLikeBootSector(sector)) {
    memcpy(sector + labelAt, NEW_LABEL, 11);
    SD.writeRAW(sector, backup);
  }
  Serial.printf("[card-label] renamed \"%s\" -> \"tamacube\"%s\n", current, bootOk ? "" : " (top folder only)");
  return true;
}
