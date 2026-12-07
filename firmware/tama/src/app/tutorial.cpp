#include "tutorial.h"

#include "buttons.h"
#include "display.h"
#include "menus.h"
#include "setup_wizard.h"
#include "shake.h"
#include "ui.h"
#include <board_logo.h>
#include <board_menu_look.h>

namespace {

// One page: a title, up to four lines (the first in white, the rest grey, like an empty list's text), and which keys the picture marks.
struct Page {
  const char *title;
  const char *lines[4];
  uint8_t keys;          // KEY_* drawn lit in the picture of the three keys (0: no picture)
  const char *under[3];  // the word under each key in the picture (A, B, C), or nullptr
  bool holdC;            // the menu page: holding C fills its key for as long as it takes to open the menu, then the tour goes on
  bool colour;           // the Menu colour page: the setup's swatches, A steps through them
  bool shake;            // the Shake page: the owner shakes it and the shake limit is set from how hard (shake.cpp); boards with the sensor only
  bool logo;             // the Welcome page: the Tamacube logo between the title and its line (the owner, 5 December)
};

const Page PAGES[] = {
    {"Welcome!", {"Your device is nearly ready."}, 0, {}, false, false, false, true},  // ("almost" ran past the text's right edge)
    // "The menu" and "In the menus" as one page (the owner, 2 December): A and B lit with their words, C fills while it is held
    {"The menu", {"Hold C to open the menu.", "Holding C takes you back.", "Give it a go."}, KEY_A | KEY_B | KEY_C,
     {"down", "select", "hold"}, true, false},
    {"Menu colour", {}, 0, {}, false, true},
    {"ROMs and DLC", {"They are on the microSD card.", "Add more with the web app", "or Load files via USB."}, 0, {}, false, false},
    {"Shake to screenshot", {"Calibrate shake sensitivity", "Screenshots are taken by", "shaking the device.", "These are saved on the microSD card."}, 0, {}, false, false, true},
    {"Saving and power", {"Progress saves by itself.", "Power off is in the menu.", "B wakes it up."}, KEY_B, {nullptr, "wake", nullptr}, false, false},
    {"All set!", {"Have fun!", "Settings \xE2\x86\x92 Tutorial shows this again."}, 0, {}, false, false},
};
constexpr int ALL_PAGES = sizeof PAGES / sizeof PAGES[0];
// The pages of this run, in order: all of them, or all but the Menu colour (tutorialRun), and the Shake page only with the sensor.
uint8_t shownPages[ALL_PAGES];
int PAGE_COUNT = 0;
int shakesCounted = 0;  // the Shake page: the hard movements counted so far (shakeCalibrateStep)

// The picture of the three keys, where they sit under the screen (MENU_KEY_*_X): a lit key is filled in the menus' colour. On the
// menu page C starts empty and fills from the left while it is held (`fill`, 0..1).
constexpr int KEYS_TOP = 252, KEY_W = 64, KEY_H = 40;
// The Welcome page: the logo as wide as the menus' text (TamaBoard's board_logo.h, the loading screen's), its line under it.
constexpr int LOGO_TOP = 122, LOGO_LINE_Y = 240;
void drawLogo(uint16_t *canvas) {
  for (int y = 0; y < BOARD_LOGO_H; y++) {
    if (LOGO_TOP + y >= uiClipTop() && LOGO_TOP + y < uiClipBottom())  // (only the rows being drawn: ui.h)
      memcpy(canvas + (size_t)(LOGO_TOP + y) * UI_W + MENU_LEFT, BOARD_LOGO + (size_t)y * BOARD_LOGO_W, BOARD_LOGO_W * 2);
  }
}
void drawKeys(const Page &p, float fill) {
  static const int X[3] = {MENU_KEY_A_X, MENU_KEY_B_X, MENU_KEY_C_X};
  static const char *const NAME[3] = {"A", "B", "C"};
  static const uint8_t BIT[3] = {KEY_A, KEY_B, KEY_C};
  for (int k = 0; k < 3; k++) {
    const int x = X[k] - KEY_W / 2;
    const bool filling = p.holdC && BIT[k] == KEY_C;
    const bool lit = filling ? fill >= 1 : (p.keys & BIT[k]) != 0;
    uiFillRect(x - 2, KEYS_TOP - 2, KEY_W + 4, KEY_H + 4, MENU_SHEET);  // (drawn again on its own while C fills)
    const int baseline = menuLookBaseline(KEYS_TOP, KEY_H);
    if (lit) {
      uiFillRound(x, KEYS_TOP, KEY_W, KEY_H, MENU_BAR_RADIUS, MENU_ACCENT);
      uiTextCentered(UI_FONT_BODY, X[k], baseline, NAME[k], MENU_ON_ACCENT);
    } else if (filling) {
      // Fills from the left as C is held: the key's own shape cut straight at the edge, its letter black inside the fill, white outside.
      const int edge = x + (int)(KEY_W * fill + 0.5f);
      uiStrokeRound(x, KEYS_TOP, KEY_W, KEY_H, MENU_BAR_RADIUS, 2, MENU_ACCENT);
      uiClipCols(x, edge);
      uiFillRound(x, KEYS_TOP, KEY_W, KEY_H, MENU_BAR_RADIUS, MENU_ACCENT);
      uiTextCentered(UI_FONT_BODY, X[k], baseline, NAME[k], MENU_ON_ACCENT);
      uiClipCols(edge, x + KEY_W);
      uiTextCentered(UI_FONT_BODY, X[k], baseline, NAME[k], MENU_TEXT);
      uiClipCols(0, UI_W);
    } else {
      uiStrokeRound(x, KEYS_TOP, KEY_W, KEY_H, MENU_BAR_RADIUS, 2, MENU_THUMB);
      uiTextCentered(UI_FONT_BODY, X[k], baseline, NAME[k], MENU_QUIET);
    }
    if (p.under[k])
      uiTextCentered(UI_FONT_SMALL, X[k], KEYS_TOP + KEY_H + 26, p.under[k], lit || filling ? MENU_TEXT : MENU_QUIET);
  }
}

}  // namespace

