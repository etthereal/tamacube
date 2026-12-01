// Battery icon and percentage in the top-right of the black frame above the game, drawn while the handheld's screen is on.
#pragma once
#include <Arduino.h>

// Called from the main loop: reads the power chip every 10 s and redraws only when something changed or when
// something else painted over the strip. Hides the meter while the handheld's screen is off.
void batteryMeterTick();

// The meter as last read, painted now: for display.cpp, which paints the whole screen out of sight when it comes on and then shows it
// at once. Nothing is read here (it runs on the panel task).
void batteryMeterPaint();

// The strip was painted over (a menu closed, the frame was redrawn): draw it again at the next tick.
void batteryMeterInvalidate();

// Testing: show a pretend battery for 10 minutes: 0..100 discharging at that percentage, 101..201 charging at n-101.
void batteryMeterPretend(int value);
void batteryMeterPrintStatus();
