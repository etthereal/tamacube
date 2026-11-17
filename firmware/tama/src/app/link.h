// Board-to-board link. Two handhelds exchange IR pulses (the emulated IR port makes 16-byte time-stamped records,
// core/link_esp.c); this module carries those records between two boards over ESP-NOW, or over USB serial to a PC bridge.
//
// How the boards find each other: every board broadcasts a 4-byte beacon {7A 71 channel fixed} every 50 ms; once it
// hears the other board's beacon it adds it as a unicast peer, so ESP-NOW acknowledges and retries every frame.
// Records go out in frames {A7, seq, up to 14 records}, one frame in flight at a time; a frame that was delivered but
// whose acknowledgement got lost is recognised by its sequence number on the receiving side.
//
// The radio is only on while a game is on its Link screen (or has just finished a link): it starts when the game first
// touches the IR code and stops 45 s after the last exchange, which saves battery.
#pragma once
#include <Arduino.h>

void linkRadioTick();  // from the main loop: beacons, peer handling, sending queued frames
void linkRadioStop();  // radio off now
bool linkRadioUp();

// Records waiting to leave or to be read by the game.
bool linkTrafficPending();

// A record that arrived over the USB bridge (serial frame A5 5A + 16 bytes).
void linkAcceptBridgeRecord(const uint8_t *record);

enum LinkMode : uint8_t { LINK_USB_BRIDGE = 1, LINK_ESPNOW = 2 };
void linkSetMode(LinkMode mode);
LinkMode linkMode();

struct LinkCounters {
  uint32_t recordsOut, recordsIn, recordsDropped;
  uint32_t framesOk, framesFailed, framesResent;
  uint32_t queued, lost, beaconsIn, sendErrors;
  int lastSendError;
  uint8_t channel;
  bool up;
};
LinkCounters linkCounters();