// Draws a page into the canvas (the caller pushes it: all of it, or only the keys' rows while C fills).
static void drawTutorialPage(uint16_t *canvas, int page, float fill = 0) {
  UiDrawScope again([=](uint16_t *c) { drawTutorialPage(c, page, fill); });
  uiSetTarget(canvas);
  const Page &p = PAGES[shownPages[page]];
  if (uiClipTop() >= KEYS_TOP - 2 && uiClipBottom() <= KEYS_TOP + KEY_H + 2) {  // only the keys' rows (showFill)
    drawKeys(p, fill);
    return;
  }
  if (uiClipBottom() > uiClipTop())  // black around the sheet, as in the first-run setup
    memset(canvas + (size_t)uiClipTop() * UI_W, 0, (size_t)(uiClipBottom() - uiClipTop()) * UI_W * 2);
  menuLookSheet();
  menuLookTitle(p.title);
  char count[8];
  snprintf(count, sizeof count, "%d/%d", page + 1, PAGE_COUNT);
  // the same place on every page: the sheet's top right corner, above the title line (the owner, 2 December)
  uiTextRight(UI_FONT_SMALL, MENU_SHEET_X + MENU_SHEET_W - 14, MENU_SHEET_Y + 18, count, MENU_FAINT);
  if (p.colour) {  // the setup's screen: the swatches, a selection bar in the colour, where to change it later
    setupColourDraw();
    menuLookHelp("This can be changed later in Settings.");
    uiTextCentered(UI_FONT_SMALL, MENU_KEY_A_X, MENU_HINT_Y, "change", MENU_QUIET);  // (the set-up says "change" there too)
  } else if (p.shake) {  // its lines, what to do (or that it is done), and a dot per shake, filled in the menu colour as each counts
    menuLookEmpty(p.lines[0], p.lines[1], p.lines[2], p.lines[3]);  // (no line for the progress: the dots are it, the owner, 2 December)
    constexpr int DOT_D = 18, DOT_STEP = 36, DOT_Y = 282;
    for (int i = 0; i < SHAKE_CALIBRATE_MOVES; i++) {
      const int x = UI_W / 2 + (i - (SHAKE_CALIBRATE_MOVES - 1) / 2.0f) * DOT_STEP - DOT_D / 2;
      if (i < shakesCounted)
        uiFillRound(x, DOT_Y, DOT_D, DOT_D, DOT_D / 2, MENU_ACCENT);
      else
        uiStrokeRound(x, DOT_Y, DOT_D, DOT_D, DOT_D / 2, 2, MENU_THUMB);
    }
  } else if (p.logo) {
    drawLogo(canvas);
    uiText(UI_FONT_BODY, MENU_LEFT, LOGO_LINE_Y, p.lines[0], MENU_TEXT);
  } else {
    menuLookEmpty(p.lines[0], p.lines[1], p.lines[2], p.lines[3]);
  }
  if (p.keys)
    drawKeys(p, fill);
  const bool last = page == PAGE_COUNT - 1;
  uiTextCentered(UI_FONT_SMALL, MENU_KEY_B_X, MENU_HINT_Y, last ? "start" : "next", MENU_QUIET);
  if (p.holdC)
    return;  // C is the thing to try here: no back, no skip
  if (last)
    uiTextCentered(UI_FONT_SMALL, MENU_KEY_C_X, MENU_HINT_Y, "back", MENU_QUIET);
  else  // the same C key box as the menus' "hold: back" while C is held (board_menu_look.h)
    menuLookCKey(page > 0 ? "back" : nullptr, "hold: skip", page > 0 ? MENU_FAINT : MENU_QUIET);
}

