#include "download.h"

#include <TamaBoard.h>

#include "core.h"
#include "download_items.h"
#include "input.h"
#include "qrcode3.h"
#include "screen.h"
#include "sound.h"
#include "ui.h"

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

// ---- the list: the same panel, colours and keys as the menu (menu.cpp) -----------------------------------------------------------
constexpr int MENU_X = 30, MENU_Y = 62, MENU_W = 420, MENU_H = 372, MENU_RADIUS = 30;
constexpr int TITLE_Y = 108, FOOTER_Y = 430, ROW_TOP = 126, ROW_H = 34, ROWS = 8;
constexpr uint16_t COLOUR_PANEL = uiRgb(18, 14, 38);
constexpr uint16_t COLOUR_PANEL_EDGE = uiRgb(120, 100, 200);
constexpr uint16_t COLOUR_SELECTION = uiRgb(110, 84, 214);
constexpr uint16_t COLOUR_VALUE = uiRgb(150, 230, 160);
constexpr uint32_t REPEAT_AFTER_MS = 450, REPEAT_EVERY_MS = 90;

// One page of a list: `count` rows from the callback, the selected one lit, the window following it.
static void drawList(uint16_t *canvas, const char *title, int count, int selected, const char *(*label)(int), const char *(*value)(int)) {
  memset(canvas, 0, (size_t)UI_W * UI_H * 2);
  uiFillRound(MENU_X, MENU_Y, MENU_W, MENU_H, MENU_RADIUS, COLOUR_PANEL, 16);
  uiStrokeRound(MENU_X, MENU_Y, MENU_W, MENU_H, MENU_RADIUS, 2, COLOUR_PANEL_EDGE, 12);
  uiTextCentered(UI_FONT_HEAD, 240, TITLE_Y, title, UI_WHITE);
  int first = selected - ROWS / 2;
  if (first > count - ROWS)
    first = count - ROWS;
  if (first < 0)
    first = 0;
  for (int row = 0; row < ROWS && first + row < count; row++) {
    const int i = first + row, top = ROW_TOP + row * ROW_H, baseline = top + 22;
    if (i == selected)
      uiFillRound(48, top, 384, 30, 12, COLOUR_SELECTION, 16);
    uiText(UI_FONT_BODY, 68, baseline, label(i), UI_WHITE);
    if (value)
      uiTextRight(UI_FONT_BODY, 418, baseline, value(i), COLOUR_VALUE);
  }
  char place[24];
  snprintf(place, sizeof place, "%d / %d", selected + 1, count);
  uiTextCentered(UI_FONT_SMALL, 240, FOOTER_Y - 22, place, UI_DIM);
  uiTextCentered(UI_FONT_SMALL, 240, FOOTER_Y, "A  next        B  choose        C  back", UI_DIM);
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

// A list on the panel until B (returns the row) or C (returns -1). A held down runs on.
static int pickFrom(uint16_t *canvas, const char *title, int count, int selected, const char *(*label)(int), const char *(*value)(int)) {
  drawList(canvas, title, count, selected, label, value);
  Keys previous = {true, true, true};  // whatever is down now does not count until it has been let go
  uint32_t aSince = 0, aRepeat = 0;
  for (;;) {
    const Keys keys = keysNow();
    const uint32_t now = millis();
    bool next = keys.a && !previous.a;
    if (next)
      aSince = now, aRepeat = now + REPEAT_AFTER_MS;
    if (keys.a && previous.a && aSince && (int32_t)(now - aRepeat) >= 0) {
      next = true;
      aRepeat = now + REPEAT_EVERY_MS;
    }
    if (!keys.a)
      aSince = 0;
    if (next) {
      selected = (selected + 1) % count;
      drawList(canvas, title, count, selected, label, value);
    }
    if (keys.b && !previous.b)
      return selected;
    if (keys.c && !previous.c)
      return -1;
    previous = keys;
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

// The groups, then a group's items. The item chosen, or nullptr (C at the groups).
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
    const int group = pickFrom(canvas, "Download", DOWNLOAD_GROUP_COUNT, lastGroup, groupLabel, groupValue);
    if (group < 0)
      break;
    lastGroup = groupShown = group;
    const int item = pickFrom(canvas, DOWNLOAD_GROUPS[group].name, DOWNLOAD_GROUPS[group].count, lastItem[group], itemLabel, nullptr);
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
