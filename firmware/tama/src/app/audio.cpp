#include "audio.h"

#include <ESP_I2S.h>
#include <TamaBoard.h>

#include "app.h"
#include "display.h"
#include "game.h"

constexpr uint32_t AUDIO_RATE = 48000;
constexpr float PIEZO_HIGH_PASS_HZ =
    1500.0f;  // a piezo disc barely moves air below ~1 kHz: this low-cut makes low notes thin
constexpr float PIEZO_GAIN = 2.25f;
constexpr float AMPLITUDE = 4200;  // a plain 50% square wave, like tamaemu (which uses 4500 of 32767 at full volume)
// Volume: the Smart and Pix apps' steps (each about 10 dB, about half as loud). Medium is how loud this app always was. "Off" silences
// the samples and leaves the codec running, so turning it back on is instant.
constexpr int VOLUME_LEVELS = 4, VOLUME_DEFAULT = 2;
constexpr const char *VOLUME_NAMES[VOLUME_LEVELS] = {"Off", "Low", "Medium", "High"};
constexpr uint8_t CODEC_VOLUMES[VOLUME_LEVELS] = {52, 52, 60, 68};
constexpr const char *VOLUME_KEY = "vol";
static int volumeLevel = VOLUME_DEFAULT;
static volatile bool volumeOff = false;
constexpr int BLOCK_SAMPLES = 256;  // samples per I2S write: 5.3 ms
constexpr float MIN_AUDIBLE_HZ = 20.0f, MAX_AUDIBLE_HZ = 20000.0f;
constexpr float PI_F = 3.14159265f;

// Tone events closer together than this are the game reprogramming its timer register by register: a piezo smooths
// them out, so a state that is replaced within 1 ms is skipped.
constexpr double GLITCH_SECONDS = 0.001;

// When the emulator falls behind the output (a long redraw, a card write), the audio holds the current note. Held for longer than
// this it is a drone, not a note: it goes quiet until the emulator catches up and the next event arrives.
constexpr uint32_t HOLD_MUTE_SAMPLES = AUDIO_RATE / 16;  // 62 ms

// After a hold the output is behind its target by however long it held, and at 1:1 it never got that back until the gap passed the
// resync slack: Epson games played 151 ms (median) behind the emulator on 18 November where 40 ms is meant. Behind by more than
// CATCH_UP_FROM, the output clock now runs fast (up to CATCH_UP_MAX) until it is back: the notes come a little closer together
// for a second, their pitch is unchanged.
constexpr double CATCH_UP_FROM = 0.005, CATCH_UP_GAIN = 0.8, CATCH_UP_MAX = 0.08;

// The 4U: a sound waits for the game instead of being stretched (4 December). After a key press that redraws the screen the device
// needs a moment longer than the toy did: the game is behind real time for about a tenth of a second and then catches up. The output
// held whatever was sounding for as long as the game was behind at all (the 40 ms it keeps behind the game were never drawn on), so
// the chime that goes with the press came out stretched (the door list). On the 4U, with its screen on:
//  - the output draws on those 40 ms: it keeps real time's pace and holds only when it has come within FOLLOW_KEEP of the game;
//  - a sound that starts after a silence while the game is behind waits, silent, until the game is catching up again or enough
//    of it is there, and then plays in one piece, that much later;
//  - in a silence the output goes straight back to its place 40 ms behind real time.
// (The other half is in emulation.cpp, keyLead: after a key press the game may run ahead of real time for a moment.)
constexpr double FOLLOW_KEEP = 0.004;
constexpr uint32_t NEW_SOUND_QUIET = AUDIO_RATE * 7 / 100;        // no tone for 70 ms: what comes next is a new sound, not a tune's next note
constexpr double GAME_BEHIND = 0.015, GAME_RECOVERING = 0.015;  // behind real time by more than this / back by this much from its worst
constexpr double WAIT_ENOUGH = 0.10;                            // this much of the game ahead of the output: no need to wait longer
constexpr int WAIT_MAX_BLOCKS = 36;                             // 192 ms
static volatile bool soundWaitsForGame = true;                  // serial '>' switches it off and on, to compare by ear

static I2SClass i2s;
static bool codecOk = false;

AudioStats audioStats;
volatile bool audioToneLogging = false;

