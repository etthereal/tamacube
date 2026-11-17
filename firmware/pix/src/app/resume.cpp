#include "resume.h"

#include <SD.h>

#include "core.h"
#include "pixflash.h"

constexpr uint32_t HEADER_MAGIC = 0x31485850;  // "PXH1": the board's header in front of the core's stream

struct Header {
  uint32_t magic, settingsCrc;
};

static int writeTo(void *ctx, const void *data, uint32_t n) {
  return ((File *)ctx)->write((const uint8_t *)data, n) == n ? 0 : 1;
}
static int readFrom(void *ctx, void *data, uint32_t n) {
  return ((File *)ctx)->read((uint8_t *)data, n) == (int)n ? 0 : 1;
}

bool resumeSave() {
  if (pixFlashWriteBack(-1) > 0 || pixFlashFailed()) {  // a state is only right with the flash as it was when it was saved
    Serial.println("[pix] changed pages could not be saved: no resume state");
    return false;
  }
  const uint32_t t0 = millis();
  const Header header = {HEADER_MAGIC, pixFlashSettingsCrc()};
  pixFlashLock();
  File f = SD.open(RESUME_PATH, "w");
  bool ok = f && f.write((const uint8_t *)&header, sizeof header) == sizeof header;
  int why = ok ? pix_state_save(writeTo, &f) : -1;
  ok = ok && why == 0;
  if (f)
    f.close();
  if (!ok)
    SD.remove(RESUME_PATH);  // half a state is no state
  pixFlashUnlock();
  Serial.printf("[pix] state %s %s (%u bytes, %u ms)\n", ok ? "saved to" : "NOT saved to", RESUME_PATH, (unsigned)pix_state_size(),
                (unsigned)(millis() - t0));
  return ok;
}

void resumeDrop() {
  pixFlashLock();
  SD.remove(RESUME_PATH);
  pixFlashUnlock();
}

int resumeLoad() {
  pixFlashLock();
  if (!SD.exists(RESUME_PATH)) {
    pixFlashUnlock();
    return 0;
  }
  File f = SD.open(RESUME_PATH, "r");
  Header header = {0, 0};
  const bool headerOk = f && f.read((uint8_t *)&header, sizeof header) == (int)sizeof header && header.magic == HEADER_MAGIC;
  const uint32_t settingsNow = pixFlashSettingsCrc();
  int result = 0;
  if (!headerOk) {
    Serial.printf("[pix] %s is not a state of this app: not used\n", RESUME_PATH);
  } else if (header.settingsCrc != settingsNow) {
    Serial.printf("[pix] %s belongs to other saves than %s has now: not used\n", RESUME_PATH, PIX_ROM_PATH);
  } else {
    const int why = pix_state_load(readFrom, &f);
    result = why == 0 ? 1 : why < 0 ? 0 : -1;
    Serial.printf("[pix] state from %s: %s (%d)\n", RESUME_PATH,
                  why == 0 ? "the toy goes on where it was" : why < 0 ? "refused, nothing changed" : "BROKE half-way", why);
  }
  if (f)
    f.close();
  SD.remove(RESUME_PATH);  // used once: a later power cut starts the toy from its flash, never from an old state
  pixFlashUnlock();
  return result;
}
