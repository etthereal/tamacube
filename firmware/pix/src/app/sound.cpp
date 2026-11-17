#include "sound.h"

#include <ESP_I2S.h>
#include <Preferences.h>
#include <TamaBoard.h>

#include "core.h"

extern Preferences prefs;  // pix.ino

// The Smart app's levels: each step about 10 dB.
constexpr int VOLUME_LEVELS = 4, VOLUME_DEFAULT = 2;
constexpr const char *VOLUME_NAMES[VOLUME_LEVELS] = {"Off", "Low", "Medium", "High"};
constexpr uint8_t CODEC_VOLUMES[VOLUME_LEVELS] = {54, 54, 62, 70};
constexpr const char *VOLUME_KEY = "pxvol";
constexpr int BEEP_SAMPLES = PIX_SOUND_RATE / 8, BEEP_HALF_PERIOD = PIX_SOUND_RATE / 1332 / 2, BEEP_LEVEL = 16000;  // the volume row's beep

// The ring between the loop task and the sound task (one writer, one reader).
constexpr int RING_SAMPLES = 32768;  // 0.68 s

// The stretcher, the Smart's numbers scaled from 44.1 to 48 kHz where they are times.
constexpr int BLOCK_SAMPLES = 256;
constexpr int INPUT_SAMPLES = 16384;
constexpr int OVERLAP_SAMPLES = 256, STEP_SAMPLES = 3 * BLOCK_SAMPLES, WINDOW_SAMPLES = STEP_SAMPLES + OVERLAP_SAMPLES;
constexpr int SEARCH_SAMPLES = 128;  // how far a window may move to fit: a period of the low notes (the toy's lowest is 131 Hz)
constexpr int MIN_STEP = STEP_SAMPLES * 2 / 5;  // the most stretching: the sound lasts 2.5 times as long
constexpr int MIN_FILL = MIN_STEP + WINDOW_SAMPLES + SEARCH_SAMPLES + STEP_SAMPLES / 10;
// What silence builds the buffer up to: about 135 ms, which is also how late a beep comes out. It has to cover the toy's heaviest
// frames, and those come right after a selection, while its jingle plays: opening the fridge holds the samples back by nearly
// 100 ms. Tried at 3600 (75 ms) on 12 November to bring the beep forward: the jingle's last note then came out in pieces (the
// buffer ran empty). So the way to an earlier beep is lighter frames, not a smaller buffer.
constexpr int TARGET_FILL = 6500;
constexpr int LOW_FILL = MIN_FILL + 2 * STEP_SAMPLES;  // below this a sound has outrun the buffer: it is stretched
constexpr int STALL_FILL = WINDOW_SAMPLES + SEARCH_SAMPLES + 8;  // less than one window to play: nothing to stretch
constexpr int SILENCE_LEVEL = 16;
constexpr int LONG_PAUSE_WINDOWS = 14;  // about 220 ms of silence
// Samples that are late: the toy sends some after every frame (13 ms), so none for this long means it is in a heavy frame, and how
// long that lasts is not known. Choosing FEED or COOK is two such frames in a row (the next screen unpacked, about 0.15 s together
// on this board, 12 November), which outran the buffer: the confirm jingle faded out for a moment at every such choice. Tried that
// evening: stretching a sound as far as it goes from this point on, not only once the buffer is nearly empty (about 0.2 s of cover
// from a full buffer instead of 0.14 s, the beep no later). The fade-outs went (the buffer's least was 37 and 43 ms, 6 and 3
// windows stretched), but the owner heard the stretched jingle as "still wrong, almost worse". So it is off: the way is lighter
// frames (or a longer buffer and a later beep), not more stretching. The count of late windows stays as a measure.
constexpr uint32_t LATE_MS = 40;
constexpr bool STRETCH_WHEN_LATE = false;

