// The look of every menu in every app (the owner, 24 November: "I want the style and menus to be consistent no matter what"): one set of
// positions, colours and pieces, so that the three apps' menus cannot drift apart. Each app has its own copy of the drawing toolkit
// (ui.h / ui.cpp), with the same names: include that first, then this.
//
// The menu is a flat black sheet exactly over the game's picture (the 384-pixel square in the middle of the panel), so a border chosen
// for the game stays whole around it. Everything on it starts at one left edge and ends at one right edge; sizes come from one scale
// of 8 pixels. One colour marks the selection, with black text on it; everything else is white or grey, and red only warns.
#pragma once
#include "board_menu.h"

constexpr int MENU_SHEET_X = 48, MENU_SHEET_Y = 48, MENU_SHEET_W = 384, MENU_SHEET_H = 384;
constexpr int MENU_LEFT = 72, MENU_RIGHT = 408;                    // where text starts and where values end
constexpr int MENU_BAR_X = 56, MENU_BAR_W = 368, MENU_BAR_RADIUS = 8;  // the selection
constexpr int MENU_TITLE_Y = 92;
constexpr int MENU_ROW_TOP = 112;
constexpr int MENU_PAGE_ROW_H = 40;                                // a page of things to open (the menu itself)
constexpr int MENU_LIST_ROW_H = 32, MENU_LIST_ROWS = 7;            // a list of settings or items: seven rows, then it scrolls
constexpr int MENU_HELP_Y = 372, MENU_HELP_LINE = 22;              // the last help line; one before it sits a line higher
constexpr int MENU_HINT_Y = 400;                                   // the key hints; "hold: back" is MENU_KEY_LINE under "up"
constexpr int MENU_SCROLL_X = 427, MENU_SCROLL_W = 3;
// The rows of the panel a menu keeps and pushes: the sheet's, with the title's above MENU_ROWS_TOP (all even: the panel ignores odd windows).
constexpr int MENU_KEPT_TOP = MENU_SHEET_Y, MENU_ROWS_TOP = 104, MENU_KEPT_BOTTOM = MENU_SHEET_Y + MENU_SHEET_H;
constexpr int MENU_FOOT_TOP = 334;  // the help lines (the first of two starts at 336) and the key hints: from here to the sheet's end

// The game list: the game's picture on the left, five rows on the right.
constexpr int MENU_PICTURE_X = MENU_LEFT, MENU_PICTURE_Y = 116;
constexpr int MENU_GAME_ROW_TOP = 116, MENU_GAME_ROW_H = 48, MENU_GAME_BAR_H = 40, MENU_GAME_ROWS = 5;
constexpr int MENU_GAME_BAR_X = 216, MENU_GAME_BAR_W = 208, MENU_GAME_TEXT_X = 232;

// While the card is read: a line, a bar, a count.
constexpr int MENU_LOADING_LINE_Y = 150, MENU_LOADING_BAR_Y = 168, MENU_LOADING_BAR_H = 8, MENU_LOADING_COUNT_Y = 204;
constexpr int MENU_LOADING_BAND_TOP = 160, MENU_LOADING_BAND_BOTTOM = 212;  // the bar and the count: all that changes

constexpr uint16_t MENU_SHEET = 0x0000;
// The one colour: the selection, marks and loading bars. Settings > Menu colour picks it (the owner, 29 November: these seven from the
// mock-ups); egg yellow, the owner's pick of 24 November, is the default. All are light, so the text on them stays black. Kept in NVS
// under MENU_ACCENT_KEY in the "tama" namespace every app shares: one choice for all four apps. Each app calls menuLookSetAccent with
// the saved number once at its start.
struct MenuAccentPreset {
  const char *name;
  uint16_t colour;
};
inline constexpr MenuAccentPreset MENU_ACCENTS[] = {
    {"Egg yellow", uiRgb(255, 212, 71)}, {"Pink", uiRgb(255, 143, 200)},  {"Mint", uiRgb(127, 230, 180)}, {"Sky blue", uiRgb(110, 200, 255)},
    {"Lavender", uiRgb(187, 166, 255)},  {"Orange", uiRgb(255, 160, 64)}, {"White", uiRgb(242, 242, 242)}};
