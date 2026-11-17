// The board's clock for the games: the time entry screen (first-run setup and the menu), the text for the menu, and the per-game
// "Manually select time" switch. The RTC driver itself is in the TamaBoard library (board_rtc.h).
#pragma once
#include <TamaBoard.h>

// True when this game should take the board time: the owner has not switched it off for this game and the RTC holds a valid time.
bool boardTimeFollowed();
// "13:52  14 Nov", or "Not set".
void boardTimeText(char *out, size_t size);
// The entry screen on the panel. Returns true when a time was saved; with allowSkip, holding B skips it (returns false).
bool timeSetRun(uint16_t *canvas, bool allowSkip);
// Boot: when the clock has never been set (or lost its power), asks for it once.
void boardTimeBootPrompt();
// The clock or the follow switch changed: every game applies the board time again at its next pass (taken once).
void boardTimeResyncRequest();
bool boardTimeResyncTake();