// The toy's voice. The real Pix drives a piezo disc, which gives out next to nothing of a note below 2 kHz and rings around 4 to 5.5 kHz;
// this board's speaker plays the note's fundamental loudly and has a peak of its own near 3.3 kHz, so the same square wave sounded
// much lower here. Filters turn one into the other: a high-pass, a small cut at the speaker's peak and a band-pass
// at the piezo's ring, twice over, with a tenth of the unfiltered sound left under it. Their settings are a fit to the four notes of
// the confirm jingle, the real toy's from one recording and this board's from six (12 November, second try: the first fit, to a
// single note, had the ring at 4.4 kHz, and on the jingle's higher notes the wrong harmonic came out loudest). With these the
// loudest harmonic of each of the four notes is the real toy's.
constexpr bool PIEZO_VOICE = true;
constexpr float VOICE_GAIN = 6.0f;  // about what the filters take out of the level; most notes then peak between 8000 and 28000

struct Biquad {
  float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
  float run(float x) {
    const float y = b0 * x + z1;
    z1 = b1 * x - a1 * y + z2;
    z2 = b2 * x - a2 * y;
    return y;
  }
  void set(float nb0, float nb1, float nb2, float a0, float na1, float na2) {
    b0 = nb0 / a0, b1 = nb1 / a0, b2 = nb2 / a0, a1 = na1 / a0, a2 = na2 / a0;
  }
  void highPass(float hz, float q) {
    const float w = 2 * PI * hz / PIX_SOUND_RATE, alpha = sinf(w) / (2 * q), c = cosf(w);
    set((1 + c) / 2, -(1 + c), (1 + c) / 2, 1 + alpha, -2 * c, 1 - alpha);
  }
  void bandPass(float hz, float q) {
    const float w = 2 * PI * hz / PIX_SOUND_RATE, alpha = sinf(w) / (2 * q);
    set(alpha, 0, -alpha, 1 + alpha, -2 * cosf(w), 1 - alpha);
  }
  void peak(float hz, float dB, float q) {
    const float A = powf(10, dB / 40), w = 2 * PI * hz / PIX_SOUND_RATE, alpha = sinf(w) / (2 * q);
    set(1 + alpha * A, -2 * cosf(w), 1 - alpha * A, 1 + alpha / A, -2 * cosf(w), 1 - alpha / A);
  }
};
static Biquad voiceHigh, voiceCut, voiceBandA, voiceBandB;
constexpr float VOICE_FLOOR = 0.10f;

static int16_t voice(int16_t sample) {
  const float plain = voiceCut.run(voiceHigh.run((float)sample));
  const float y = VOICE_GAIN * (voiceBandB.run(voiceBandA.run(plain)) + VOICE_FLOOR * plain);
  return (int16_t)(y > 32767 ? 32767 : y < -32768 ? -32768 : y);
}

static I2SClass i2s;
static int16_t *ring;
static volatile uint32_t ringWritten = 0, ringRead = 0;
static int volumeLevel = VOLUME_DEFAULT;
static volatile bool volumeOff = false;
static volatile int beepLeft = 0;
static volatile uint32_t underruns[3] = {0, 0, 0}, dropped = 0;
static volatile uint8_t supply = SOUND_SUPPLY_NONE;  // what the loop task says about the samples it is sending (sound.h)
static volatile uint32_t lastPushMs = 0;             // when the loop task last sent samples
static volatile uint32_t lateWindows = 0;            // windows stretched because samples were late (LATE_MS)
static volatile int leastFill = INT32_MAX;           // the least there was to play while a sound played, since soundTakeLeastFill()

void soundPush(const int16_t *mono, int n) {
  if (!ring)
    return;
  lastPushMs = millis();
  for (int i = 0; i < n; i++) {
    if (ringWritten - ringRead >= RING_SAMPLES) {
      dropped = dropped + (n - i);
      return;
    }
    ring[ringWritten % RING_SAMPLES] = mono[i];
    ringWritten = ringWritten + 1;
  }
}

static int ringPop(int16_t *out, int max) {
  int n = 0;
  while (n < max && ringRead != ringWritten) {
    out[n++] = ring[ringRead % RING_SAMPLES];
    ringRead = ringRead + 1;
  }
  return n;
}