// ---- what the game is playing right now ---------------------------------------------------------------------------------
static double clockSeconds = 0;  // emulated time the output has reached (follows the emulator a little behind)
static unsigned nextEvent = 0;   // next tone event to apply
static bool toneOn = false;
static float toneHz = 0, toneDuty = 0.5f, tonePhase = 0;
static volatile bool keyBeepExpected = false;
static double (*externalClock)() = nullptr;

// ---- the app's own jingle (replaces the game's sound while it plays) ------------------------------------------------------
static const JingleNote *jingleNotes = nullptr;
static int jingleLength = 0;
static int jingleStep = -1;  // -1 = not playing
static int jingleSample = 0;
static float jinglePhase = 0;
static volatile bool jingleRequested = false;

void audioPlayJingle(const JingleNote *notes, int count, bool force) {
  if (jingleStep >= 0 && !force)
    return;  // one at a time: a trill is not cut off by the next one
  jingleStep = -1;
  jingleNotes = notes;
  jingleLength = count;
  jingleRequested = true;
}

const char *audioVolumeName() {
  return VOLUME_NAMES[volumeLevel];
}

void audioNextVolume() {
  volumeLevel = (volumeLevel + 1) % VOLUME_LEVELS;
  volumeOff = volumeLevel == 0;
  const int codecNow = codecOk ? boardAudioSetVolume(CODEC_VOLUMES[volumeLevel]) : -1;
  prefs.putUChar(VOLUME_KEY, (uint8_t)volumeLevel);
  static const JingleNote beep[] = {{2048.0f, 90}};  // how loud it is now
  audioPlayJingle(beep, 1, true);
  Serial.printf("[audio] volume %s (codec %d)\n", VOLUME_NAMES[volumeLevel], codecNow);
}

void audioSetClock(double (*clock)()) {
  externalClock = clock;
}

void audioSilence() {
  toneOn = false;
}
void audioKeyPressed() {
  keyBeepExpected = true;
}
bool audioBusy() {
  return toneOn || nextEvent != E->tone_ev_w || jingleStep >= 0 || keyBeepExpected;
}
static volatile uint32_t lastSoundMs = 0;  // the audio task notes it every block
uint32_t audioQuietMs() {
  return millis() - lastSoundMs;
}

// ---- event log for diagnostics ------------------------------------------------------------------------------------------------

struct LogEntry {
  uint32_t ms;
  uint8_t kind;  // 0 tone, 1 keys
  uint8_t on, skipped;
  float hz, duty;
  uint8_t keys;
};
constexpr int LOG_SIZE = 160;
static LogEntry eventLog[LOG_SIZE];
static volatile uint32_t eventCount = 0;

static void logAdd(uint8_t kind, uint8_t on, uint8_t skipped, float hz, float duty, uint8_t keys) {
  LogEntry &l = eventLog[eventCount % LOG_SIZE];
  l = {millis(), kind, on, skipped, hz, duty, keys};
  eventCount = eventCount + 1;
}

void eventLogTone(bool on, bool skipped, float hz, float duty) {
  logAdd(0, on, skipped, hz, duty, 0);
}
void eventLogKeys(uint8_t mask) {
  logAdd(1, 0, 0, 0, 0, mask);
}

void eventLogPrint() {
  const uint32_t n = eventCount, start = n > LOG_SIZE ? n - LOG_SIZE : 0;
  Serial.println("--- event log (oldest first) ---");
  for (uint32_t i = start; i < n; i++) {
    const LogEntry &l = eventLog[i % LOG_SIZE];
    delay(6);
    if (l.kind == 1) {
      Serial.printf("%u BUTTON mask=%u\n", (unsigned)l.ms, l.keys);
    } else {
      Serial.printf("%u %s%s%.1f Hz duty=%.2f\n", (unsigned)l.ms, l.skipped ? "tone(skipped) " : "tone ",
                    l.on ? "ON  " : "off ", l.hz, l.duty);
    }
  }
  Serial.println("--- end ---");
}

// ---- the audio task -------------------------------------------------------------------------------------------------------------