inline constexpr int MENU_ACCENT_COUNT = (int)(sizeof MENU_ACCENTS / sizeof MENU_ACCENTS[0]);
inline constexpr const char *MENU_ACCENT_KEY = "mcol";
inline uint8_t menuAccentIndex = 0;
inline uint16_t MENU_ACCENT = MENU_ACCENTS[0].colour;
inline void menuLookSetAccent(int index) {
  menuAccentIndex = (uint8_t)(index >= 0 && index < MENU_ACCENT_COUNT ? index : 0);
  MENU_ACCENT = MENU_ACCENTS[menuAccentIndex].colour;
}
inline const char *menuLookAccentName() {
  return MENU_ACCENTS[menuAccentIndex].name;
}
constexpr uint16_t MENU_ON_ACCENT = 0x0000;             // text on it
constexpr uint16_t MENU_TEXT = uiRgb(255, 255, 255);
constexpr uint16_t MENU_QUIET = uiRgb(172, 172, 172);   // values, help, key hints
constexpr uint16_t MENU_FAINT = uiRgb(116, 116, 116);   // "hold: back"
constexpr uint16_t MENU_DANGER = uiRgb(255, 110, 96);   // a warning, or the selection once it asks "are you sure"
constexpr uint16_t MENU_TRACK = uiRgb(44, 44, 44), MENU_THUMB = uiRgb(140, 140, 140);  // the scroll bar, an empty picture's edge

// Where a row's text stands in a row `h` high.
constexpr int menuLookBaseline(int top, int h) {
  return top + h / 2 + 9;
}

// The first row shown of `count` when `visible` fit: the selection stays in the middle row, so there is always a row to see beyond it.
inline int menuLookScroll(int selected, int visible, int count) {
  const int last = count > visible ? count - visible : 0, first = selected - visible / 2;
  return first < 0 ? 0 : first > last ? last : first;
}

// Cuts `text` to `width` pixels, with "..." when it had to.
inline void menuLookFit(UiFontId font, const char *text, int width, char *out, size_t size) {
  strlcpy(out, text, size);
  if (uiTextWidth(font, out) <= width)
    return;
  for (size_t n = strlen(out); n > 0; n--) {
    out[n - 1] = 0;
    char with[96];
    snprintf(with, sizeof with, "%s...", out);
    if (uiTextWidth(font, with) <= width) {
      strlcpy(out, with, size);
      return;
    }
  }
}

// Whether the screen shown has the C key's words on it: menuLookCKey says so, a new sheet forgets it (menuLookCKeyRedraw).
inline bool menuCKeyOnSheet = false;

inline void menuLookSheet() {
  uiFillRect(MENU_SHEET_X, MENU_SHEET_Y, MENU_SHEET_W, MENU_SHEET_H, MENU_SHEET);
  menuCKeyOnSheet = false;  // a new sheet: no C key words on it until they are drawn
}

inline void menuLookTitle(const char *title) {
  char text[64];
  menuLookFit(UI_FONT_HEAD, title, MENU_RIGHT - MENU_LEFT, text, sizeof text);
  uiText(UI_FONT_HEAD, MENU_LEFT, MENU_TITLE_Y, text, MENU_TEXT);
}

// The selection: a bar in the one colour, or in red when the row asks to be pressed again.
inline void menuLookBar(int top, int h, bool danger = false, int x = MENU_BAR_X, int w = MENU_BAR_W) {
  uiFillRound(x, top, w, h, MENU_BAR_RADIUS, danger ? MENU_DANGER : MENU_ACCENT, 16);
}

// One row of a page or a list: its label on the left edge, its value (or nullptr) on the right one, cut to the room the label leaves.
// `mark`: the value is a state worth seeing ("on stage"), not a setting.
inline void menuLookRow(int top, int h, bool selected, const char *label, const char *value = nullptr, bool danger = false,
                        bool mark = false) {
  if (selected)
    menuLookBar(top, h, danger);
  const int baseline = menuLookBaseline(top, h);
  char cut[96];
  const int valueWidth = value && value[0] ? uiTextWidth(UI_FONT_BODY, value) + 16 : 0;
  int labelRoom = MENU_RIGHT - MENU_LEFT - valueWidth;
  if (labelRoom < (MENU_RIGHT - MENU_LEFT) / 2)  // a long value: the label keeps half, the value is cut
    labelRoom = (MENU_RIGHT - MENU_LEFT) / 2;
  menuLookFit(UI_FONT_BODY, label, labelRoom, cut, sizeof cut);
  uiText(UI_FONT_BODY, MENU_LEFT, baseline, cut, selected ? MENU_ON_ACCENT : MENU_TEXT);
  if (value && value[0]) {
    const int room = MENU_RIGHT - MENU_LEFT - uiTextWidth(UI_FONT_BODY, cut) - 16;
    menuLookFit(UI_FONT_BODY, value, room, cut, sizeof cut);
    uiTextRight(UI_FONT_BODY, MENU_RIGHT, baseline, cut, selected ? MENU_ON_ACCENT : mark ? MENU_ACCENT : MENU_QUIET);
  }
}