const char *soundVolumeName() {
  return VOLUME_NAMES[volumeLevel];
}
void soundSetSupply(SoundSupply s) {
  supply = (uint8_t)s;
}
uint32_t soundUnderruns(SoundSupply s) {
  return underruns[s];
}
uint32_t soundDropped() {
  return dropped;
}
uint32_t soundLateWindows() {
  return lateWindows;
}
int soundTakeLeastFill() {
  const int least = leastFill;
  leastFill = INT32_MAX;
  return least == INT32_MAX ? -1 : least;
}

void soundNextVolume() {
  volumeLevel = (volumeLevel + 1) % VOLUME_LEVELS;
  volumeOff = volumeLevel == 0;
  const int codecNow = boardAudioSetVolume(CODEC_VOLUMES[volumeLevel]);
  prefs.putUChar(VOLUME_KEY, (uint8_t)volumeLevel);
  beepLeft = BEEP_SAMPLES;
  Serial.printf("[pix] volume %s (codec %d)\n", VOLUME_NAMES[volumeLevel], codecNow);
}

// ---- the stretcher (the Smart's stretchNext, reading from the ring) --------------------------------------------------------------
static int16_t *input, *tail, *window;  // PSRAM
static int inputStart = 0, inputEnd = 0;

static int bestStart(int nominal) {
  int64_t best = INT64_MIN;
  int bestAt = nominal;
  for (int at = max(inputStart, nominal - SEARCH_SAMPLES); at <= nominal + SEARCH_SAMPLES; at += 2) {
    int64_t match = 0;
    for (int i = 0; i < OVERLAP_SAMPLES; i += 2)
      match += tail[i] * input[at + i];
    if (match > best) {
      best = match;
      bestAt = at;
    }
  }
  return bestAt;
}

static bool silent(int from, int to) {
  for (int i = from; i < to && i < inputEnd; i++)
    if (abs(input[i]) > SILENCE_LEVEL)
      return false;
  return true;
}

static void fadeOutTail(int16_t *out) {
  for (int i = 0; i < OVERLAP_SAMPLES; i++) {
    out[i] = (int16_t)(tail[i] * (OVERLAP_SAMPLES - i) / OVERLAP_SAMPLES);
    tail[i] = 0;
  }
  memset(out + OVERLAP_SAMPLES, 0, (STEP_SAMPLES - OVERLAP_SAMPLES) * sizeof(int16_t));
}