// Moves the output clock towards (emulated time - margin). With the handheld's screen on the sound follows 40 ms
// behind the emulator (key clicks must feel instant). With the screen off nobody watches for sync and the emulated clock
// runs lumpy, so it follows 400 ms behind and alarms play evenly instead of stuttering.
static bool quickFollow = false;  // following at the short distance (the handheld's screen is on)
static double syncClock(double *target) {
  const double now = externalClock ? externalClock() : E->emu_secs;
  // The short follow-distance (screen on) is taken up only while no sound is pending: the screen lighting for an attention call
  // would otherwise jump the output clock forward over the first notes of the call (each jump cuts the note it lands on short).
  bool tookUpQuick = false;
  if (!panelOn()) {
    quickFollow = false;
  } else if (!toneOn && nextEvent == E->tone_ev_w) {
    tookUpQuick = !quickFollow;
    quickFollow = true;
  }
  const bool screenOn = quickFollow;
  const double margin = screenOn ? 0.04 : 0.40, slack = screenOn ? 0.25 : 0.60;
  *target = now > margin ? now - margin : 0;
  // Taking up the short distance: nothing is playing or waiting, so the output clock goes straight there. Caught up by running fast
  // (CATCH_UP_MAX) instead, the notes that came next played quick: the P's start-up tune, whose screen comes on between its notes
  // (20 November).
  if (tookUpQuick && clockSeconds != 0 && *target > clockSeconds)
    clockSeconds = *target;
  if (clockSeconds != 0 && *target > clockSeconds + slack)
    audioStats.resyncBehind++;
  if (clockSeconds != 0 && clockSeconds > now)
    audioStats.resyncAhead++;
  if (clockSeconds == 0 || clockSeconds > now) {
    clockSeconds = *target;  // (re)sync
  } else if (*target > clockSeconds + slack) {
    // The emulated clock leapt ahead (the iD L's sleep skips about a second at a time): catch up, but never past a
    // sound that has not played yet.
    clockSeconds = *target;
    if (nextEvent != E->tone_ev_w) {
      const double eventTime = E->tone_ev[nextEvent % TONE_EV_N].t;
      if (eventTime < clockSeconds)
        clockSeconds = eventTime > 0.001 ? eventTime - 0.001 : eventTime;
    }
  }
  return now;
}

// Applies every tone event whose time has come.
static void applyToneEvents(uint32_t written) {
  while (nextEvent != written) {
    auto *ev = &E->tone_ev[nextEvent % TONE_EV_N];
    if (ev->t > clockSeconds)
      break;
    if (nextEvent + 1 != written) {
      auto *following = &E->tone_ev[(nextEvent + 1) % TONE_EV_N];
      if (following->t >= ev->t && following->t - ev->t < GLITCH_SECONDS) {
        eventLogTone(ev->on, true, ev->freq, ev->duty);
        nextEvent++;
        continue;
      }
    }
    toneOn = ev->on;
    toneHz = ev->freq;
    toneDuty = ev->duty;
    nextEvent++;
    if (ev->on)
      keyBeepExpected = false;
    eventLogTone(ev->on, false, ev->freq, ev->duty);
    if (audioToneLogging) {
      Serial.printf("[tone] t=%.3f %s %.1f Hz duty=%.2f wall=%u emuNow=%.3f\n", ev->t, ev->on ? "ON " : "off", ev->freq,
                    ev->duty, (unsigned)millis(), E->emu_secs);
    }
  }
}

// The 4U (see FOLLOW_KEEP): is a new sound due in the coming block while the game is behind real time? Then that block is silence and
// the sound waits. `behindReal` is how far the game is behind real time, `now` the game's time.
static uint32_t quietSamples = 0;  // output samples since a tone last sounded
static bool newSoundWaits(double now, double behindReal, uint32_t written) {
  static bool waiting = false;
  static double worst = 0;
  static int blocks = 0;
  if (!waiting) {
    if (toneOn || quietSamples < NEW_SOUND_QUIET || behindReal <= GAME_BEHIND || now - clockSeconds >= WAIT_ENOUGH)
      return false;
    const double due = clockSeconds + (double)BLOCK_SAMPLES / AUDIO_RATE;
    bool soundDue = false;
    for (uint32_t i = nextEvent; i != written && i - nextEvent < 4 && !soundDue; i++) {
      const auto *ev = &E->tone_ev[i % TONE_EV_N];
      if (ev->t > due)
        break;
      soundDue = ev->on;
    }
    if (!soundDue)
      return false;
    waiting = true;
    worst = behindReal;
    blocks = 0;
    audioStats.waits++;
  }
  worst = max(worst, behindReal);
  if (behindReal <= GAME_BEHIND || behindReal <= worst - GAME_RECOVERING || now - clockSeconds >= WAIT_ENOUGH || ++blocks > WAIT_MAX_BLOCKS) {
    waiting = false;
    quietSamples = 0;  // this sound has had its wait
    return false;
  }
  return true;
}

