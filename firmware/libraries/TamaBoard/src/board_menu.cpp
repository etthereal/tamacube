#include "board_menu.h"

constexpr uint32_t REPEAT_AFTER_MS = 450, REPEAT_EVERY_MS = 90;  // holding A runs down a long list

void menuKeysBeginWith(MenuKeys *k, uint8_t keys) {
  k->previous = keys;  // the key that got us here may still be held: no edge until it is released and pressed again
  k->upArmed = false;
  k->downSince = k->downRepeatedAt = k->upSince = 0;
}

uint8_t menuKeysPollWith(MenuKeys *k, uint8_t keys) {
  const uint8_t pressed = keys & (uint8_t)~k->previous, released = k->previous & (uint8_t)~keys;
  k->previous = keys;
  const uint32_t ms = millis();
  uint8_t events = (pressed & MENU_KEY_B) ? MENU_CHOOSE : 0;
  if (!(keys & MENU_KEY_A)) {
    k->downSince = 0;
  } else if (pressed & MENU_KEY_A) {
    k->downSince = k->downRepeatedAt = ms;
    events |= MENU_DOWN;
  } else if (k->downSince && ms - k->downSince > REPEAT_AFTER_MS && ms - k->downRepeatedAt > REPEAT_EVERY_MS) {
    k->downRepeatedAt = ms;
    events |= MENU_DOWN;
  }
  if (pressed & MENU_KEY_C) {
    k->upArmed = true;
    k->upSince = ms;
  } else if (k->upArmed && (released & MENU_KEY_C)) {  // let go in time: one row up
    k->upArmed = false;
    events |= MENU_UP;
  } else if (k->upArmed && ms - k->upSince >= MENU_BACK_HOLD_MS) {  // still held: back, and the release that follows means nothing
    k->upArmed = false;
    events |= MENU_BACK;
  }
  return events;
}

void menuKeysHintText(char *out, size_t size, const char *choose, const char *back) {
  snprintf(out, size, "A  down      B  %s      C  up      hold C  %s", choose, back);
}

static volatile uint8_t serialKeys = 0;
static volatile uint32_t serialKeysUntil = 0;

void menuSerialInject(uint8_t keys, uint32_t ms) {
  serialKeys = keys;
  serialKeysUntil = millis() + ms;
}

uint8_t menuSerialKeys() {
  return (int32_t)(millis() - serialKeysUntil) < 0 ? serialKeys : 0;
}

bool menuSerialKey(int ch) {
  if (ch == 'a' || ch == 'b' || ch == 'c') {
    menuSerialInject(ch == 'a' ? MENU_KEY_A : ch == 'b' ? MENU_KEY_B : MENU_KEY_C, MENU_SERIAL_KEY_MS);
    return true;
  }
  if (ch == 'C') {
    menuSerialInject(MENU_KEY_C, MENU_BACK_HOLD_MS + 200);
    return true;
  }
  return false;
}
