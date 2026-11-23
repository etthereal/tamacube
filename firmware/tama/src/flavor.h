/* One source tree, two programs for the Waveshare board (tools/build.py builds both from this sketch):
 *
 *   the Tamagotchi app (app0, "tama")              every handheld except the Meets / On
 *   the Meets / On app (app3, "meets", built with -DTAMA_APP_MEETS)   the Meets core and its Bluetooth module
 *
 * Why two (2026-11-21): internal RAM. Each core keeps its interpreter in internal instruction RAM (the Epson core 82 KB, the Meets core
 * 28 KB) whichever game runs, and with a game loaded the one program had 39 KB of internal RAM left: the Bluetooth controller the On's
 * module needs asks for one block of 30.7 KB and about as much again (the board crashed twice on it). So the Meets / On app keeps the
 * Epson core's code in flash (it never runs there: core/emu.h) and has the Bluetooth; the Tamagotchi app has no Meets core and no
 * Bluetooth code at all. A game picked in one app that the other one plays restarts into that app (lifecycleHandOver), as the Smart
 * and Pix rows of the game list do.
 *
 * The breadboard test unit (TAMA_BOARD_DEVKIT) keeps one program with every core and no Bluetooth, as before.
 * The PC tests build the Meets core without any of these flags.
 */
#ifndef TAMA_FLAVOR_H
#define TAMA_FLAVOR_H

#if !defined(ARDUINO) || defined(TAMA_APP_MEETS) || defined(TAMA_BOARD_DEVKIT)
#define TAMA_HAS_MEETS 1                 /* the Meets core is in this build */
#else
#define TAMA_HAS_MEETS 0
#endif

#if defined(ARDUINO) && defined(TAMA_APP_MEETS)
#define TAMA_HAS_MEETS_BLUETOOTH 1       /* ... and its Bluetooth module is real (app/meets_ble.cpp) */
#else
#define TAMA_HAS_MEETS_BLUETOOTH 0
#endif

#endif
