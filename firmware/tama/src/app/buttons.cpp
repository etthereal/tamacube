#include "buttons.h"

#include <TamaBoard.h>

static uint8_t injectedMask = 0;
static uint32_t injectedUntilMs = 0;
static uint8_t heldKeys = 0;
static uint8_t latchedKeys = 0;
static uint32_t lastActivityMs = 0;

static bool keysSwapped = true;  // see buttons.h

void buttonsReloadRotation() {
#ifdef TAMA_BOARD_DEVKIT
  keysSwapped = false;  // the test unit's keys are wired in order, left to right
#else
  keysSwapped = !boardRotationFlipped();
#endif
}

uint8_t buttonsRead() {
  const RawKeys raw = boardReadKeys();
  uint8_t mask = 0;
  if (keysSwapped ? raw.c : raw.a)
    mask |= KEY_A;
  if (raw.b)
    mask |= KEY_B;
  if (keysSwapped ? raw.a : raw.c)
    mask |= KEY_C;
  return mask;
}

void buttonsInject(uint8_t mask, uint32_t ms) {
  injectedMask = mask;
  injectedUntilMs = millis() + ms;
}

bool buttonsInjecting() {
  return (int32_t)(injectedUntilMs - millis()) > 0;
}

uint8_t buttonsNow() {
  return buttonsRead() | (buttonsInjecting() ? injectedMask : 0);
}

bool buttonsPoll(uint8_t *pressed) {
  const uint8_t now = buttonsNow();
  *pressed = now & (uint8_t)~heldKeys;
  latchedKeys |= *pressed;
  const bool changed = now != heldKeys;
  heldKeys = now;
  if (now)
    lastActivityMs = millis();
  return changed;
}

uint8_t buttonsHeld() {
  return heldKeys;
}
uint32_t buttonsLastActivityMs() {
  return lastActivityMs;
}
bool buttonsIdle() {
  return heldKeys == 0 && latchedKeys == 0;
}

uint8_t buttonsForGame() {
  const uint8_t keys = heldKeys | latchedKeys;
  latchedKeys = 0;
  return keys;
}

void buttonsClear() {
  heldKeys = 0;
  latchedKeys = 0;
}
