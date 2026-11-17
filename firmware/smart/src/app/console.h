// The serial console (USB, 115200 baud). Commands are lines starting with a letter:
//   YFORMAT give a card the board can't read a file system (anything on it is erased)
//   S status   L screenshot   F/path,bytes + raw bytes: store a file on the card (tools/sdput.py)
//   I<mask>,<ms> what the game sees   K<keys>,<ms> hold board keys (A 1, B 2, C 4)   T<x>,<y>,<ms> touch the panel
//   W<x0>,<y0>,<x1>,<y1>,<ms> move a finger across the panel
//   D<frame ms>,<1 = skip unchanged frames> screen pace   A<samples> record the sound: "[pcm] samples N ms M speed S#" + raw samples
//   M mute / unmute   E benchmark   P profile   X switch to the Tamagotchi app
//   V the TamaSma Card slot and the cards in /dlc_smart   V/name put that card in   V- take it out
#pragma once

// Reads one line and runs it; call while Serial.available(). Without a ROM only P, X and F work.
void consoleHandleLine(bool romReady);
bool consoleBusy();       // a file is coming in: the loop is not stuck, only busy
void consolePrintPower();  // battery now, why the power chip last switched on and off, and the last record of the run before this one
void consoleTracePoll();    // 'q': ten lines a second for 30 s of what the game is doing (steps, instructions, where it is)