static void stretchNext(int16_t *out) {
  if (inputStart > INPUT_SAMPLES / 2) {
    memmove(input, input + inputStart, (inputEnd - inputStart) * sizeof(int16_t));
    inputEnd -= inputStart;
    inputStart = 0;
  }
  inputEnd += ringPop(input + inputEnd, INPUT_SAMPLES - inputEnd);
  const int fill = inputEnd - inputStart;
  static bool tailSilent = true;
  const int next = inputStart + STEP_SAMPLES;
  const bool catchUp = fill > TARGET_FILL + 1500;
  if (fill < STALL_FILL) {  // the toy is behind (or switched off): fade out what was playing and wait
    if (!tailSilent) {
      underruns[supply] = underruns[supply] + 1;
      if (fill < leastFill)
        leastFill = fill;
    }
    fadeOutTail(out);
    tailSilent = true;
    return;
  }
  static int quietWindows = 0;
  if (silent(next, next + WINDOW_SAMPLES + (catchUp ? STEP_SAMPLES : 0))) {
    quietWindows++;
    if (fill >= TARGET_FILL || (quietWindows < LONG_PAUSE_WINDOWS && fill >= LOW_FILL))
      inputStart += catchUp ? 2 * STEP_SAMPLES : STEP_SAMPLES;
    fadeOutTail(out);
    tailSilent = true;
    return;
  }
  quietWindows = 0;
  if (fill < leastFill)
    leastFill = fill;
  // the toy is on and running, and has sent nothing for LATE_MS: a heavy frame
  const uint32_t pushedMs = lastPushMs;  // (read before the clock: a push in between must not look like a long wait)
  const bool late = !catchUp && supply != SOUND_SUPPLY_NONE && (int32_t)(millis() - pushedMs) > (int32_t)LATE_MS;
  if (late)
    lateWindows = lateWindows + 1;
  const bool stretchLate = STRETCH_WHEN_LATE && late;
  int start = next;
  if (fill < LOW_FILL || stretchLate) {
    const int moved = fill < MIN_FILL ? fill - STALL_FILL
                      : stretchLate ? MIN_STEP
                                    : MIN_STEP + (STEP_SAMPLES - MIN_STEP) * (fill - MIN_FILL) / (LOW_FILL - MIN_FILL);
    start = bestStart(inputStart + moved);
  } else if (catchUp) {
    start = bestStart(next + STEP_SAMPLES / 10);
  }
  if (tailSilent) {
    memcpy(out, input + start, OVERLAP_SAMPLES * sizeof(int16_t));
    tailSilent = false;
  } else {
    for (int i = 0; i < OVERLAP_SAMPLES; i++)
      out[i] = (int16_t)((tail[i] * (OVERLAP_SAMPLES - i) + input[start + i] * i) / OVERLAP_SAMPLES);
  }
  memcpy(out + OVERLAP_SAMPLES, input + start + OVERLAP_SAMPLES, (STEP_SAMPLES - OVERLAP_SAMPLES) * sizeof(int16_t));
  memcpy(tail, input + start + STEP_SAMPLES, OVERLAP_SAMPLES * sizeof(int16_t));
  inputStart = start;
}

static void soundTask(void *) {
  static int16_t stereo[BLOCK_SAMPLES * 2];
  int beepPhase = 0;
  for (;;) {
    stretchNext(window);
    for (int block = 0; block < STEP_SAMPLES / BLOCK_SAMPLES; block++) {
      const int16_t *mono = window + block * BLOCK_SAMPLES;
      for (int i = 0; i < BLOCK_SAMPLES; i++) {
        int16_t v = PIEZO_VOICE ? voice(mono[i]) : mono[i];
        if (beepLeft > 0) {  // the menu's beep: the toy is paused while the menu is open
          v = (int16_t)((beepPhase++ / BEEP_HALF_PERIOD) & 1 ? -BEEP_LEVEL : BEEP_LEVEL);
          beepLeft = beepLeft - 1;
        }
        stereo[2 * i] = stereo[2 * i + 1] = volumeOff ? 0 : v;
      }
      i2s.write((uint8_t *)stereo, sizeof stereo);  // blocks until the codec has room: this paces the task
    }
  }
}

bool soundBegin() {
  ring = (int16_t *)heap_caps_calloc(RING_SAMPLES, sizeof(int16_t), MALLOC_CAP_SPIRAM);
  input = (int16_t *)heap_caps_calloc(INPUT_SAMPLES + OVERLAP_SAMPLES + STEP_SAMPLES, sizeof(int16_t), MALLOC_CAP_SPIRAM);
  if (!ring || !input)
    return false;
  tail = input + INPUT_SAMPLES;
  window = tail + OVERLAP_SAMPLES;
  volumeLevel = prefs.getUChar(VOLUME_KEY, VOLUME_DEFAULT);
  if (volumeLevel >= VOLUME_LEVELS)
    volumeLevel = VOLUME_DEFAULT;
  volumeOff = volumeLevel == 0;
  voiceHigh.highPass(2000, 0.7f);
  voiceCut.peak(3300, -4, 4);
  voiceBandA.bandPass(5000, 4);
  voiceBandB.bandPass(5000, 4);
  if (!boardAudioBegin(i2s, PIX_SOUND_RATE, CODEC_VOLUMES[volumeLevel], "pix"))  // codec first, then the amplifier
    return false;
  xTaskCreatePinnedToCore(soundTask, "audio", 4096, NULL, 2, NULL, 0);
  return true;
}
