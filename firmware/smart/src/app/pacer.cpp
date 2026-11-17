#include "pacer.h"

#include "../core/smart_if.h"

constexpr double CHIP_MHZ = 240.0;  // the chip's clock: cycles per microsecond (CHIP_HZ in smart.ino)
constexpr uint64_t CYCLES_PER_MS = 240000;
constexpr uint64_t SLICE_CYCLES = CYCLES_PER_MS * 10;  // 10 ms of emulated time per run
constexpr uint32_t ADJUST_INTERVAL_MS = 500;
constexpr uint64_t SLOW_DOWN_LAG = CYCLES_PER_MS * 40;  // more than 40 ms behind: slow the clock down
constexpr uint64_t SPEED_UP_LAG = CYCLES_PER_MS * 16;   // less than 16 ms behind (a run is 10 ms): speed it up
constexpr double SLOW_DOWN_STEP = 0.985, SPEED_UP_STEP = 1.03, MIN_SPEED = 0.4, MAX_SPEED = 1.0;
constexpr uint64_t LET_TIME_SLIP_LAG = CYCLES_PER_MS * 500;  // more than 0.5 s behind: let time slip rather than race

static double speed = 1.0;

double pacerSpeedFactor() {
  return speed;
}

void pacerStep(bool menuOpen) {
  static double wallCycles = 0;
  static uint64_t lastUs = 0;
  static uint32_t lastAdjustMs = 0;
  const uint64_t nowUs = esp_timer_get_time();
  const uint64_t cycles = sm_cycles();
  if (menuOpen || !lastUs) {
    lastUs = nowUs;
    wallCycles = (double)cycles;
  }
  wallCycles += (double)(nowUs - lastUs) * CHIP_MHZ * speed;
  lastUs = nowUs;
  const uint64_t wall = (uint64_t)wallCycles;

  const uint32_t ms = millis();
  if (sm_halted()) {  // the chip is stopped: its clock just catches up, however long the board napped
    speed = MAX_SPEED;
    if (cycles < wall)
      sm_run(wall);
    else
      delay(1);
    return;
  }
  if (ms - lastAdjustMs > ADJUST_INTERVAL_MS) {
    lastAdjustMs = ms;
    const uint64_t lag = wall > cycles ? wall - cycles : 0;
    double next = speed;
    if (lag > SLOW_DOWN_LAG)
      next = speed * SLOW_DOWN_STEP;
    else if (lag < SPEED_UP_LAG)
      next = speed * SPEED_UP_STEP;
    speed = constrain(next, MIN_SPEED, MAX_SPEED);
  }
  if (menuOpen) {
    delay(10);
  } else if (cycles < wall) {
    if (wall - cycles > LET_TIME_SLIP_LAG)
      wallCycles = (double)cycles;
    sm_run(cycles + SLICE_CYCLES);
  } else {
    delay(1);  // ahead of real time (idle skipping makes this common): rest
  }
}
