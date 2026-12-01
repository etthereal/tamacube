// The board's real-time clock (PCF85063A on the shared I2C bus, address 0x51). The owner enters the time once (first-run setup or the
// menu); the chip keeps it from then on (it runs from the battery connector's supply). All times are "local as entered": no time zone.
#pragma once
#include <Arduino.h>

struct BoardTime {
  uint16_t year;  // 2000 .. 2099
  uint8_t month, day, hour, minute, second;
};

// Does the chip answer? (Always false on the breadboard test unit.)
bool boardRtcPresent();
// Was the time ever set, and has the chip kept it since (its oscillator-stop flag is clear)?
bool boardRtcValid();
// Reads / sets the time. A write also marks the clock as set.
bool boardRtcRead(BoardTime *t);
bool boardRtcWrite(const BoardTime &t);
// Seconds since 1970-01-01 00:00:00 of the time as entered; 0 when the clock is not valid.
uint32_t boardTimeEpoch();
// Sets the program's own clock (time(), and so the "date modified" of the files the board writes on the card) to the board time. Called at
// start-up and whenever the time is set. Without it every file the board wrote was dated 1 January 1980 (the owner, 27 November).
void boardSetSystemClock();
// The same as a date: seconds <-> fields (no RTC access).
uint32_t boardTimeToEpoch(const BoardTime &t);
void boardTimeFromEpoch(uint32_t epoch, BoardTime *t);
bool boardTimeFieldsOk(const BoardTime &t);
int boardTimeDaysInMonth(int year, int month);
// Debug: the chip's registers 0x00..0x0F.
void boardRtcDump();
