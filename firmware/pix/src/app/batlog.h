// The battery log: what the cell does over days, so that a change meant to save power can be judged by what it saves.
// The power chip gives the cell's charge in per cent and its voltage, not the current drawn, so the drain is read from how fast the
// per cent falls, against what the board was doing meanwhile. Every 5 minutes one line: the board's time, the cell, where the power
// comes from, and for the 5 minutes just past how long the toy was switched on, how long the chip was in light sleep and how long at
// its slow clock, with the panel's brightness. The lines wait in memory and go to /pix_battery.csv on the card only while the toy is
// switched off (a card write while it runs would hold up its frames). Serial L prints the file.
#pragma once
#include <Arduino.h>

void batlogBegin();  // a line saying that the board started, and why
// Every pass of loop(). asleepUs and slowUs are the running totals of time in light sleep and at the slow clock.
void batlogPoll(bool toyOn, uint64_t asleepUs, uint64_t slowUs);
void batlogPrint();  // serial L
void batlogSet(bool on);  // serial L1 / L0: the log on / off (off by default; kept in NVS)
