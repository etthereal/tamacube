// Sound: the core's samples (pix_audio(), 48 kHz mono, core.h) come in from the loop task through a ring buffer; a task on core 0
// plays them through the ES8311 codec, both stereo channels the same. The speaker amplifier is switched on only after the codec has
// settled (boardAudioBegin) and off before every restart and power off (boardAudioOff), as in the other two apps.
// The toy's sound comes at 48 kHz of the toy's time, which runs slower than real time in busy scenes (start-up) and catches up after.
// As in the Smart app (firmware/smart/src/app/sound.cpp, the same method): the lost time is taken out of the pauses between sounds, a
// sound plays at its true length from the buffer, and only a sound that outruns the buffer is stretched (overlapping windows, which keep
// its pitch); running dry fades out instead of clicking.
#pragma once
#include <Arduino.h>

bool soundBegin();                           // false when the codec does not come up (the app then runs silent)
void soundPush(const int16_t *mono, int n);  // from the loop task
const char *soundVolumeName();               // Off, Low, Medium or High; kept across restarts (NVS "pxvol")
void soundNextVolume();                      // the next level, saved, with a short beep at it
// Why samples may run short, as the loop task sees it: none come (the toy is off, the menu is open), the toy runs slower than real
// time (fewer come than play: a sound longer than the buffer then runs dry, as expected), or the toy keeps real time (then a sound
// running dry is a fault of the sound path, not of the speed).
enum SoundSupply { SOUND_SUPPLY_NONE, SOUND_SUPPLY_SLOW, SOUND_SUPPLY_FULL };
void soundSetSupply(SoundSupply supply);
// Times a sound ran out of samples while playing (each a fade-out to silence), counted by the supply at that moment.
uint32_t soundUnderruns(SoundSupply supply);
uint32_t soundDropped();                     // samples that did not fit in the ring (the toy ran ahead of the codec)
// Windows of sound played while the toy's samples were late (a heavy frame; sound.cpp LATE_MS), in all.
uint32_t soundLateWindows();
// The least there was left to play (samples at 48 kHz) while a sound played, since the last call; -1: no sound played.
int soundTakeLeastFill();
