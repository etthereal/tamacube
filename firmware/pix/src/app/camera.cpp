#include "camera.h"

#include <Preferences.h>
#include <SD.h>

#include "core.h"
#include "pixflash.h"

extern Preferences prefs;  // pix.ino

constexpr const char *CAMERA_KEY = "pxcam";
constexpr const char *RANDOM_NAME = "*";  // what NVS holds for "random" (no file can have this name)
constexpr int MAX_FILES = 64, NAME_BYTES = 40;

// Flat colours: the five of the Pix colour chart, which are what the toy looks for in a picture (cooking makes an ingredient of the
// colour it finds, EXPLORE meets by it). With one chosen the camera sees nothing but that colour. NVS holds "#red" and so on.
struct Colour {
  const char *name;
  uint8_t r, g, b;
};
static const Colour COLOURS[] = {{"red", 237, 28, 36}, {"yellow", 255, 242, 0}, {"blue", 63, 72, 204}, {"white", 255, 255, 255}, {"black", 0, 0, 0}};
constexpr int COLOUR_COUNT = sizeof COLOURS / sizeof COLOURS[0];
static int colourAt = -1;  // which of them is chosen, -1: a picture, random or none

static uint8_t *picture = nullptr;  // what pix_set_camera() points at: the core keeps the pointer, so it is filled only between frames
static char current[NAME_BYTES] = "";
static int fileCount = 0;
static bool coreStarted = false;  // pix_set_camera() needs the core's state, which exists only after pix_init()

// "Random": after every use of the camera another picture of the folder, chosen at random, so the toy's EXPLORE and photos do not
// always see the same thing. The next picture is read from the card by a task of its own into a second buffer (the read takes over
// 0.1 s, which the toy's frames must not wait for); once it is there and the camera is still idle the two buffers change places.
constexpr uint32_t IDLE_MS = 1500;  // no camera frame for this long: the camera is off (it sends at least 4 a second while on)
enum LoadState { LOAD_IDLE, LOAD_RUNNING, LOAD_READY, LOAD_FAILED };
static bool randomMode = false;
static uint8_t *spare = nullptr;
static volatile int loadState = LOAD_IDLE;
static char loadName[NAME_BYTES] = "";  // written by the task before it reports LOAD_READY
static uint32_t choiceCount = 0;        // goes up when the menu changes the choice: a picture loaded for the old choice is dropped
static uint32_t loadChoice = 0;
static uint64_t lastFrames = 0;
static uint32_t lastFrameMs = 0;
static bool usedSinceChange = false;

static bool isPicture(const char *name) {
  const size_t n = strlen(name);
  return n > 4 && !strcasecmp(name + n - 4, ".yuv") && name[0] != '.';
}

// The names of the pictures in the folder, sorted; returns how many.
static int scan(char (*names)[NAME_BYTES], int max) {
  int count = 0;
  pixFlashLock();
  File dir = SD.open(CAMERA_FOLDER);
  if (dir && dir.isDirectory()) {
    for (File f = dir.openNextFile(); f && count < max; f = dir.openNextFile()) {
      const char *name = f.name();
      const char *slash = strrchr(name, '/');
      name = slash ? slash + 1 : name;
      if (!f.isDirectory() && f.size() == CAMERA_BYTES && isPicture(name) && strlen(name) < NAME_BYTES)
        strlcpy(names[count++], name, NAME_BYTES);
      f.close();
    }
  }
  if (dir)
    dir.close();
  pixFlashUnlock();
  qsort(names, count, NAME_BYTES, [](const void *a, const void *b) { return strcasecmp((const char *)a, (const char *)b); });
  return count;
}

static bool readPicture(const char *name, uint8_t *into) {
  char path[64];
  snprintf(path, sizeof path, "%s/%s", CAMERA_FOLDER, name);
  pixFlashLock();
  File f = SD.open(path, "r");
  const bool ok = f && f.read(into, CAMERA_BYTES) == CAMERA_BYTES;
  if (f)
    f.close();
  pixFlashUnlock();
  return ok;
}

// Loads a picture into the buffer the core reads; an empty name, or a file that cannot be read, is no picture. `remember`: this is
// the choice to keep in NVS (not so for the pictures "random" goes through).
static void use(const char *name, bool remember) {
  colourAt = -1;
  const bool ok = *name && picture && readPicture(name, picture);
  strlcpy(current, ok ? name : "", sizeof current);
  if (coreStarted)  // before pix_init() the core has no state to put the picture in; pix.ino applies it after starting the core
    cameraApply();
  if (remember)
    prefs.putString(CAMERA_KEY, current);
  Serial.printf("[pix] camera: %s%s\n", ok ? current : "no picture (black)", randomMode ? " (random)" : "");
}

