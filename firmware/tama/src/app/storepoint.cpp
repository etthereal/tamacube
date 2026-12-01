#include "storepoint.h"

#include <TamaBoard.h>

#include "app.h"
#include "display.h"
#include "game.h"

// What a store point is to the game (read in tamaemu's notes and its pn512.c, which is this app's core/pn512.c unchanged, and then
// measured on the PC build of this core, 23 November, 4U and 4U+ alike): the toy never talks to the point. The point's field wakes its
// NFC reader, about 4 s later it shows TOUCH!, and once the field has been there for 9 s an event plays (a visitor, a bug in the room,
// ...) and the toy goes home. Two things go wrong with a field that is simply there while a key is held:
//  - taken away before those 9 s (8 s tried) the toy stays on TOUCH! for good: five minutes on the PC, and C does not leave it. Only
//    a point held to it again gets it out;
//  - still there about 23 s after it came, a second visit starts, and that one is then cut off the same way.
// So one touch is one whole visit, and the board keeps the time: a finger on the lit screen for FINGER_DOWN_MS puts a point in the
// field for VISIT_SECONDS of the toy's time (inside the 9 to 23 s that give exactly one event), and the core takes it away again
// (nfc_probe_until, the same backstop the bingo and gashapon cards' own touch has; core/inc/cpu.h). The finger has to leave the
// screen before the next visit can start. The cards still touch by themselves when they are opened, as before.
//
// The touch chip is otherwise asleep in this app (app.h TOUCH_FEATURE, petting.cpp): for the 4U games it is awake while the game's
// screen is lit and asleep with it, so a dark toy in a pocket is not touched and the chip does not scan all night.
// Settings > "Disable touch screen" (the owner, 28 November; the game's own setting, gameSettings.touchOff): the chip stays asleep and a
// finger does nothing, so no store point can be touched until it is switched back.
constexpr uint32_t POLL_MS = 30, FINGER_DOWN_MS = 300, CHIP_WAKE_MS = 150;
constexpr double VISIT_SECONDS = 14.0;

void storePointPoll() {
  if (!gameIs4U() || !touchAvailable())
    return;
  static bool chipAwake = false, fingerDown = false, visited = false;
  static uint32_t chipReadyAt = 0, lastPoll = 0, downSince = 0;
  const uint32_t ms = millis();
  if (!panelOn() || gameSettings.touchOff) {
    if (chipAwake) {
      touchSleep();
      chipAwake = false;
    }
    fingerDown = visited = false;
    return;
  }
  if (!chipAwake) {
    touchWake();  // a reset pulse: it answers CHIP_WAKE_MS later
    chipAwake = true;
    chipReadyAt = ms + CHIP_WAKE_MS;
    return;
  }
  if ((int32_t)(ms - chipReadyAt) < 0 || ms - lastPoll < POLL_MS)
    return;
  lastPoll = ms;
  int x, y;
  if (!touchRead(&x, &y)) {
    fingerDown = visited = false;
    return;
  }
  if (!fingerDown) {
    fingerDown = true;
    downSince = ms;
    return;
  }
  if (visited || ms - downSince < FINGER_DOWN_MS || E->nfc_probe_at)  // (a point is there already: a card's own touch, or the last visit)
    return;
  visited = true;
  pn512_probe_set(E, 1);
  E->nfc_probe_until = E->cycles + (uint64_t)((E->cmu.mclk_hz > 0 ? E->cmu.mclk_hz : E->dev.osc3_hz) * VISIT_SECONDS);
  Serial.printf("[nfc] finger on the screen: a store point is held to the toy for %.0f s of its time", VISIT_SECONDS);
  Serial.println();
}
