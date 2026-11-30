#include "boardtime.h"

#include "app.h"
#include "buttons.h"
#include "display.h"
#include "game.h"
#include "ui.h"
#include <board_menu_look.h>

// The menus' colours (board_menu_look.h): the field being set in the one colour with black digits, the others grey.
constexpr uint16_t COLOUR_KEY = MENU_QUIET, COLOUR_BOX = MENU_TRACK;
#define COLOUR_ACTIVE MENU_ACCENT  // (the Menu colour setting: read when it is drawn)
constexpr uint32_t SERIAL_KEY_MS = 150, REPEAT_DELAY_MS = 450, REPEAT_EVERY_MS = 90, SKIP_HOLD_MS = 1500;

static const char *const MONTHS[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

static volatile bool resyncRequested = false;
void boardTimeResyncRequest() {
  resyncRequested = true;
}
bool boardTimeResyncTake() {
  const bool was = resyncRequested;
  resyncRequested = false;
  return was;
}

// No game takes the board's time any more (the owner, 24 November: "I don't think having a globally set time variable is the best
// option. I think users are going to be okay with manually setting time for their tamas", and "while a game is not running, its
// time should stand still"). Every game keeps the time set in it, as on the toy, and it counts only while that game runs. It was:
// gameSettings.followTime && boardRtcValid(), with "Time" and "Manually select time" rows in the menu and a time question in the
// first set-up. The code behind this switch (each core's "apply the board time") is still there, unused, until this has been lived
// with on the board.
bool boardTimeFollowed() {
  return false;
}

void boardTimeText(char *out, size_t size) {
  BoardTime t;
  if (!boardRtcValid() || !boardRtcRead(&t)) {
    snprintf(out, size, "Not set");
    return;
  }
  snprintf(out, size, "%02d:%02d  %d %s", t.hour, t.minute, t.day, MONTHS[(t.month - 1) % 12]);
}

// The firmware's own build date is a good first guess for a clock that was never set.
static BoardTime buildTime() {
  BoardTime t = {2026, 1, 1, 12, 0, 0};
  char month[4] = {0};
  int day = 1, year = 2026, h = 12, m = 0, s = 0;
  if (sscanf(__DATE__, "%3s %d %d", month, &day, &year) == 3) {
    for (int i = 0; i < 12; i++)
      if (!strncmp(month, MONTHS[i], 3))
        t.month = (uint8_t)(i + 1);
    t.day = (uint8_t)day;
    t.year = (uint16_t)year;
  }
  if (sscanf(__TIME__, "%d:%d:%d", &h, &m, &s) == 3) {
    t.hour = (uint8_t)h;
    t.minute = (uint8_t)m;
  }
  return t;
}

enum Field { F_YEAR, F_MONTH, F_DAY, F_HOUR, F_MINUTE, F_COUNT };

static void adjust(BoardTime &t, int field, int delta) {
  switch (field) {
    case F_YEAR: t.year = (uint16_t)constrain((int)t.year + delta, 2024, 2099); break;
    case F_MONTH: t.month = (uint8_t)(((int)t.month - 1 + delta + 12) % 12 + 1); break;
    case F_DAY: t.day = (uint8_t)(((int)t.day - 1 + delta + 31) % 31 + 1); break;
    case F_HOUR: t.hour = (uint8_t)(((int)t.hour + delta + 24) % 24); break;
    case F_MINUTE: t.minute = (uint8_t)(((int)t.minute + delta + 60) % 60); break;
  }
  const int last = boardTimeDaysInMonth(t.year, t.month);
  if (t.day > last)
    t.day = (uint8_t)last;
}

static void drawBox(int x, int top, int w, const char *text, bool active) {
  uiFillRound(x, top, w, 56, MENU_BAR_RADIUS, active ? COLOUR_ACTIVE : COLOUR_BOX, 16);
  uiTextCentered(UI_FONT_HEAD, x + w / 2, top + 40, text, active ? MENU_ON_ACCENT : MENU_TEXT);
}

static void drawTimeScreen(uint16_t *canvas, const BoardTime &t, int field, bool allowSkip) {
  UiDrawScope again([=](uint16_t *c) { drawTimeScreen(c, t, field, allowSkip); });  // (its own push at the end is left out then: ui.h)
  uiSetTarget(canvas);
  if (uiClipBottom() > uiClipTop())
    memset(canvas + (size_t)uiClipTop() * UI_W, 0, (size_t)(uiClipBottom() - uiClipTop()) * UI_W * 2);
  uiTextCentered(UI_FONT_HEAD, 240, 96, "Set the time", UI_WHITE);
  char text[8];
  constexpr int YEAR_W = 104, PAIR_W = 68, GAP = 22, ROW1 = 176, ROW2 = 262;
  int x = (480 - (YEAR_W + 2 * PAIR_W + 2 * GAP)) / 2;
  snprintf(text, sizeof text, "%04d", t.year);
  drawBox(x, ROW1, YEAR_W, text, field == F_YEAR);
  x += YEAR_W + GAP;
  snprintf(text, sizeof text, "%02d", t.month);
  drawBox(x, ROW1, PAIR_W, text, field == F_MONTH);
  x += PAIR_W + GAP;
  snprintf(text, sizeof text, "%02d", t.day);
  drawBox(x, ROW1, PAIR_W, text, field == F_DAY);
  x = (480 - (2 * PAIR_W + GAP)) / 2;
  snprintf(text, sizeof text, "%02d", t.hour);
  drawBox(x, ROW2, PAIR_W, text, field == F_HOUR);
  uiTextCentered(UI_FONT_HEAD, x + PAIR_W + GAP / 2, ROW2 + 38, ":", UI_WHITE);
  snprintf(text, sizeof text, "%02d", t.minute);
  drawBox(x + PAIR_W + GAP, ROW2, PAIR_W, text, field == F_MINUTE);
  // The keys' words over the keys, as on every menu (the owner, 24 November: they were three sentences stacked in the middle,
  // "A   year up"): A takes the lit field down, C up, B goes on to the next field and saves on the last.
  uiTextCentered(UI_FONT_SMALL, MENU_KEY_A_X, MENU_HINT_Y, "down", COLOUR_KEY);
  uiTextCentered(UI_FONT_SMALL, MENU_KEY_B_X, MENU_HINT_Y, field == F_MINUTE ? "save" : "next", COLOUR_KEY);
  uiTextCentered(UI_FONT_SMALL, MENU_KEY_C_X, MENU_HINT_Y, "up", COLOUR_KEY);
  if (allowSkip)  // the first set-up only: under B's word, as "hold: back" sits under C's on a menu
    uiTextCentered(UI_FONT_SMALL, MENU_KEY_B_X, MENU_HINT_Y + MENU_KEY_LINE, "hold: skip", MENU_FAINT);
  uiPush(canvas, 0, UI_H);
}

bool timeSetRun(uint16_t *given, bool allowSkip) {
  uint16_t *canvas = given ? given : uiCanvasAlloc();
  if (!canvas)
    return false;
  BoardTime t = buildTime();
  BoardTime current;
  if (boardRtcValid() && boardRtcRead(&current) && boardTimeFieldsOk(current))
    t = current;
  int field = F_YEAR;
  bool saved = false;
  drawTimeScreen(canvas, t, field, allowSkip);
  uint8_t previous = buttonsNow();
  uint32_t heldSince = 0, lastRepeat = 0, bHeldSince = 0;
  for (;;) {
    while (Serial.available()) {  // serial test input: a / b / c press that key, U sends the screen
      const int ch = Serial.read();
      if (ch == 'a' || ch == 'b' || ch == 'c')
        buttonsInject(ch == 'a' ? KEY_A : ch == 'b' ? KEY_B : KEY_C, SERIAL_KEY_MS);
      if (ch == 'U')
        uiDumpCanvas(canvas);
    }
    const uint8_t keys = buttonsNow(), pressed = keys & (uint8_t)~previous;
    previous = keys;
    const uint32_t now = millis();
    bool redraw = false;
    int delta = 0;
    if (pressed & (KEY_A | KEY_C)) {
      delta = (pressed & KEY_A) ? -1 : 1;  // A down, C up, as the words over those keys say on every screen
      heldSince = now;
      lastRepeat = now;
    } else if ((keys & (KEY_A | KEY_C)) && heldSince && now - heldSince > REPEAT_DELAY_MS && now - lastRepeat > REPEAT_EVERY_MS) {
      delta = (keys & KEY_A) ? -1 : 1;
      lastRepeat = now;
    }
    if (!(keys & (KEY_A | KEY_C)))
      heldSince = 0;
    if (delta) {
      adjust(t, field, delta);
      redraw = true;
    }
    if (pressed & KEY_B)
      bHeldSince = now;
    if (!(keys & KEY_B)) {
      if (bHeldSince && now - bHeldSince < SKIP_HOLD_MS) {  // a short press of B
        if (field == F_MINUTE) {
          t.second = 0;
          saved = boardRtcWrite(t);
          Serial.printf("[time] set to %04d-%02d-%02d %02d:%02d (%s)\n", t.year, t.month, t.day, t.hour, t.minute,
                        saved ? "ok" : "the clock did not take it");
          break;
        }
        field++;
        redraw = true;
      }
      bHeldSince = 0;
    } else if (allowSkip && bHeldSince && now - bHeldSince >= SKIP_HOLD_MS) {
      Serial.println("[time] skipped");
      break;
    }
    if (redraw)
      drawTimeScreen(canvas, t, field, allowSkip);
    delay(10);
  }
  if (!given)
    uiCanvasFree(canvas);
  gfx->fillScreen(RGB565_BLACK);
  buttonsClear();
  return saved;
}

void boardTimeBootPrompt() {
  if (!boardRtcPresent() || boardRtcValid())
    return;
  if (prefs.getBool("rtcskip", false))
    return;
  Serial.println("[time] the clock is not set");
  if (!timeSetRun(nullptr, true))
    prefs.putBool("rtcskip", true);  // skipped: do not ask again at every boot (the menu has the entry)
}
