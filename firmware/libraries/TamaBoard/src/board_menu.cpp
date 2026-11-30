#include "board_menu.h"

#include <Preferences.h>

constexpr uint32_t REPEAT_AFTER_MS = 450, REPEAT_EVERY_MS = 90;  // holding A runs down a long list

// ---- the C key's hold box (board_menu.h) ----
static float holdDrain = 0;
static uint32_t holdLastMs = 0;

void menuHoldReset() {
  menuBackHoldFill = holdDrain = 0;
  holdLastMs = 0;
}

bool menuHoldStep(uint32_t heldMs, uint32_t holdMs, uint32_t nowMs) {
  constexpr int STEPS = 128;  // finer than the box is wide
  const uint32_t dt = holdLastMs ? nowMs - holdLastMs : 0;
  holdLastMs = nowMs ? nowMs : 1;
  holdDrain -= dt / (float)MENU_HOLD_DRAIN_MS;
  const float reached = heldMs >= MENU_HOLD_SHOW_MS ? heldMs / (float)holdMs : 0;
  float level = reached > holdDrain ? reached : holdDrain;
  level = level < 0 ? 0 : level > 1 ? 1 : level;
  holdDrain = level;
  const bool changed = (int)(menuBackHoldFill * STEPS) != (int)(level * STEPS) || (menuBackHoldFill > 0) != (level > 0);
  menuBackHoldFill = level;
  return changed;
}

__attribute__((weak)) void menuHoldRedraw() {}

void menuKeysBeginWith(MenuKeys *k, uint8_t keys) {
  k->previous = keys;  // the key that got us here may still be held: no edge until it is released and pressed again
  k->upArmed = false;
  k->downSince = k->downRepeatedAt = k->upSince = 0;
  menuHoldReset();  // a new screen: no box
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
  if (events & MENU_BACK) {  // done: the box goes (the screen usually goes with it)
    const bool shown = menuBackHoldFill > 0;
    menuHoldReset();
    if (shown)
      menuHoldRedraw();
  } else if (menuHoldStep(k->upArmed ? ms - k->upSince : 0, MENU_BACK_HOLD_MS, ms)) {
    menuHoldRedraw();
  }
  return events;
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

// ---- the Menu colour (board_menu.h) ----
void menuAccentEnsureLoaded() {
  if (menuAccentKnown)
    return;
  Preferences nvs;
  uint8_t index = 0;
  if (nvs.begin("tama", true))  // the namespace every app keeps its settings in
    index = nvs.getUChar(MENU_ACCENT_KEY, 0);
  nvs.end();
  menuLookSetAccent(index);
}
