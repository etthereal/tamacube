// What draws power while the board rests (16 November). The power chip (AXP2101) measures the cell's voltage but no current, so the
// only way to see a part's share is the step in the cell's voltage when that part is switched: a few millivolts for tens of
// milliamps (the cell's own resistance, 0.1 to 0.3 ohm). Each test switches one thing on and off eleven times and compares the
// averages; a slow drift of the cell cancels between neighbours.
//   surveyJob(SURVEY_DUMP)    the settings of the chips nothing here configures, and the power chip's own (serial i)
//   surveyJob(SURVEY_CHARGE)  on USB power: the charger off and on. The charge current is known (the power chip's setting), so this
//                             step gives the cell's resistance: millivolts into milliamps for the survey (serial r)
//   surveyJob(SURVEY_RUN)     the toy off (serial Y): the charger off, then it waits for the USB cable to be pulled. The step in the
//                             cell's voltage at that moment is the board's whole draw at rest (the cell carried nothing before);
//                             then the tests, each part's share, and a line on the panel saying the cable can go back in.
//                             It never sleeps with USB power present (that stops the USB port until a restart: the first run,
//                             16 November). Key A or C stops it.
// All of it runs in the renderer task, the only one that talks to the chips on the I2C bus and to the panel; the caller waits.
#pragma once
#include <Arduino.h>

//   surveyJob(SURVEY_USB)     on USB power, nobody needed (serial u): the same kind of test with the USB supply's voltage as the
//                             gauge. Coarser, but enough to see whether a change to how the card is left moves the board's draw.
constexpr int SURVEY_DUMP = 1, SURVEY_CHARGE = 2, SURVEY_RUN = 3, SURVEY_USB = 4;

void surveyJob(int job);  // renderer task only (screenRunJob)
void surveyRefused();     // renderer task: the survey was asked for with the toy on
void surveySave();        // main task, the toy off: the last results onto the card (/pix_power.txt)
void surveyPrint();       // serial y: the last results, or the card's file after a restart
bool surveyCardWasOut();  // main task, after a survey: true once if the owner took the card out for it (the card must be restarted)
void surveyChargerOn();   // at start, before the renderer task: the charger on again if a survey was cut short
