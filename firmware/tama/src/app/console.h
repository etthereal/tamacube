// The serial console (USB, 115200 baud): single-letter commands for testing and diagnostics, file upload to the card, and
// the frame channel to a PC link bridge. Type `h` for the list. tools/console.py is a terminal that understands the screenshot
// replies.
#pragma once
#include <Arduino.h>

// Handles every byte waiting on the serial port.
void consolePoll();

// While the board waits for a ROM on the card only the file upload and the ROM list work.
void consolePollWhileWaitingForRom();
bool consoleUsedLately();
bool consoleServeFromMenu(int key);  // a menu passes on a byte it does not use: true if it was one of the web app's commands  // the PC sent something in the last ten seconds

// When the last byte arrived (the power saver stays awake for a few seconds after).
uint32_t consoleLastInputMs();

// Boot timing marks, printed with the first statistics line.
void consoleBootMark(const char *what);
void consolePrintBootLog();
