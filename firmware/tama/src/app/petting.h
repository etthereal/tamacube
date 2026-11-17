// Touch petting for Plus Color. The Plus Color ROM has no touch support, so this is an overlay on top of the game:
//
//  * Rubbing the Tamagotchi left and right in the room makes hearts float up from the finger.
//  * Tapping or holding a finger on the room pauses the game, snaps the Tamagotchi to the middle with the game's red "!"
//    mark, and it comes up to the glass (the game's own 48x48 approach frame, then its 80x64 close-up). The close-up plays
//    its two faces once and rests; then stroking left and right switches the faces while hearts follow the finger.
//    After twenty strokes the win fanfare plays and the Tamagotchi goes back to the room.
//
// All pictures are the game's own: the pet's entry in the game's picture list is edited step by step and the game's
// renderer repaints it, so the art, palettes and animation frames are exactly what the game would draw.
#pragma once
#include <Arduino.h>

// Decides whether the touch chip stays awake (only Plus Color uses it). Call once the game is loaded.
void pettingBegin();

// From the main loop: reads the touch chip and runs the rub / tap / long-press detection.
void pettingPoll();

// True when the overlay has hearts on the panel, or just lost the last one: the picture must be redrawn in full.
bool pettingNeedsFullRedraw();

// ---- serial test hooks ------------------------------------------------------------------------------------------------
void pettingTestTap();             // ':'  a pretend tap
void pettingTestLongPress();       // '|'  a pretend long press
void pettingTestRub(uint32_t ms);  // ';'  a synthetic left-right rub
void pettingCapturePanel();        // '$'  the picture area of the panel as drawn now, 384x384 RGB565
void pettingDumpObjects();         // 'O'  the picture objects the game is drawing
// Draws the hearts onto a 128x128 handheld-sized image (the 'L' screen capture).
void pettingPaintOnCapture(uint16_t *image, int width, int height);