void audioToggleSoundWaits() {
  soundWaitsForGame = !soundWaitsForGame;
  Serial.printf("[audio] 4U: a sound waits for the game: %s\n", soundWaitsForGame ? "on" : "off");
}

// One sample of the game's square wave. The game sets loudness with the pulse width: the strength of a rectangular
// wave's fundamental is proportional to sin(pi * duty), so 50% is full volume and very narrow or wide pulses are quiet.
static float gameSample() {
  const bool audible = toneOn && toneHz >= MIN_AUDIBLE_HZ && toneHz <= MAX_AUDIBLE_HZ && audioStats.holdRun < HOLD_MUTE_SAMPLES;
  if (!audible)
    return 0;
  audioStats.onSamples++;
  const float duty = constrain(toneDuty, 0.0f, 1.0f);
  const float gain = sinf(PI_F * duty);
  tonePhase += toneHz / AUDIO_RATE;
  if (tonePhase >= 1.0f)
    tonePhase -= 1.0f;
  return (tonePhase < 0.5f ? 1.0f : -1.0f) * gain;
}

// One sample of the app's jingle, replacing the game's sound while it plays.
static float jingleSampleValue(float x) {
  const JingleNote &note = jingleNotes[jingleStep];
  if (note.hz > 0) {
    jinglePhase += note.hz / AUDIO_RATE;
    if (jinglePhase >= 1.0f)
      jinglePhase -= 1.0f;
    x = jinglePhase < 0.5f ? 1.0f : -1.0f;
  } else {
    x = 0;
  }
  if (++jingleSample >= note.ms * (int)AUDIO_RATE / 1000) {
    jingleSample = 0;
    if (++jingleStep >= jingleLength)
      jingleStep = -1;
  }
  return x;
}

