#include "input.h"

#include "core.h"
#include "screen.h"

constexpr uint32_t TOUCH_RELEASE_MS = 50;  // a touch ends when the chip has reported none for this long (it reports "none" between reports)

static volatile unsigned currentMask = 0;
static volatile bool keyA = false, keyB = false, keyC = false;
static bool keysSwapped = true;

void inputBegin() {
  keysSwapped = !boardRotationFlipped();
}

unsigned inputMask() {
  return currentMask;
}

static volatile unsigned rawMask = 0;
unsigned inputRawMask() {
  return rawMask;
}

static volatile int colourTap = -1;
int inputTakeColourTap() {
  const int tap = colourTap;
  if (tap >= 0)
    colourTap = -1;
  return tap;
}

RawKeys inputKeys() {
  const uint8_t serial = menuSerialKeys();  // keys sent over serial for testing (TamaBoard's board_menu.h): the menus only
  RawKeys keys;
  keys.a = keyA || (serial & MENU_KEY_A);
  keys.b = keyB || (serial & MENU_KEY_B);
  keys.c = keyC || (serial & MENU_KEY_C);
  return keys;
}

int inputZoneAt(int x) {
  return x < LCD_WIDTH / 3 ? PIX_KEY_A : x < LCD_WIDTH * 2 / 3 ? PIX_KEY_B : PIX_KEY_C;
}

// The touch chip scans at full rate whenever it is awake, so it sleeps while the toy is switched off (the keys wake the toy, the
// glass does not: the owner's choice, 15 November). Its wake-up is a reset: it answers again about 150 ms later.
constexpr uint32_t TOUCH_WAKE_MS = 200;
static bool touchOff = false, touchWoke = false;
static uint32_t touchWokeMs = 0;

void inputTouchOn(bool on) {
  if (on != touchOff)
    return;
  touchOff = !on;
  if (on) {
    touchWake();
    touchWokeMs = millis();
    touchWoke = true;
  } else {
    touchSleep();
  }
  Serial.printf("[input] touch chip %s\n", on ? "awake" : "asleep");
}

static volatile uint32_t polls = 0;
uint32_t inputPolls() {
  return polls;
}

// One of the toy's buttons: down from the moment it goes down, and up no sooner than INPUT_TAP_MS later. A press that began while the
// menu was open stays the menu's: the toy never sees it, nor its release.
struct Hold {
  bool wasDown = false, ignore = false;
  uint32_t downSince = 0;
  bool step(bool down, uint32_t now) {
    if (down && !wasDown) {
      downSince = now;
      ignore = screenMenuOpen();
    }
    wasDown = down;
    if (ignore)
      return false;
    return down || now - downSince < INPUT_TAP_MS;
  }
  void cut(uint32_t now) {  // no tail after this press: up as soon as it is no longer down
    downSince = now - INPUT_TAP_MS;
  }
};

void inputPoll() {
  const uint32_t now = millis();
  RawKeys keys = boardReadKeys();
  if (keysSwapped) {
    const bool a = keys.a;
    keys.a = keys.c;
    keys.c = a;
  }
  keyA = keys.a;
  keyB = keys.b;
  keyC = keys.c;

  static int x = 0, y = 0;  // kept: a held finger must not flicker between the chip's reports
  static uint32_t touchedAtMs = 0;
  static bool touchedOnce = false;
  // All three of the toy's buttons at once (it heals a sick pet that way): the screen's zones take one finger each, and the chip
  // sees two fingers at most, so two fingers down in two different zones are A, B and C together. So are the board's three keys
  // held together (key C is then the toy's C, not its shutter).
  static uint32_t twoAtMs = 0;
  static bool twoOnce = false;
  int xs[2], ys[2];
  const bool touchReady = !touchOff && !(touchWoke && now - touchWokeMs < TOUCH_WAKE_MS);
  const int fingers = touchReady ? touchReadAll(xs, ys, 2) : 0;
  if (fingers > 0) {
    x = xs[0], y = ys[0];
    touchedAtMs = now;
    touchedOnce = true;
    if (fingers > 1 && inputZoneAt(xs[0]) != inputZoneAt(xs[1])) {
      twoAtMs = now;
      twoOnce = true;
    }
  }
  const bool touched = touchedOnce && now - touchedAtMs < TOUCH_RELEASE_MS;
  const bool allKeys = keys.a && keys.b && keys.c;
  const bool all = allKeys || (touched && twoOnce && now - twoAtMs < TOUCH_RELEASE_MS && !screenMenuOpen());
  // A touch that begins on a colour dot (drawn while the toy's camera is on) is that dot's until the finger lifts, and no button.
  static bool touchWas = false, touchIsDot = false;
  if (touched && !touchWas) {
    const int dot = screenColourDots() && !screenMenuOpen() ? screenDotAt(x, y) : -1;
    touchIsDot = dot >= 0;
    if (touchIsDot)
      colourTap = dot;
  }
  if (!touched)
    touchIsDot = false;
  touchWas = touched;
  // the zone under the finger now: sliding to another one moves the press (with two fingers down there is no one zone)
  const unsigned zone = touched && !touchIsDot && !all ? (unsigned)inputZoneAt(x) : 0;

  static Hold holds[4];  // A, B, C, shutter
  // A finger sliding from one zone into the next: the zone it left is up at once, not INPUT_TAP_MS later (the toy's slide across its
  // three pads, as in cooking, wants the first button up by the time the third goes down).
  static unsigned lastZone = 0;
  if (zone && lastZone && zone != lastZone)
    holds[lastZone == PIX_KEY_A ? 0 : lastZone == PIX_KEY_B ? 1 : 2].cut(now);
  lastZone = zone;
  const bool down[4] = {keys.a || zone == PIX_KEY_A || all, keys.b || zone == PIX_KEY_B || all, zone == PIX_KEY_C || all, keys.c && !allKeys};
  rawMask = (down[0] ? PIX_KEY_A : 0u) | (down[1] ? PIX_KEY_B : 0u) | (down[2] ? PIX_KEY_C : 0u) | (down[3] ? PIX_KEY_SHUTTER : 0u);
  unsigned mask = 0;
  for (int i = 0; i < 4; i++) {
    if (holds[i].step(down[i], now))
      mask |= 1u << i;  // PIX_KEY_A, _B, _C, _SHUTTER in that order
  }
  if (mask != currentMask)
    Serial.printf("[input] toy sees %s%s%s%s\n", mask & PIX_KEY_A ? "A " : "", mask & PIX_KEY_B ? "B " : "",
                  mask & PIX_KEY_C ? "C " : "", mask & PIX_KEY_SHUTTER ? "shutter" : mask ? "" : "nothing");
  currentMask = mask;
  polls = polls + 1;
}
