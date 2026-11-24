#include "input.h"

#include <TamaBoard.h>

#include "../core/smart_if.h"
#include "screen.h"

constexpr unsigned ZONE_BOTTOM_RIGHT = 1, ZONE_TOP_RIGHT = 2, ZONE_TOP_LEFT = 4, ZONE_BOTTOM_LEFT = 8;
constexpr uint32_t BUTTON_TAP_MS = 150;     // the shortest the game sees the button for, however quick the tap on C
constexpr uint32_t TOUCH_RELEASE_MS = 50;   // a touch ends when the chip has reported none for this long
constexpr uint32_t SIMULATED_TRACE_MS = 400;  // what the game sees is printed until this long after a simulated press

// The game counts steps, not time. Its menu icons open after 13 steps in one zone, but its number spinners (the date and time) add one
// at once and repeat after 8: so a quick tap is kept up only until the game responds (its response counter moves), 16 steps at most.
// A swipe is 3..12 steps in one zone and then another.
constexpr uint32_t GAME_TAP_STEPS = 16, GAME_SWIPE_STEPS = 5;
constexpr int GAME_RESPONSES = 0x0603;  // RAM word the game counts up when it acts on a touch (its touch sound): +1 at once on a spinner, at step 13 on an icon
constexpr int SWIPE_PX = 40;         // the finger moved this far on the panel: a swipe, wherever on the picture it started
constexpr int STILL_PX = 12;         // moved less than this: not on its way to being a swipe
constexpr uint32_t HOLD_MS = 250;    // a still finger after this long is a hold: the game sees it until it lets go
constexpr uint32_t DRAG_MS = 1000;   // a slow drag that never gets as far as a swipe becomes a hold too

static volatile unsigned currentMask = 0, injectedMask = 0, simulatedKeys = 0;
static volatile uint32_t injectedUntilMs = 0, simulatedKeysUntilMs = 0, simulatedTouchUntilMs = 0;
static volatile uint32_t swipeStartMs = 0, swipeMs = 0;
static volatile int simulatedX = 0, simulatedY = 0, swipeX0 = 0, swipeY0 = 0, swipeX1 = 0, swipeY1 = 0;
static volatile bool keyA = false, keyB = false, keyC = false;
static bool keysSwapped = true;

void inputBegin() {
  keysSwapped = !boardRotationFlipped();
}

int inputKeyCPin() {
  return keysSwapped ? PIN_BTN_A : PIN_BTN_C;
}

void inputInject(unsigned mask, uint32_t ms) {
  injectedMask = mask;
  injectedUntilMs = millis() + ms;
}

void inputSimulateKeys(unsigned keys, uint32_t ms) {
  simulatedKeys = keys;
  simulatedKeysUntilMs = millis() + ms;
}

void inputSimulateTouch(int x, int y, uint32_t ms) {
  simulatedX = x;
  simulatedY = y;
  simulatedTouchUntilMs = millis() + ms;
}

void inputSimulateSwipe(int x0, int y0, int x1, int y1, uint32_t ms) {
  swipeX0 = x0;
  swipeY0 = y0;
  swipeX1 = x1;
  swipeY1 = y1;
  swipeMs = ms;
  swipeStartMs = millis();
  simulatedTouchUntilMs = swipeStartMs + ms;
}

unsigned inputMask() {
  return currentMask;
}
RawKeys inputKeys() {
  const uint8_t serial = menuSerialKeys();  // keys sent over serial for testing (TamaBoard's board_menu.h): the menus only
  RawKeys keys;
  keys.a = keyA || (serial & MENU_KEY_A);
  keys.b = keyB || (serial & MENU_KEY_B);
  keys.c = keyC || (serial & MENU_KEY_C);
  return keys;
}

// C is the game's button from the moment it goes down, as on the other devices: held for 2 s it opens the menu, and from then on
// the game sees no keys. A press that began in the menu stays the menu's. A very short tap is kept up for BUTTON_TAP_MS, or the
// game, which looks at its keys once a step, could miss it.
static bool cDown(bool c, uint32_t now) {
  static bool wasDown = false, ignore = false;
  static uint32_t downSince = 0;
  if (c && !wasDown) {
    downSince = now;
    ignore = screenMenuOpen();  // this press belongs to the menu
  }
  wasDown = c;
  if (ignore)
    return false;
  return c || now - downSince < BUTTON_TAP_MS;
}