static void audioTask(void *) {
  static int16_t stereo[BLOCK_SAMPLES * 2];
  const float highPassCoef = 1.0f / (1.0f + 2.0f * PI_F * PIEZO_HIGH_PASS_HZ / AUDIO_RATE);
  float hpOut = 0, hpIn = 0;
  uint64_t lastWriteUs = 0;
  for (;;) {
    double target;
    const double now = syncClock(&target);
    const uint32_t written = E->tone_ev_w;
    if (written - nextEvent > TONE_EV_N)
      nextEvent = written - TONE_EV_N / 2;

    // Behind real time, not behind the game's clock: an Epson game's clock runs ahead of real time in lumps (an idle CPU skips to its next
    // interrupt), and chasing that played the P's start-up tune about 6 % quick (20 November). The catch-up is for the output falling
    // behind after a hold. The other games' clocks are real time already.
    double behind = target - clockSeconds;
    double limit = target;  // the output clock is never moved past this
    bool waiting = false;   // this block is silence: a new sound waits for the game (the 4U)
    if (!externalClock && !game.isTamago && !game.isE0c6 && !game.isMeets) {
      const double wallNow = (double)(esp_timer_get_time() - emuT0Us) / 1e6, wallTarget = wallNow - 0.04;
      if (soundWaitsForGame && quickFollow && E->dev.nfc_pn512) {
        // In a silence the output goes straight back to its place: after a wait it is late by as long as it waited, and at the catch-up's
        // pace the next sounds would all start late for a second or two.
        if (!toneOn && nextEvent == written && quietSamples >= NEW_SOUND_QUIET && min(target, wallTarget) > clockSeconds)
          clockSeconds = min(target, wallTarget);
        limit = max(target, min(now - FOLLOW_KEEP, wallTarget));
        waiting = newSoundWaits(now, wallNow - now, written);
      }
      behind = min(behind, wallTarget - clockSeconds);
    }
    const double step = (1.0 + (behind > CATCH_UP_FROM ? min(CATCH_UP_MAX, (behind - CATCH_UP_FROM) * CATCH_UP_GAIN) : 0.0)) / AUDIO_RATE;
    static uint32_t waitRun = 0;
    for (int i = 0; i < BLOCK_SAMPLES; i++) {
      if (!waiting)
        applyToneEvents(written);
      if (toneOn)
        quietSamples = 0;
      else if (quietSamples < 0x7FFFFFFF)
        quietSamples++;
      if (jingleRequested) {
        jingleRequested = false;
        jingleStep = 0;
        jingleSample = 0;
        jinglePhase = 0;
      }
      float x = gameSample();
      if (jingleStep >= 0)
        x = jingleSampleValue(x);

      hpOut = highPassCoef * (hpOut + x - hpIn);  // the piezo-like high-pass
      hpIn = x;
      const float o = volumeOff ? 0.0f : constrain(hpOut * AMPLITUDE * PIEZO_GAIN, -30000.0f, 30000.0f);
      stereo[2 * i] = stereo[2 * i + 1] = (int16_t)o;

      if (waiting) {
        audioStats.waitSamples++;
        if (++waitRun > audioStats.waitMax)
          audioStats.waitMax = waitRun;
      } else if (clockSeconds + 1.0 / AUDIO_RATE <= limit) {
        clockSeconds = min(clockSeconds + step, limit);
        audioStats.holdRun = 0;
        waitRun = 0;
        if (clockSeconds > target)
          audioStats.reserveSamples++;
      } else {  // hold when the emulator is behind (a held tone = a stretched note)
        audioStats.holdSamples++;
        if (toneOn)
          audioStats.heldOn++;
        if (++audioStats.holdRun > audioStats.holdMax)
          audioStats.holdMax = audioStats.holdRun;
        if (toneOn && audioStats.holdRun == 800)
          audioStats.noteStretch++;
      }
    }
#ifdef TAMA_BOARD_DEVKIT
    // The test unit's buzzer hangs on a GPIO: a square wave at the pitch that is sounding at the end of this block, and the pin held
    // low in silence (a magnetic buzzer is a ~16 ohm coil: any other idle state is a short through it). The block takes the place of
    // the I2S write as the task's clock.
    static uint64_t nextBlockUs = 0;
    static float playingHz = -1;
    float hz = 0;
    if (jingleStep >= 0)
      hz = jingleNotes[jingleStep].hz;
    else if (toneOn && toneHz >= MIN_AUDIBLE_HZ && toneHz <= MAX_AUDIBLE_HZ)
      hz = toneHz;
    if (hz != playingHz) {
      playingHz = hz;
      if (hz > 0)
        ledcWriteTone(PIN_PIEZO, (uint32_t)(hz + 0.5f));
      else
        ledcWrite(PIN_PIEZO, 0);
    }
    const uint64_t blockUs = (uint64_t)BLOCK_SAMPLES * 1000000u / AUDIO_RATE;
    const uint64_t nowBlock = esp_timer_get_time();
    if (!nextBlockUs || nowBlock > nextBlockUs + 50000)
      nextBlockUs = nowBlock;
    nextBlockUs += blockUs;
    if (nextBlockUs > nowBlock)
      vTaskDelay(pdMS_TO_TICKS((nextBlockUs - nowBlock) / 1000) ? pdMS_TO_TICKS((nextBlockUs - nowBlock) / 1000) : 1);
    (void)stereo;
#else
    i2s.write((uint8_t *)stereo, sizeof stereo);
#endif

    const uint64_t nowUs =
        esp_timer_get_time();  // block-to-block time: 5.3 ms of audio per block; longer = the task was starved
    if (lastWriteUs) {
      const uint32_t gap = (uint32_t)(nowUs - lastWriteUs);
      if (gap > audioStats.gapMax)
        audioStats.gapMax = gap;
      if (gap > 24000)
        audioStats.gapLate++;
      if (gap > 40000)
        audioStats.gapBad++;
      audioStats.blocks++;
    }
    lastWriteUs = nowUs;
    if (audioBusy())
      lastSoundMs = millis();
  }
}

bool audioBegin() {
  volumeLevel = prefs.getUChar(VOLUME_KEY, VOLUME_DEFAULT);
  if (volumeLevel >= VOLUME_LEVELS)
    volumeLevel = VOLUME_DEFAULT;
  volumeOff = volumeLevel == 0;
  codecOk = boardAudioBegin(i2s, AUDIO_RATE, CODEC_VOLUMES[volumeLevel], "audio");
  if (!codecOk)
    return false;
  xTaskCreatePinnedToCore(audioTask, "audio", 4096, NULL, 2, NULL, 0);
  return true;
}