// A colour tapped on the screen: a frame of its own, shown to the camera until the camera goes off.
constexpr uint32_t DOTS_OFF_MS = 600;      // no camera frame for this long: the dots go (the camera sends 4 frames a second)
constexpr uint32_t SHUTTER_AFTER_MS = 900;  // from the tap to the shutter: the toy's photo is its screen, which must show the colour first
constexpr uint32_t SHUTTER_HOLD_MS = 200;
static uint8_t *flat = nullptr;
static bool flatOn = false, cameraSeen = false;
static uint32_t shutterAtMs = 0;  // 0: no shutter press is due

void cameraApply() {
  coreStarted = true;  // first called by pix.ino right after pix_init()
  flatOn = false;
  pix_set_camera(*current ? picture : nullptr);
}

// A frame of one colour, converted as tools/pix/camera_picture.py converts a picture.
static void fillColour(uint8_t *into, const Colour &c) {
  const int y = (77 * c.r + 150 * c.g + 29 * c.b + 128) >> 8;
  const int cb = constrain((128 * 256 + 144 * (c.b - y) + 128) >> 8, 0, 255), cr = constrain((128 * 256 + 183 * (c.r - y) + 128) >> 8, 0, 255);
  for (uint32_t i = 0; into && i < CAMERA_BYTES; i += 4) {
    into[i] = into[i + 2] = (uint8_t)y;
    into[i + 1] = (uint8_t)cb;
    into[i + 3] = (uint8_t)cr;
  }
}

// The camera sees one colour (the menu row's choice).
static void useColour(int which) {
  const Colour &c = COLOURS[which];
  fillColour(picture, c);
  randomMode = false;
  colourAt = which;
  strlcpy(current, c.name, sizeof current);
  if (coreStarted)
    cameraApply();
  char key[16];
  snprintf(key, sizeof key, "#%s", c.name);
  prefs.putString(CAMERA_KEY, key);
  Serial.printf("[pix] camera: %s (a flat colour)\n", c.name);
}

static void setRandom(char (*names)[NAME_BYTES], int count) {
  randomMode = true;
  prefs.putString(CAMERA_KEY, RANDOM_NAME);
  use(count ? names[esp_random() % count] : "", false);
}

bool cameraBegin() {
  picture = (uint8_t *)heap_caps_malloc(CAMERA_BYTES, MALLOC_CAP_SPIRAM);
  char(*names)[NAME_BYTES] = (char(*)[NAME_BYTES])heap_caps_malloc(MAX_FILES * NAME_BYTES, MALLOC_CAP_SPIRAM);
  if (!picture || !names) {
    free(names);
    return false;
  }
  fileCount = scan(names, MAX_FILES);
  const String saved = prefs.getString(CAMERA_KEY, "");
  for (int i = 0; i < COLOUR_COUNT; i++) {
    if (saved.length() > 1 && saved[0] == '#' && saved.substring(1) == COLOURS[i].name) {
      useColour(i);
      free(names);
      return true;
    }
  }
  if (saved == RANDOM_NAME) {
    setRandom(names, fileCount);
    free(names);
    return true;
  }
  const char *pick = fileCount ? names[0] : "";
  for (int i = 0; i < fileCount; i++) {
    if (saved.length() && !strcasecmp(saved.c_str(), names[i]))
      pick = names[i];
  }
  if (saved.length() == 0 && prefs.isKey(CAMERA_KEY))
    pick = "";  // "none" was chosen
  use(pick, true);
  free(names);
  return true;
}

void cameraNext() {
  char(*names)[NAME_BYTES] = (char(*)[NAME_BYTES])heap_caps_malloc(MAX_FILES * NAME_BYTES, MALLOC_CAP_SPIRAM);
  if (!names)
    return;
  fileCount = scan(names, MAX_FILES);
  choiceCount++;
  if (randomMode) {  // ... random, the five colours, none, the first file ...
    useColour(0);
  } else if (colourAt >= 0) {
    if (colourAt + 1 < COLOUR_COUNT)
      useColour(colourAt + 1);
    else
      use("", true);
  } else {
    int at = -1;  // none
    for (int i = 0; i < fileCount; i++) {
      if (!strcasecmp(current, names[i]))
        at = i;
    }
    if (at >= 0 && at + 1 >= fileCount && fileCount >= 2)  // ... the last, random ...
      setRandom(names, fileCount);
    else if (at + 1 >= fileCount)  // one file or none: straight on to the colours
      useColour(0);
    else
      use(at + 1 >= fileCount ? "" : names[at + 1], true);
  }
  free(names);
}