// A and B are the bottom corners of the touch screen to the game. A press that began in the menu stays the menu's, as C's does:
// closing the menu with B (its Back row, or the Smart picked in the game list) must not tap the game's bottom right corner.
struct MenuKey {
  bool wasDown = false, ignore = false;
  bool step(bool down) {
    if (down && !wasDown)
      ignore = screenMenuOpen();
    wasDown = down;
    return down && !ignore;
  }
};

static unsigned zoneAt(int x, int y) {
  const bool right = x >= LCD_WIDTH / 2, bottom = y >= LCD_HEIGHT / 2;
  return right ? (bottom ? ZONE_BOTTOM_RIGHT : ZONE_TOP_RIGHT) : (bottom ? ZONE_BOTTOM_LEFT : ZONE_TOP_LEFT);
}

// What the game is shown after a tap or a swipe, timed in the game's steps; a 0 is a moment of no touch.
static unsigned played[3];
static int playedSteps = 0, playedStep = 0;
static uint32_t playedStepCycles = 0, playedSince = 0;
static bool untilResponse = false;  // a tap: ends as soon as the game responds
static uint16_t responsesAtDown = 0;

static void play(unsigned a, unsigned b, unsigned c, int n, uint32_t stepCycles) {
  played[0] = a;
  played[1] = b;
  played[2] = c;
  playedSteps = n;
  playedStep = 0;
  playedStepCycles = stepCycles;
  playedSince = (uint32_t)sm_cycles();
  untilResponse = false;
}

static bool isPlaying() {
  return playedStep < playedSteps;
}

static unsigned playing() {
  if (playedStep >= playedSteps)
    return 0;
  if (untilResponse && (uint16_t)sm_peek(GAME_RESPONSES) != responsesAtDown) {
    playedStep = playedSteps;
    return 0;
  }
  const uint32_t cycles = (uint32_t)sm_cycles();
  if (cycles - playedSince >= playedStepCycles) {
    playedSince = cycles;
    if (++playedStep >= playedSteps)
      return 0;
  }
  return played[playedStep];
}

// A swipe goes the way the finger went, from wherever it started: the game wants it to cross from one side of the picture to the other.
// The game has been seeing the zone the finger came down on; if that is not where the swipe starts, it first sees the finger lift, so
// it doesn't take that zone and the swipe's start as a swipe the other way.
static void playSwipe(int x0, int y0, int dx, int dy, unsigned seen) {
  unsigned from, to;
  if (abs(dy) >= abs(dx)) {
    const bool right = x0 >= LCD_WIDTH / 2;
    const unsigned top = right ? ZONE_TOP_RIGHT : ZONE_TOP_LEFT, bottom = right ? ZONE_BOTTOM_RIGHT : ZONE_BOTTOM_LEFT;
    from = dy < 0 ? bottom : top;
    to = dy < 0 ? top : bottom;
  } else {
    const bool bottom = y0 >= LCD_HEIGHT / 2;
    const unsigned left = bottom ? ZONE_BOTTOM_LEFT : ZONE_TOP_LEFT, right = bottom ? ZONE_BOTTOM_RIGHT : ZONE_TOP_RIGHT;
    from = dx < 0 ? right : left;
    to = dx < 0 ? left : right;
  }
  const uint32_t step = GAME_SWIPE_STEPS * (uint32_t)sm_frame_cycles();
  if (seen && seen != from)
    play(0, from, to, 3, step);
  else
    play(from, to, 0, 2, step);
}

