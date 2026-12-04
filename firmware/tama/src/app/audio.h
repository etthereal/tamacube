// Sound. The handheld's piezo is a square wave whose pitch and pulse width the game sets with a timer; the emulator logs those
// changes as time-stamped tone events. A task on core 0 turns them into a 48 kHz stream, run through a high-pass that
// imitates a piezo disc (it barely moves air below ~1 kHz), and plays it through the ES8311 codec.
#pragma once
#include <Arduino.h>

// Starts the codec and the audio task. False when the codec does not come up (the game then runs silent).
bool audioBegin();

// Stops a tone that is still sounding (the game was paused in the middle of a note).
void audioSilence();

// Is a sound playing or about to play? Keeps the CPU from sleeping.
bool audioBusy();

// How long (ms) since a sound last played or was due. A card write stops the game for 100-200 ms, and in the middle of a call that
// stretches a note (P1's call, 28 November): the saves that can wait, wait for a quiet spell.
uint32_t audioQuietMs();
constexpr uint32_t CARD_WRITE_QUIET_MS = 1500;            // quiet for this long first
constexpr uint32_t CARD_WRITE_GIVE_UP_MS = 120000;  // a sound that never stops: saved anyway after this long

// The clock the tone events are timed against, when it isn't the emulated time. Set before audioBegin().
void audioSetClock(double (*clock)());

// A key was just pressed: the next tone is its click beep.
void audioKeyPressed();

// Volume (menu Settings): Off, Low, Medium or High, the Smart and Pix apps' steps; one setting for the board.
const char *audioVolumeName();
void audioNextVolume();  // the next step, saved, with a short beep at the new loudness

// ---- extra jingles played by the app itself (the petting scene) -------------------------------------------------------
struct JingleNote {
  float hz;  // 0 = silence
  int ms;
};
// Plays the notes through the same piezo filter, replacing whatever the game is playing. Unless `force`, a jingle that
// is already playing is not cut off.
void audioPlayJingle(const JingleNote *notes, int count, bool force);

// ---- diagnostics ------------------------------------------------------------------------------------------------------
extern volatile bool audioToneLogging;  // print every tone event the audio task applies

struct AudioStats {
  volatile uint32_t resyncBehind, resyncAhead;                   // times the sound clock had to jump
  volatile uint32_t holdSamples, holdRun, holdMax, noteStretch;  // samples held back because the emulator was behind
  volatile uint32_t heldOn, onSamples;                           // tone samples held / played
  volatile uint32_t blocks, gapMax, gapLate, gapBad;             // time between I2S blocks (16 ms when healthy)
  volatile uint32_t waits, waitSamples, waitMax, reserveSamples;  // the 4U: sounds that waited for the game; samples played out of the 40 ms in hand
};
extern AudioStats audioStats;

// The 4U's "a sound waits for the game" off / on (serial '>'), to compare by ear.
void audioToggleSoundWaits();

// A short log of tone events and key presses, oldest first (serial 'P').
void eventLogTone(bool on, bool skipped, float hz, float duty);
void eventLogKeys(uint8_t mask);
void eventLogPrint();
