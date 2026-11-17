#include "resume.h"

#include <SD.h>
#include <esp_heap_caps.h>
#include <esp_rom_crc.h>

#include "../core/smart_if.h"
#include "romcache.h"

constexpr const char *STATE_PATH = "/smart.sav";
constexpr const char *STATE_TEMP_PATH = "/smart.tmp";  // written first, then renamed: a power cut never leaves half a state
constexpr uint32_t FILE_MAGIC = 0x31534d53;  // "SMS1"

struct FileHeader {
  uint32_t magic, bytes, crc;
};

void resumeDrop() {
  if (!romCacheOnCard())
    return;
  romCacheLock();
  if (SD.exists(STATE_PATH))
    SD.remove(STATE_PATH);
  romCacheUnlock();
}

bool resumeSave() {
  if (!romCacheOnCard())
    return false;
  while (romCacheDirty()) {  // the state is only good together with the pages the game saved up to now
    if (!romCacheSaveStep()) {
      Serial.println("[smart] the game's pages could not all be saved: no resume state");
      resumeDrop();
      return false;
    }
  }
  const size_t bytes = sm_state_size();
  uint8_t *state = (uint8_t *)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
  if (!state)
    return false;
  sm_state_save(state);
  const FileHeader header = {FILE_MAGIC, (uint32_t)bytes, esp_rom_crc32_le(0, state, bytes)};
  romCacheLock();
  File f = SD.open(STATE_TEMP_PATH, FILE_WRITE);
  bool ok = f && f.write((const uint8_t *)&header, sizeof header) == sizeof header && f.write(state, bytes) == bytes;
  if (f)
    f.close();
  if (ok) {
    SD.remove(STATE_PATH);
    ok = SD.rename(STATE_TEMP_PATH, STATE_PATH);
  }
  romCacheUnlock();
  free(state);
  Serial.printf(ok ? "[smart] state saved for the next start (%u bytes)\n" : "[smart] could not save the state (%u bytes)\n",
                (unsigned)bytes);
  return ok;
}

bool resumeLoad() {
  if (!romCacheOnCard())
    return false;
  romCacheLock();
  File f = SD.open(STATE_PATH, FILE_READ);
  if (!f) {
    romCacheUnlock();
    return false;
  }
  const size_t bytes = sm_state_size();
  FileHeader header = {};
  uint8_t *state = (uint8_t *)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
  bool ok = state && f.read((uint8_t *)&header, sizeof header) == sizeof header && header.magic == FILE_MAGIC &&
            header.bytes == bytes && f.read(state, bytes) == bytes && esp_rom_crc32_le(0, state, bytes) == header.crc;
  f.close();
  SD.remove(STATE_PATH);  // used once: after this the game's own saves are what count
  romCacheUnlock();
  if (ok)
    ok = sm_state_load(state, bytes) == 0;
  free(state);
  Serial.println(ok ? "[smart] resumed where it was" : "[smart] the saved state does not fit this build: starting afresh");
  return ok;
}