// The game sees the zone under the finger from the moment it comes down, so its count towards a tap starts at once. A quick tap is
// then kept up until the game responds to it; a swipe is played the way the finger went.
static unsigned touchZones(bool touched, int x, int y, uint32_t now) {
  enum State { Idle, Deciding, Holding, Finished };  // Finished: the gesture was played, only letting go matters now
  static State state = Idle;
  static int x0 = 0, y0 = 0, lastX = 0, lastY = 0;
  static uint32_t downSince = 0, downCycles = 0;
  const unsigned shown = playing();
  if (!touched) {
    const bool decided = state == Deciding;  // the finger just lifted: the tap or swipe is played from here
    if (decided) {
      const int dx = lastX - x0, dy = lastY - y0;
      if (abs(dx) >= SWIPE_PX || abs(dy) >= SWIPE_PX) {
        playSwipe(x0, y0, dx, dy, zoneAt(x0, y0));
      } else {
        const uint32_t seen = (uint32_t)sm_cycles() - downCycles, tap = GAME_TAP_STEPS * (uint32_t)sm_frame_cycles();
        if (seen < tap && (uint16_t)sm_peek(GAME_RESPONSES) == responsesAtDown) {
          play(zoneAt(x0, y0), 0, 0, 1, tap - seen);
          untilResponse = true;
        }
      }
    }
    state = Idle;
    // What was just started, not `shown` (read before it was): that 0 for one poll split a tap in two when the game read its touch
    // just then, and neither half was long enough to open anything (the touch ripple, then no action).
    return decided ? playing() : shown;
  }
  switch (state) {
    case Idle:
      if (isPlaying())  // the last gesture is still being played
        return shown;
      x0 = lastX = x;
      y0 = lastY = y;
      downSince = now;
      downCycles = (uint32_t)sm_cycles();
      responsesAtDown = (uint16_t)sm_peek(GAME_RESPONSES);
      if (!screenInPicture(x, y)) {  // touches that start on the black border don't count
        state = Finished;
        return 0;
      }
      state = Deciding;
      return zoneAt(x0, y0);
    case Deciding: {
      lastX = x;
      lastY = y;
      const int dx = x - x0, dy = y - y0;
      if (abs(dx) >= SWIPE_PX || abs(dy) >= SWIPE_PX) {
        playSwipe(x0, y0, dx, dy, zoneAt(x0, y0));
        state = Finished;
        return playing();
      }
      const bool still = abs(dx) < STILL_PX && abs(dy) < STILL_PX;
      if (now - downSince >= (still ? HOLD_MS : DRAG_MS))
        state = Holding;
      return zoneAt(x0, y0);
    }
    case Holding:
      return screenInPicture(x, y) ? zoneAt(x, y) : 0;
    default:
      return shown;
  }
}

void inputPoll() {
  const uint32_t now = millis();
  RawKeys keys = boardReadKeys();
  if (keysSwapped) {
    const bool a = keys.a;
    keys.a = keys.c;
    keys.c = a;
  }
  if (now < simulatedKeysUntilMs) {
    keys.a |= (simulatedKeys & INPUT_KEY_A) != 0;
    keys.b |= (simulatedKeys & INPUT_KEY_B) != 0;
    keys.c |= (simulatedKeys & INPUT_KEY_C) != 0;
  }
  keyA = keys.a;
  keyB = keys.b;
  keyC = keys.c;
  unsigned mask = 0;
  if (cDown(keys.c, now))
    mask |= INPUT_BUTTON;
  static MenuKey gameA, gameB;
  if (gameA.step(keys.a))
    mask |= ZONE_BOTTOM_LEFT;
  if (gameB.step(keys.b))
    mask |= ZONE_BOTTOM_RIGHT;
  static int x = 0, y = 0;  // kept: the touch chip reports "no touch" between its reports, and a held finger must not flicker
  static uint32_t touchedAtMs = 0;
  static bool touchedOnce = false;
  if (touchRead(&x, &y)) {
    touchedAtMs = now;
    touchedOnce = true;
  }
  bool touched = touchedOnce && now - touchedAtMs < TOUCH_RELEASE_MS;
  int tx = x, ty = y;
  if (now < simulatedTouchUntilMs) {
    if (swipeMs) {
      const int done = (int)(now - swipeStartMs), total = (int)swipeMs;
      tx = swipeX0 + (swipeX1 - swipeX0) * done / total;
      ty = swipeY0 + (swipeY1 - swipeY0) * done / total;
    } else {
      tx = simulatedX;
      ty = simulatedY;
    }
    touched = true;
  } else {
    swipeMs = 0;
  }
  mask |= touchZones(touched, tx, ty, now);
  if (now < injectedUntilMs)
    mask |= injectedMask;
  if (mask != currentMask && now < max(simulatedKeysUntilMs, simulatedTouchUntilMs) + SIMULATED_TRACE_MS)
    Serial.printf("[input] game sees %02x\n", mask);
  currentMask = mask;
}
