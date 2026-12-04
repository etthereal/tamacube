#include "preview.h"

#include <SD.h>
#include <board_games.h>
#include <esp_heap_caps.h>

#include "app.h"
#include "audio.h"
#include "core_exports.h"
#include "e0c6.h"
#include "game.h"
#include "meets.h"
#include "petting.h"
#include "romcard.h"
#include "tamago.h"

constexpr uint32_t FIRST_PREVIEW_MS = 20000;      // the game has drawn its own screen by then
constexpr uint32_t PREVIEW_EVERY_MS = 5 * 60000;  // as often as the Epson games' snapshots

bool gameCopyPicture(uint16_t *image, int *w, int *h) {
  *w = *h = 128;
  if (game.isMeets) {
    meetsCopyPicture(image);
    return true;
  }
  if (game.isTamago) {
    tamagoCopyPicture(image);
    return true;
  }
  if (game.isE0c6) {
    e0c6CopyPicture(image);
    return true;
  }
  static uint32_t *rgba = nullptr;
  if (!rgba)
    rgba = (uint32_t *)heap_caps_malloc(GRAM_W * GRAM_H * 4, MALLOC_CAP_8BIT);
  if (!rgba)
    return false;
  lcd_render(E, rgba, w, h);
  for (int i = 0; i < *w * *h; i++) {
    const uint32_t p = rgba[i];
    image[i] = ((p >> 8) & 0xF800) | ((p >> 5) & 0x07E0) | ((p >> 3) & 0x001F);
  }
  pettingPaintOnCapture(image, *w, *h);
  return true;
}

void previewSave() {
  static uint16_t *image = nullptr;
  if (!image)
    image = (uint16_t *)heap_caps_malloc(GRAM_W * GRAM_H * 2, MALLOC_CAP_SPIRAM);
  int w = 0, h = 0;
  if (!image || !game.path[0] || !gameCopyPicture(image, &w, &h))
    return;
  bool blank = true;  // one colour all over: the screen is off or the game has not drawn yet; the last picture stays
  for (int i = 1; i < w * h && blank; i++)
    blank = image[i] == image[0];
  if (blank)
    return;
  // The game's card, asked first (romcard.cpp): writing the picture to a slot the card had been pulled from stopped the game for
  // 5.3 s (4 December, in the log of the card test), and again every five minutes. A card that is gone shows its mark from here on.
  if (!cardCheck())
    return;
  const bool mounted = SD.cardType() != CARD_NONE;  // a game from the card keeps it mounted
  if (!mounted && !cardMount())
    return;
  const uint32_t t0 = millis();
  const bool ok = boardPreviewSave(game.path, image, w, h);
  Serial.printf("[preview] %s %s in %lu ms\n", ok ? "saved" : "COULD NOT SAVE", game.path, (unsigned long)(millis() - t0));
  if (!mounted)
    cardUnmount();
}

void previewTick() {
  static uint32_t lastMs = 0, dueSince = 0;
  static bool first = true;
  const uint32_t ms = millis();
  if (first ? ms > FIRST_PREVIEW_MS : ms - lastMs > PREVIEW_EVERY_MS) {
    // The write stops the game for ~160 ms: not in the middle of a sound (audio.h). A call that never pauses gets it after 2 minutes.
    if (!dueSince)
      dueSince = ms ? ms : 1;
    if (audioQuietMs() < CARD_WRITE_QUIET_MS && ms - dueSince < CARD_WRITE_GIVE_UP_MS)
      return;
    dueSince = 0;
    first = false;
    lastMs = ms;
    previewSave();
  }
}