void cameraChooseRandom() {
  char(*names)[NAME_BYTES] = (char(*)[NAME_BYTES])heap_caps_malloc(MAX_FILES * NAME_BYTES, MALLOC_CAP_SPIRAM);
  if (!names)
    return;
  fileCount = scan(names, MAX_FILES);
  choiceCount++;
  setRandom(names, fileCount);
  free(names);
}

// The task that reads the next random picture: any file of the folder but the one in use.
static void loadMain(void *) {
  char(*names)[NAME_BYTES] = (char(*)[NAME_BYTES])heap_caps_malloc(MAX_FILES * NAME_BYTES, MALLOC_CAP_SPIRAM);
  bool ok = false;
  if (names) {
    const int count = scan(names, MAX_FILES);
    if (count >= 2) {
      int pick = (int)(esp_random() % (uint32_t)(count - 1));
      for (int i = 0; i <= pick; i++) {
        if (!strcasecmp(names[i], current))
          pick++;  // skips the one in use
      }
      if (pick < count && readPicture(names[pick], spare)) {
        strlcpy(loadName, names[pick], sizeof loadName);
        ok = true;
      }
    }
    free(names);
  }
  loadState = ok ? LOAD_READY : LOAD_FAILED;
  vTaskDelete(nullptr);
}

bool cameraOn() {
  return cameraSeen && millis() - lastFrameMs < DOTS_OFF_MS;
}

bool cameraShutterHeld() {
  return shutterAtMs && (int32_t)(millis() - shutterAtMs) >= 0;
}

void cameraTapColour(int which) {
  if (which < 0 || which >= COLOUR_COUNT || !coreStarted || !cameraOn())
    return;
  if (!flat)
    flat = (uint8_t *)heap_caps_malloc(CAMERA_BYTES, MALLOC_CAP_SPIRAM);
  if (!flat)
    return;
  fillColour(flat, COLOURS[which]);
  pix_set_camera(flat);
  flatOn = true;
  shutterAtMs = millis() + SHUTTER_AFTER_MS;
  if (!shutterAtMs)
    shutterAtMs = 1;
  Serial.printf("[pix] camera: %s tapped on the screen; the shutter follows\n", COLOURS[which].name);
}

void cameraPoll() {
  if (!coreStarted || !picture)
    return;
  const uint64_t frames = pix_stat(PIX_STAT_CAMERA_FRAMES);
  const uint32_t now = millis();
  if (frames != lastFrames) {
    if (frames > lastFrames) {  // not the count starting again at a power-up of the toy
      lastFrameMs = now;
      usedSinceChange = true;
      cameraSeen = true;
    }
    lastFrames = frames;
  }
  const bool idle = now - lastFrameMs >= IDLE_MS;
  if (shutterAtMs && (int32_t)(now - shutterAtMs) >= (int32_t)SHUTTER_HOLD_MS)
    shutterAtMs = 0;
  if (flatOn && idle && !shutterAtMs)
    cameraApply();  // the camera is off: the next use sees the menu row's choice again
  if (!randomMode)
    return;
  if (loadState == LOAD_READY) {
    if (loadChoice != choiceCount) {
      loadState = LOAD_IDLE;  // the menu chose something else meanwhile
    } else if (idle) {        // between two frames of the toy, the camera off: nothing of the old picture is in flight
      uint8_t *const t = picture;
      picture = spare;
      spare = t;
      strlcpy(current, loadName, sizeof current);
      cameraApply();
      usedSinceChange = false;
      loadState = LOAD_IDLE;
      Serial.printf("[pix] camera: %s (random)\n", current);
    }
    return;
  }
  if (loadState == LOAD_FAILED) {  // one picture only, or the card: the same picture stays until the camera was used again
    usedSinceChange = false;
    loadState = LOAD_IDLE;
    return;
  }
  if (loadState == LOAD_IDLE && usedSinceChange && idle) {
    if (!spare)
      spare = (uint8_t *)heap_caps_malloc(CAMERA_BYTES, MALLOC_CAP_SPIRAM);
    if (!spare) {
      usedSinceChange = false;
      return;
    }
    loadChoice = choiceCount;
    loadState = LOAD_RUNNING;
    if (xTaskCreatePinnedToCore(loadMain, "pixcam", 4096, nullptr, 1, nullptr, 0) != pdPASS)
      loadState = LOAD_FAILED;
  }
}

const char *cameraName() {
  return current;
}

bool cameraRandom() {
  return randomMode;
}

int cameraCount() {
  return fileCount;
}
