#include "download.h"

#include <TamaBoard.h>

#include "core.h"
#include "download_items.h"
#include "input.h"
#include "qrcode3.h"
#include "screen.h"
#include "sound.h"
#include "ui.h"
#include <board_menu_look.h>

// The reader task's context pointer, by ROM (tools/pix/README.md "Download codes").
static uint32_t readerPointerAt() {
  switch (pix_rom()) {
    case PIX_ROM_PARTY:
      return 0x30000740u;
    case PIX_ROM_V3:
      return 0x3000063Cu;
    default:
      return 0;
  }
}

bool downloadReaderOn() {
  const uint32_t at = readerPointerAt();
  uint8_t word[4] = {0, 0, 0, 0};
  if (!at || !pix_power() || arm_read(at, word, 4) != 0)
    return false;
  return (word[0] | word[1] | word[2] | word[3]) != 0;
}

// ---- the list: the look and the keys of every menu (TamaBoard's board_menu_look.h and board_menu.h) -------------------------------

// One page of a list: `count` rows from the callback, the selected one lit and kept in the middle. `choose`: what B does here.
static void drawList(uint16_t *canvas, const char *title, int count, int selected, const char *(*label)(int), const char *(*value)(int),
                     const char *choose) {
  memset(canvas, 0, (size_t)UI_W * UI_H * 2);
  menuLookTitle(title);
  const int first = menuLookScroll(selected, MENU_LIST_ROWS, count);
  menuLookScrollBar(MENU_ROW_TOP, MENU_LIST_ROWS * MENU_LIST_ROW_H, MENU_LIST_ROWS, count, first);
  for (int row = 0; row < MENU_LIST_ROWS && first + row < count; row++) {
    const int i = first + row;
    menuLookRow(MENU_ROW_TOP + row * MENU_LIST_ROW_H, MENU_LIST_ROW_H, i == selected, label(i), value ? value(i) : nullptr);
  }
  menuLookHints(choose);
  uiPush(canvas, 0, UI_H);
}

// The keys and the touch zones as the toy would get them: A (key A, left third), B (key B, middle), C (key C, right third).
struct Keys {
  bool a, b, c;
};
static Keys keysNow() {
  const unsigned mask = inputRawMask();  // (inputMask() keeps presses made while a menu is open from the toy)
  return {(mask & PIX_KEY_A) != 0, (mask & PIX_KEY_B) != 0, (mask & (PIX_KEY_C | PIX_KEY_SHUTTER)) != 0};
}
// The same as TamaBoard's board_menu.h counts them, with the keys sent over serial for testing.
static uint8_t keyBits() {
  const Keys k = keysNow();
  return (uint8_t)((k.a ? MENU_KEY_A : 0) | (k.b ? MENU_KEY_B : 0) | (k.c ? MENU_KEY_C : 0) | menuSerialKeys());
}

// A list on the panel until B (returns the row) or C held (returns -1), with the keys of every menu (the owner, 24 November: the menus
// consistent, whatever they are; this list had its own: A next, any press of C back): A down, a held A runs on, a short C up.
static int pickFrom(uint16_t *canvas, const char *title, int count, int selected, const char *(*label)(int), const char *(*value)(int),
                    const char *choose) {
  drawList(canvas, title, count, selected, label, value, choose);
  MenuKeys keys;
  menuKeysBeginWith(&keys, keyBits());  // whatever is down now does not count until it has been let go
  for (;;) {
    const uint8_t events = menuKeysPollWith(&keys, keyBits());
    if (events & (MENU_DOWN | MENU_UP)) {
      selected = menuStep(selected, events, count);
      drawList(canvas, title, count, selected, label, value, choose);
    }
    if (events & MENU_CHOOSE)
      return selected;
    if (events & MENU_BACK)
      return -1;
    delay(15);
  }
}

static int groupShown = 0;
static const char *groupLabel(int i) {
  return DOWNLOAD_GROUPS[i].name;
}
static const char *groupValue(int i) {
  static char text[8];
  snprintf(text, sizeof text, "%d", (int)DOWNLOAD_GROUPS[i].count);
  return text;
}
static const char *itemLabel(int i) {
  return DOWNLOAD_ITEMS[DOWNLOAD_GROUPS[groupShown].first + i].name;
}

