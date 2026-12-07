// The Tamacube logo for the loading screen (board_loading.h): on black, as wide as the menus' text. The picture is board_logo.cpp,
// made by tools/ui_logo.py from docs/logo.png.
#pragma once
#include <Arduino.h>

constexpr int BOARD_LOGO_W = 336, BOARD_LOGO_H = 76;
extern const uint16_t BOARD_LOGO[BOARD_LOGO_W * BOARD_LOGO_H];
