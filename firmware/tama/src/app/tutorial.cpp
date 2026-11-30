#include "tutorial.h"

#include "buttons.h"
#include "display.h"
#include "menus.h"
#include "ui.h"
#include <board_menu_look.h>

namespace {

// One page: a title, up to four lines (the first in white, the rest grey, like an empty list's text), and which keys the picture marks.
struct Page {
  const char *title;
  const char *lines[4];
  uint8_t keys;       // KEY_* drawn lit in the picture of the three keys (0: no picture)
  const char *under[3];  // the word under each key in the picture (A, B, C), or nullptr
};

const Page PAGES[] = {
    {"Welcome!", {"Your Tamacube is ready."}, 0, {}},
    {"The menu", {"Hold C for 2 seconds.", "Opens the menu in any game."}, KEY_C, {nullptr, nullptr, "hold 2 s"}},
    {"In the menus", {"Hold C to go back."}, KEY_A | KEY_B | KEY_C, {"down", "choose", "up"}},
    {"Your games", {"Games live on the card.", "Add more with the web app", "or Load files via USB."}, 0, {}},
    {"Saving and power", {"Progress saves by itself.", "Power off is in the menu.", "B wakes it up."}, KEY_B, {nullptr, "wake", nullptr}},
    {"All set!", {"Have fun!", "Settings \xE2\x86\x92 Tutorial shows this again."}, 0, {}},
};
constexpr int PAGE_COUNT = sizeof PAGES / sizeof PAGES[0];

// The picture of the three keys, where they sit under the screen (MENU_KEY_*_X): a lit key is filled in the menus' colour.
constexpr int KEYS_TOP = 252, KEY_W = 64, KEY_H = 40;
void drawKeys(const Page &p) {
  static const int X[3] = {MENU_KEY_A_X, MENU_KEY_B_X, MENU_KEY_C_X};
  static const char *const NAME[3] = {"A", "B", "C"};
  static const uint8_t BIT[3] = {KEY_A, KEY_B, KEY_C};
  for (int k = 0; k < 3; k++) {
    const bool lit = p.keys & BIT[k];
    const int x = X[k] - KEY_W / 2;
    if (lit)
      uiFillRound(x, KEYS_TOP, KEY_W, KEY_H, MENU_BAR_RADIUS, MENU_ACCENT);
    else
      uiStrokeRound(x, KEYS_TOP, KEY_W, KEY_H, MENU_BAR_RADIUS, 2, MENU_THUMB);
    uiTextCentered(UI_FONT_BODY, X[k], menuLookBaseline(KEYS_TOP, KEY_H), NAME[k], lit ? MENU_ON_ACCENT : MENU_QUIET);
    if (p.under[k])
      uiTextCentered(UI_FONT_SMALL, X[k], KEYS_TOP + KEY_H + 26, p.under[k], lit ? MENU_TEXT : MENU_QUIET);
  }
}

}  // namespace

static void drawTutorialPage(uint16_t *canvas, int page) {
  UiDrawScope again([=](uint16_t *c) { drawTutorialPage(c, page); });
  uiSetTarget(canvas);
  if (uiClipBottom() > uiClipTop())  // black around the sheet, as in the first-run setup
    memset(canvas + (size_t)uiClipTop() * UI_W, 0, (size_t)(uiClipBottom() - uiClipTop()) * UI_W * 2);
  const Page &p = PAGES[page];
  menuLookSheet();
  menuLookTitle(p.title);
  char count[8];
  snprintf(count, sizeof count, "%d/%d", page + 1, PAGE_COUNT);
  uiTextRight(UI_FONT_SMALL, MENU_RIGHT, MENU_TITLE_Y, count, MENU_FAINT);
  menuLookEmpty(p.lines[0], p.lines[1], p.lines[2], p.lines[3]);
  if (p.keys)
    drawKeys(p);
  const bool last = page == PAGE_COUNT - 1;
  uiTextCentered(UI_FONT_SMALL, MENU_KEY_B_X, MENU_HINT_Y, last ? "start" : "next", MENU_QUIET);
  if (page > 0)
    uiTextCentered(UI_FONT_SMALL, MENU_KEY_C_X, MENU_HINT_Y, "back", MENU_QUIET);
  if (!last)
    uiTextCentered(UI_FONT_SMALL, MENU_KEY_C_X, MENU_HINT_Y + MENU_KEY_LINE, "hold: skip", page > 0 ? MENU_FAINT : MENU_QUIET);
  uiPush(canvas, 0, UI_H);
}

void tutorialRun(uint16_t *given) {
  uint16_t *canvas = given ? given : uiCanvasAlloc();
  if (!canvas)
    return;
  Serial.println("[tutorial] start");
  int page = 0;
  drawTutorialPage(canvas, page);
  MenuKeys keys;
  menuKeysBegin(&keys);
  for (;;) {
    menuServiceSerial(canvas);  // serial a / b / c / C and U, as in the menus
    const uint8_t ev = menuKeysPoll(&keys);
    if (ev & MENU_BACK)
      break;  // skipped
    if (ev & (MENU_CHOOSE | MENU_DOWN)) {
      if (++page == PAGE_COUNT)
        break;
      drawTutorialPage(canvas, page);
    } else if ((ev & MENU_UP) && page > 0) {
      drawTutorialPage(canvas, --page);
    }
    delay(10);
  }
  Serial.printf("[tutorial] done at page %d of %d\n", min(page + 1, PAGE_COUNT), PAGE_COUNT);
  if (!given)
    uiCanvasFree(canvas);
  gfx->fillScreen(RGB565_BLACK);
}