static void showPage(uint16_t *canvas, int page) {
  drawTutorialPage(canvas, page);
  uiPush(canvas, 0, UI_H);
}

static void showFill(uint16_t *canvas, int page, float fill) {
  uiClipRows(KEYS_TOP - 2, KEYS_TOP + KEY_H + 2);
  drawTutorialPage(canvas, page, fill);
  uiPush(canvas, KEYS_TOP - 2, KEY_H + 4);
  uiClipRows(0, UI_H);
}

void tutorialRun(uint16_t *given, bool askColour) {
  uint16_t *canvas = given ? given : uiCanvasAlloc();
  if (!canvas)
    return;
  PAGE_COUNT = 0;
  for (int i = 0; i < ALL_PAGES; i++) {
    if ((askColour || !PAGES[i].colour) && (!PAGES[i].shake || shakeAvailable()))
      shownPages[PAGE_COUNT++] = (uint8_t)i;
  }
  Serial.printf("[tutorial] start, %d pages\n", PAGE_COUNT);
  int page = 0;
  showPage(canvas, page);
  MenuKeys keys;
  menuKeysBegin(&keys);
  uint32_t cSince = 0, lastMs = millis();  // the menu page: when C went down (0: not held)
  float level = 0;  // how full its C key is: what the hold reached, or going down after an early let-go
  int shownRows = 0;
  int calibrating = -1;  // the Shake page being shown: its index (the sensor is on and counting), else -1
  for (;;) {
    menuServiceSerial(canvas);  // serial a / b / c / C and U, as in the menus
    if (PAGES[shownPages[page]].shake) {
      if (calibrating != page) {
        calibrating = page;
        shakeCalibrateBegin();
        shakesCounted = 0;
        showPage(canvas, page);
      }
      const int counted = shakeCalibrateStep();
      if (counted != shakesCounted) {
        shakesCounted = counted;
        showPage(canvas, page);
      }
    } else if (calibrating >= 0) {
      calibrating = -1;
      shakeCalibrateEnd();
    }
    const uint8_t ev = menuKeysPoll(&keys);
    if (PAGES[shownPages[page]].holdC) {
      const bool cDown = (buttonsNow() & (KEY_A | KEY_B | KEY_C)) == KEY_C;
      if (cDown && !cSince)
        cSince = millis() | 1;
      if (!cDown)
        cSince = 0;
      const uint32_t ms = millis();
      const float reached = cSince ? min(1.0f, (ms - cSince) / (float)MENU_OPEN_HOLD_MS) : 0;
      level = max(reached, max(0.0f, level - (ms - lastMs) / (float)MENU_HOLD_DRAIN_MS));  // let go: it goes back down slowly
      lastMs = ms;
      const int rows = (int)(level * KEY_W + 0.5f);  // (columns: it fills sideways)
      if (rows != shownRows) {
        showFill(canvas, page, level);
        shownRows = rows;
      }
      if (reached >= 1) {  // held as long as a game takes to open the menu: on to the menu's keys
        delay(250);
        cSince = 0;
        level = 0;
        shownRows = 0;
        showPage(canvas, ++page);
        menuKeysBegin(&keys);  // the C still held is not a press on the next page
        continue;
      }
      if (ev & (MENU_CHOOSE | MENU_DOWN)) {
        cSince = 0;
        level = 0;
        shownRows = 0;
        showPage(canvas, ++page);
      }
      delay(10);
      continue;
    }
    if (ev & MENU_BACK)
      break;  // skipped
    if (PAGES[shownPages[page]].colour && (ev & MENU_DOWN)) {  // A on the colour page: the next colour, kept at once; B goes on
      setupColourStep();
      showPage(canvas, page);
      delay(10);
      continue;
    }
    if (ev & (MENU_CHOOSE | MENU_DOWN)) {
      if (++page == PAGE_COUNT)
        break;
      showPage(canvas, page);
    } else if ((ev & MENU_UP) && page > 0) {
      showPage(canvas, --page);
    }
    delay(10);
  }
  if (calibrating >= 0)
    shakeCalibrateEnd();
  Serial.printf("[tutorial] done at page %d of %d\n", min(page + 1, PAGE_COUNT), PAGE_COUNT);
  if (!given)
    uiCanvasFree(canvas);
  gfx->fillScreen(RGB565_BLACK);
}