// What the selected row is or does, under the rows: one line, or two. `warning`: in red.
inline void menuLookHelp(const char *line, const char *second = nullptr, bool warning = false) {
  const uint16_t colour = warning ? MENU_DANGER : MENU_QUIET;
  if (second && second[0]) {
    uiText(UI_FONT_SMALL, MENU_LEFT, MENU_HELP_Y - MENU_HELP_LINE, line, colour);
    uiText(UI_FONT_SMALL, MENU_LEFT, MENU_HELP_Y, second, colour);
  } else if (line && line[0]) {
    uiText(UI_FONT_SMALL, MENU_LEFT, MENU_HELP_Y, line, colour);
  }
}

// The key hints, the same on every screen: each word over the key that does it (A the left key, B the middle, C the right), "down",
// what B does and "up" on one line, "hold: back" under "up". `choose` nullptr: B does nothing here. `list` false: nothing to move
// through, only the way back.
// While C is held for what holding it does ("hold: back", the tutorial's "hold: skip"): those words in a box that fills from the left for
// as long as the hold takes, "up" gone meanwhile (the owner, 30 November: "shouldn't happen unless C is held"). menuBackHoldFill
// (board_menu.h) says how full; 0: no box, the C key's words as always.
constexpr int MENU_HOLD_BOX_W = 112, MENU_HOLD_BOX_TOP = 398, MENU_HOLD_BOX_H = 32;
constexpr int MENU_HOLD_ROWS_TOP = 380, MENU_HOLD_ROWS_BOTTOM = MENU_SHEET_Y + MENU_SHEET_H;  // with "up" above it
constexpr int MENU_HOLD_COLS_LEFT = MENU_KEY_C_X - 66, MENU_HOLD_COLS_RIGHT = MENU_SHEET_X + MENU_SHEET_W;  // the C key's corner

// What the C key's words on the screen shown are (menuLookCKey keeps them; a new sheet forgets them): its corner can be drawn
// again on its own while the box fills (menuLookCKeyRedraw), whatever the rest of the screen is.
inline const char *menuCKeyTap = nullptr, *menuCKeyHold = nullptr;
inline uint16_t menuCKeyHoldColour = 0;

// The C key's words: `tap` (or nullptr) over it, `hold` under that in `holdColour`. While C is held: `hold` alone, in the filling box.
// The words must outlive the screen (string literals): the box is drawn again with them.
inline void menuLookCKey(const char *tap, const char *hold, uint16_t holdColour) {
  menuCKeyTap = tap;
  menuCKeyHold = hold;
  menuCKeyHoldColour = holdColour;
  menuCKeyOnSheet = true;
  const float fill = menuBackHoldFill;
  if (fill <= 0) {
    if (tap && tap[0])
      uiTextCentered(UI_FONT_SMALL, MENU_KEY_C_X, MENU_HINT_Y, tap, MENU_QUIET);
    uiTextCentered(UI_FONT_SMALL, MENU_KEY_C_X, MENU_HINT_Y + MENU_KEY_LINE, hold, holdColour);
    return;
  }
  const int x = MENU_KEY_C_X - MENU_HOLD_BOX_W / 2, top = MENU_HOLD_BOX_TOP, w = MENU_HOLD_BOX_W;
  const int edge = x + (int)(w * (fill > 1 ? 1 : fill) + 0.5f);  // it fills from the left, as a hold goes on
  uiStrokeRound(x, top, w, MENU_HOLD_BOX_H, MENU_BAR_RADIUS, 2, MENU_ACCENT);
  uiClipCols(x, edge);  // the filled part: the box in the colour, black words
  uiFillRound(x, top, w, MENU_HOLD_BOX_H, MENU_BAR_RADIUS, MENU_ACCENT);
  uiTextCentered(UI_FONT_SMALL, MENU_KEY_C_X, MENU_HINT_Y + MENU_KEY_LINE, hold, MENU_ON_ACCENT);
  uiClipCols(edge, x + w);  // the rest: white words
  uiTextCentered(UI_FONT_SMALL, MENU_KEY_C_X, MENU_HINT_Y + MENU_KEY_LINE, hold, MENU_TEXT);
  uiClipCols(0, UI_W);
}