// The groups, then a group's items. The item chosen, or nullptr (C held at the groups).
static const DownloadItem *runList() {
  static int lastGroup = 0, lastItem[DOWNLOAD_GROUP_COUNT];
  uint16_t *canvas = uiCanvasAlloc();
  if (!canvas) {
    Serial.println("[pix] no memory for the download list");
    return nullptr;
  }
  uiSetTarget(canvas);
  const DownloadItem *chosen = nullptr;
  for (;;) {
    const int group = pickFrom(canvas, "Download", DOWNLOAD_GROUP_COUNT, lastGroup, groupLabel, groupValue, MENU_CHOOSE_WORD);
    if (group < 0)
      break;
    lastGroup = groupShown = group;
    const int item = pickFrom(canvas, DOWNLOAD_GROUPS[group].name, DOWNLOAD_GROUPS[group].count, lastItem[group], itemLabel, nullptr, MENU_CHOOSE_WORD);
    if (item < 0)
      continue;
    lastItem[group] = item;
    chosen = &DOWNLOAD_ITEMS[DOWNLOAD_GROUPS[group].first + item];
    break;
  }
  while (keysNow().b || keysNow().c)  // the key that left the list is not the toy's
    delay(10);
  uiCanvasFree(canvas);
  return chosen;
}

// ---- when the list opens, and what follows it ------------------------------------------------------------------------------------
constexpr uint32_t GIVEN_MS = 12000;  // the toy takes a given item at its reader's next look, well within a second; if not by now, the list again
constexpr uint32_t C_PRESS_MS = 300, C_AGAIN_MS = 2500;
constexpr uint32_t LIST_AFTER_MS = 600;
static bool wasOn = false;         // the reader was up at the last look
static bool handled = false;       // the list was shown for this visit to the screen
static uint32_t givenMs = 0;       // an item was handed to the core then (0: none)
static uint32_t cDownUntilMs = 0, cAgainMs = 0;
static int cPresses = 0;

bool downloadPressC() {
  return cDownUntilMs && (int32_t)(millis() - cDownUntilMs) < 0;
}

bool downloadPoll() {
  const uint32_t now = millis();
  if (!downloadReaderOn()) {
    wasOn = false;
    handled = false;
    givenMs = 0;
    cDownUntilMs = cAgainMs = 0;
    cPresses = 0;
    return false;
  }
  if (cAgainMs && (int32_t)(now - cAgainMs) >= 0 && cPresses < 3) {  // the toy is still in the screen: its C again
    cDownUntilMs = now + C_PRESS_MS;
    cAgainMs = now + C_AGAIN_MS;
    cPresses++;
  }
  if (givenMs && now - givenMs > GIVEN_MS) {
    Serial.printf("[pix] download: the toy has not taken the item (%s); the list again\n", pix_qr_waiting() ? "still waiting" : "taken, the screen stayed");
    givenMs = 0;
    handled = false;
  }
  // The reader comes up half a second after DOWNLOAD is chosen, just as the toy's confirm jingle ends; the list stops the toy, and the
  // jingle's last note with it. So the list waits a little.
  static uint32_t readerSinceMs = 0;
  if (!wasOn)
    readerSinceMs = now ? now : 1;
  wasOn = true;
  if (handled || now - readerSinceMs < LIST_AFTER_MS)
    return false;
  handled = true;
  soundSetSupply(SOUND_SUPPLY_NONE);  // the toy is paused: a sound cut short now is not the toy's speed
  screenSetMenuOpen(true);  // the renderer stops drawing: two tasks must not use the display bus at once
  delay(60);
  Serial.println("[pix] download list open");
  const DownloadItem *item = runList();
  if (item) {
    uint8_t payload[qr3::PAYLOAD_BYTES];
    qr3::downloadPayload(item->group, item->number, payload);
    const int why = pix_qr_give(payload, qr3::PAYLOAD_BYTES);
    givenMs = millis();
    if (!givenMs)
      givenMs = 1;
    Serial.printf("[pix] download: %s (group %d, number %d)%s\n", item->name, item->group, item->number, why ? ": the core refused it" : "");
  } else {
    Serial.println("[pix] download list left: the toy's C");
    cDownUntilMs = millis() + C_PRESS_MS;
    cAgainMs = millis() + C_AGAIN_MS;
    cPresses = 1;
  }
  gfx->fillScreen(RGB565_BLACK);
  screenSetMenuOpen(false);  // the renderer draws the picture and both strips anew
  return true;
}
