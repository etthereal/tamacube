// TamaBoard: everything both apps need to talk to the Waveshare ESP32-S3-Touch-AMOLED-2.16 itself
// (as opposed to emulating anything): pins, the AXP2101 power chip, the three keys and the audio codec.
#pragma once
#include <Arduino.h>
#include <ESP_I2S.h>

#include "board_games.h"
#include "board_loading.h"
#include "board_menu.h"
#include "board_pins.h"
#include "board_rtc.h"
#include "board_touch.h"

// ---- boot --------------------------------------------------------------------------------------------------
// Starts the I2C bus, switches the AXP2101's battery ADC and power-key interrupts on and sets up the key pins.
void boardBegin();

// Keys A and C as plain inputs with no pin interrupt: call after every light sleep that armed them as wake-up pins
// (gpio_wakeup_enable), following gpio_wakeup_disable. True when a setting had been left. boardBegin() does it at every start.
bool boardKeysNoInterrupt();
// Each key pin's interrupt type (0 none, 4 low level) and interrupt enable bits (0 off), for a status line.
void boardKeyPinState(int *typeA, int *enableA, int *typeC, int *enableC);

// ---- first-run setup and screen orientation ------------------------------------------------------------------------------
// The owner chooses the screen direction once (the panel can be mounted either way up in a case) and calibrates the touch screen.
// Both are stored in NVS (namespace "tama"). A board that already has a touch calibration counts as set up.
bool boardNeedsFirstRunSetup();
void boardMarkSetupDone();
bool boardRotationFlipped();  // false = the default direction
void boardSaveRotation(bool flipped);
uint8_t boardMadctl();  // the CO5300 memory-access-control byte for the chosen direction

// ---- AXP2101 power chip -------------------------------------------------------------------------------------
uint8_t pmuRead(uint8_t reg);
void pmuWrite(uint8_t reg, uint8_t value);

struct BatteryStatus {
  bool present;    // a cell is fitted
  bool charging;   // charge state "charging"
  bool vbus;       // USB power is good
  int8_t percent;  // fuel gauge, -1 when no cell is fitted
  uint16_t millivolts;
};
BatteryStatus pmuReadBattery();
// Why the power chip last switched on and off (its status registers 0x20 and 0x21).
void pmuReadPowerReasons(uint8_t *on, uint8_t *off);

// Software power-off: the PMU cuts all power (the PWR key switches the board on again). On USB the chip may stay powered.
void pmuSoftOff();

// ---- keys -----------------------------------------------------------------------------------------------------
struct RawKeys {
  bool a, b, c;  // as printed on the board: A = BOOT, B = PWR, C = user key
};
// Reads the three keys. B comes from the power chip's interrupt flags, which are polled at most every 20 ms.
RawKeys boardReadKeys();

// ---- audio codec ------------------------------------------------------------------------------------------------
// Starts I2S at `rate` Hz (16-bit stereo), configures the ES8311 for playback, then enables the speaker amplifier (last: the
// codec settling while the amplifier is on is heard as a pop).
// Returns false (and prints why) when the I2S driver or the codec does not come up.
bool boardAudioBegin(I2SClass &i2s, uint32_t rate, uint8_t volume, const char *tag);
// Switches the speaker amplifier off, before a restart or power off (the codec stopping while it is on pops).
void boardAudioOff();
// While nothing will be played for a long time (the game is switched off): the amplifier off and the codec powered down, and back.
// The resume sets the codec up again from its reset, as at start, with the volume last set; the caller switches the amplifier on
// (digitalWrite(PA, HIGH)) once the codec has settled, about 30 ms later. Both return false when a write to the codec failed.
bool boardAudioStandby();
bool boardAudioResume();
// The codec's registers 0 .. count-1 as they read now (to compare before a standby with after its resume); returns how many were read.
int boardAudioReadRegisters(uint8_t *out, int count);
// Sets the codec's volume (0..100) while playing; returns what it reads back as, -1 without a codec.
int boardAudioSetVolume(uint8_t volume);
// Powers the ES7210 microphone ADC down: nothing in this project listens.
void boardMicOff();