// Draws the C key's corner of the screen shown again into the canvas being drawn (sheet black, then the words or the box). False
// when the screen shown has no C key words (nothing drawn, nothing to push).
inline bool menuLookCKeyRedraw() {
  if (!menuCKeyOnSheet || !menuCKeyHold)
    return false;
  const int clipTop = uiClipTop(), clipBottom = uiClipBottom();
  uiClipRows(MENU_HOLD_ROWS_TOP, MENU_HOLD_ROWS_BOTTOM);
  uiClipCols(MENU_HOLD_COLS_LEFT, MENU_HOLD_COLS_RIGHT);
  uiFillRect(MENU_HOLD_COLS_LEFT, MENU_HOLD_ROWS_TOP, MENU_HOLD_COLS_RIGHT - MENU_HOLD_COLS_LEFT, MENU_HOLD_ROWS_BOTTOM - MENU_HOLD_ROWS_TOP,
             MENU_SHEET);
  menuLookCKey(menuCKeyTap, menuCKeyHold, menuCKeyHoldColour);
  uiClipCols(0, UI_W);
  uiClipRows(clipTop, clipBottom);
  return true;
}

inline void menuLookHints(const char *choose, bool list = true) {
  if (list)
    uiTextCentered(UI_FONT_SMALL, MENU_KEY_A_X, MENU_HINT_Y, "down", MENU_QUIET);
  if (choose && choose[0])
    uiTextCentered(UI_FONT_SMALL, MENU_KEY_B_X, MENU_HINT_Y, choose, MENU_QUIET);
  menuLookCKey(list ? "up" : nullptr, "hold: back", list ? MENU_FAINT : MENU_QUIET);
}

// The mark of a row that opens (a folder of games): drawn, two pixels thick, its tip at (rightX, centreY).
inline void menuLookChevron(int rightX, int centreY, uint16_t colour) {
  for (int k = 0; k < 6; k++) {
    uiFillRect(rightX - 7 + k, centreY - 6 + k, 2, 1, colour);
    uiFillRect(rightX - 7 + k, centreY + 5 - k, 2, 1, colour);
  }
}

// Where a list is, when it has more rows than fit: at the sheet's right edge, `h` pixels down from `top`.
inline void menuLookScrollBar(int top, int h, int visible, int count, int scroll) {
  if (count <= visible)
    return;
  int thumb = h * visible / count;
  if (thumb < 24)
    thumb = 24;
  uiFillRect(MENU_SCROLL_X, top, MENU_SCROLL_W, h, MENU_TRACK);
  uiFillRect(MENU_SCROLL_X, top + (h - thumb) * scroll / (count - visible), MENU_SCROLL_W, thumb, MENU_THUMB);
}

// A screen with nothing to list: what is missing, then what to do about it (up to three lines).
inline void menuLookEmpty(const char *what, const char *line1, const char *line2 = nullptr, const char *line3 = nullptr) {
  uiText(UI_FONT_BODY, MENU_LEFT, MENU_LOADING_LINE_Y, what, MENU_TEXT);
  const char *const lines[3] = {line1, line2, line3};
  for (int i = 0; i < 3; i++) {
    if (lines[i] && lines[i][0])
      uiText(UI_FONT_SMALL, MENU_LEFT, MENU_LOADING_LINE_Y + 36 + i * 24, lines[i], MENU_QUIET);
  }
}

// While the card is read: what is looked for, a bar (as far along as `seen` of `expected`; with nothing expected yet, a block that
// slides along with `elapsedMs`) and the count so far (or nullptr).
inline void menuLookLoading(const char *line, int seen, int expected, uint32_t elapsedMs, const char *count) {
  constexpr int W = MENU_RIGHT - MENU_LEFT, H = MENU_LOADING_BAR_H;
  uiText(UI_FONT_BODY, MENU_LEFT, MENU_LOADING_LINE_Y, line, MENU_TEXT);
  uiFillRound(MENU_LEFT, MENU_LOADING_BAR_Y, W, H, H / 2, MENU_TRACK, 16);
  if (expected > 0) {
    const int w = W * (seen < expected ? seen : expected) / expected;
    if (w >= H)
      uiFillRound(MENU_LEFT, MENU_LOADING_BAR_Y, w, H, H / 2, MENU_ACCENT, 16);
  } else {
    const int w = W / 4;
    uiFillRound(MENU_LEFT + (int)(elapsedMs / 4) % (W - w), MENU_LOADING_BAR_Y, w, H, H / 2, MENU_ACCENT, 16);
  }
  if (count && count[0])
    uiText(UI_FONT_SMALL, MENU_LEFT, MENU_LOADING_COUNT_Y, count, MENU_QUIET);
}
