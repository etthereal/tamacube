#include "petting.h"

#include <esp_heap_caps.h>
#include <esp_random.h>

#include "audio.h"
#include "buttons.h"
#include "core_exports.h"
#include "display.h"
#include "game.h"
#include <TamaBoard.h>

// ==== tuning ==========================================================================================================

// Stroke detection: the finger has to travel this far (screen pixels) before a direction counts, and the same far back
// for a reversal. One reversal = one stroke.
constexpr int STROKE_PX = 22;
constexpr int TAP_MAX_MOVE_PX = 28;
constexpr uint32_t TAP_MAX_MS = 450;
constexpr uint32_t LONG_PRESS_MS = 600;
constexpr uint32_t RUB_WINDOW_MS = 1400;  // reversals this recent count as rubbing
constexpr uint32_t RUB_LAST_REVERSAL_MS = 650;
constexpr int RUB_MIN_REVERSALS = 2;
constexpr uint32_t ROOM_HEART_INTERVAL_MS = 110;
constexpr uint32_t POLL_INTERVAL_MS = 20;
constexpr uint32_t TOUCH_WAKE_SETTLE_MS = 150;

constexpr int STROKES_TO_WIN = 20;
constexpr uint32_t FACE_SWITCH_MIN_MS = 520;  // the face never changes faster than this, however fast the finger goes
constexpr uint32_t FACE_REST_MS = 1200;       // back to the calm face this long after the finger stops
constexpr uint32_t SCENE_IDLE_TIMEOUT_MS = 7000;  // the scene ends when nobody touches the picture for this long
constexpr uint32_t MOVING_MS = 350;          // the finger counts as moving for this long after it last moved >= 3 px
constexpr uint32_t TRILL_INTERVAL_MS = 840;  // the stroking jingle comes at a steady beat while the finger moves
constexpr uint32_t SCENE_HEART_INTERVAL_MS = 130;
constexpr uint32_t WIN_SHOW_MS = 1500;
constexpr uint32_t BOB_STEP_MS = 450, BOB_STEP_STROKING_MS = 320;  // the close-up bobs one game pixel up and down

// ==== where things are in the game ======================================================================================
// The Plus Color ROM is mapped at 0xC00000; pictures are headers (w, h, palette count, flags, frames, 0xFF) followed by a
// big-endian RGB565 palette and 4-bit pixels.
constexpr uint32_t ROM_IMAGE_LO = 0x00C00000u, ROM_IMAGE_HI = 0x01000000u, ROM_IMAGE_MASK = 0x3FFFFFu;
constexpr uint32_t PET_IMAGE_LO = 0x00E00000u;  // the Tamagotchis' own pictures start here
constexpr uint32_t POSE_TABLE_LO = 0x00F6A000u, POSE_TABLE_HI = 0x00F6C800u;  // 32-bit image pointers
constexpr uint32_t EXCLAMATION_POSE = 0x00F04AB0u;                            // Shimashimatchi's "!" pose
constexpr uint32_t POSE_RANGE_LO = 0x00F04000u, POSE_RANGE_HI = 0x00F07000u;  // where such poses live
constexpr uint32_t MARK_IMAGE = 0x00E5E2D8u;                                  // the game's red "!" (16x16)
constexpr int MARK_PALETTE_SLOT = 0x34;                                       // free in the room
constexpr int PICTURE_ROWS_Y0 = 28, PICTURE_ROWS_Y1 = 99;                     // the room band between the two icon rows
constexpr int OBJECT_SIZE = 16;

// Fields of one picture-list record.
enum : uint32_t {
  OBJ_IMAGE = 0,
  OBJ_X = 4,
  OBJ_Y = 6,
  OBJ_WIDTH = 8,
  OBJ_HEIGHT = 9,
  OBJ_PALETTE = 0xB,
  OBJ_FLAGS = 0xC,
  OBJ_FRAME = 0xE
};

// Scene geometry (game pixels).
constexpr int MIDDLE_X = 48, EXCLAMATION_Y = 50, MARK_X = 56, MARK_Y = 33;
constexpr int APPROACH_X = 40, APPROACH_Y = 48;
constexpr int CLOSEUP_X = 24, CLOSEUP_Y = 36;

// ==== state =============================================================================================================

static bool touchAwake = false;
static uint32_t touchReadyAt = 0;
static bool needLift = false;  // after a scene a finger that is still down is ignored until it lifts

static bool testTap = false, testLongPress = false;
static uint32_t testRubUntil = 0;

// ==== hearts ============================================================================================================

struct Heart {
  bool on;
  uint8_t phase;
  int16_t x0, y0, vy, x, y;
  uint32_t born;
};
constexpr int MAX_HEARTS = 14;
constexpr uint32_t HEART_LIFE_MS = 1100;
static Heart hearts[MAX_HEARTS];
static bool heartsVisible = false, heartsWereVisible = false;

// The sprite lives on the game's own pixel grid (one sprite pixel = 3x3 screen pixels).
constexpr int HEART_W = 9, HEART_H = 8;
static const char *const HEART_ROWS[HEART_H] = {".OOO.OOO.", "OPPFOFFFO", "OPFFFFFFO", "OFFFFFFFO",
                                                ".OFFFFFO.", "..OFFFO..", "...OFO...", "....O...."};

static uint16_t rgb565(int r, int g, int b) {
  return (uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3));
}

static uint16_t heartColour(char c) {
  switch (c) {
    case 'O':
      return rgb565(160, 20, 70);  // outline
    case 'F':
      return rgb565(255, 80, 130);  // fill
    case 'P':
      return rgb565(255, 205, 225);  // shine
    default:
      return 0;
  }
}

static void spawnHeart(int fingerX, int fingerY) {
  for (Heart &h : hearts) {
    if (h.on)
      continue;
    h.on = true;
    h.phase = (uint8_t)(esp_random() & 63);
    const int x = fingerX + (int)(esp_random() % 29) - 14;  // right at the finger
    const int y = fingerY - 6 - (int)(esp_random() % 18);
    h.x0 = (int16_t)constrain(x, LCD_X0 + 20, LCD_X0 + LCD_PX - 20);
    h.y0 = (int16_t)constrain(y, LCD_Y0 + 24, LCD_Y0 + LCD_PX - 20);
    h.vy = (int16_t)(40 + (esp_random() % 40));
    h.born = millis();
    h.x = h.x0;
    h.y = h.y0;
    return;
  }
}

static void clearHearts() {
  memset(hearts, 0, sizeof hearts);
  heartsVisible = false;
}

static void moveHearts() {
  const uint32_t now =
      millis();  // always the time NOW: an older stamp made a fresh heart look negative-aged and die at once
  bool any = false;
  for (Heart &h : hearts) {
    if (!h.on)
      continue;
    const uint32_t age = now - h.born;
    if (age >= HEART_LIFE_MS) {
      h.on = false;
      continue;
    }
    h.y = (int16_t)(h.y0 - (int)(h.vy * age / 1000));
    h.x = (int16_t)(h.x0 + (int)(sinf(age * 0.009f + h.phase) * 9));
    any = true;
  }
  heartsVisible = any;
}

// Painted onto each band right before it is pushed to the panel.
static void blendHearts(uint16_t *band, int bandTop) {
  for (const Heart &h : hearts) {
    if (!h.on)
      continue;
    int ox = LCD_X0 + ((h.x - LCD_X0) / SCALE) * SCALE - (HEART_W * SCALE) / 2;
    int oy = LCD_Y0 + ((h.y - LCD_Y0) / SCALE) * SCALE - (HEART_H * SCALE) / 2;
    ox = LCD_X0 + ((ox - LCD_X0) / SCALE) * SCALE;
    oy = LCD_Y0 + ((oy - LCD_Y0) / SCALE) * SCALE;
    for (int j = 0; j < HEART_H; j++) {
      for (int k = 0; k < HEART_W; k++) {
        const char ch = HEART_ROWS[j][k];
        if (ch == '.')
          continue;
        const uint16_t colour = heartColour(ch);
        for (int dy = 0; dy < SCALE; dy++) {
          const int sy = oy + j * SCALE + dy - bandTop;
          if (sy < 0 || sy >= BAND_DST)
            continue;
          for (int dx = 0; dx < SCALE; dx++) {
            const int sx = ox + k * SCALE + dx - LCD_X0;
            if (sx >= 0 && sx < LCD_PX)
              band[sy * LCD_PX + sx] = colour;
          }
        }
      }
    }
  }
}

bool pettingNeedsFullRedraw() {
  const bool needed = heartsVisible || heartsWereVisible;
  heartsWereVisible = heartsVisible;
  return needed;
}

void pettingPaintOnCapture(uint16_t *image, int width, int height) {
  if (!heartsVisible)
    return;
  for (const Heart &h : hearts) {
    if (!h.on)
      continue;
    const int gx0 = (h.x - LCD_X0) / SCALE - HEART_W / 2, gy0 = (h.y - LCD_Y0) / SCALE - HEART_H / 2;
    for (int j = 0; j < HEART_H; j++) {
      for (int k = 0; k < HEART_W; k++) {
        const char ch = HEART_ROWS[j][k];
        const int gx = gx0 + k, gy = gy0 + j;
        if (ch != '.' && gx >= 0 && gx < width && gy >= 0 && gy < height)
          image[gy * width + gx] = heartColour(ch);
      }
    }
  }
}

// ==== sounds ============================================================================================================
// Pitches and lengths measured from video recordings of the real games.

// The "!" chirp: A5 D6 A6, the game's own notes, played exactly when the red "!" appears.
static const JingleNote TUNE_EXCLAMATION[] = {{880.3f, 61}, {1174.8f, 31}, {1760.6f, 61}};
// The two-note trill that goes with stroking.
static const JingleNote TUNE_STROKE[] = {{1475.0f, 45}, {1571.0f, 60}, {0, 60}, {1475.0f, 75}, {1571.0f, 50}};
// The game's win fanfare (the "+300 G" screen): a C major run, G6 E6 C6 E6 C7 G6 E6 C6 E6 G6 C7.
static const JingleNote TUNE_WIN[] = {{1568.0f, 55}, {0, 65},       {1318.5f, 50}, {0, 70},       {1046.5f, 60},
                                      {0, 70},       {1318.5f, 45}, {0, 70},       {2093.0f, 60}, {1568.0f, 50},
                                      {0, 20},       {1318.5f, 40}, {0, 15},       {1046.5f, 50}, {0, 20},
                                      {1318.5f, 38}, {0, 15},       {1568.0f, 55}, {0, 5},        {2093.0f, 125}};

template <size_t N>
static void playTune(const char *name, const JingleNote (&notes)[N]) {
  Serial.printf("[pet] tune %s\n", name);
  audioPlayJingle(notes, (int)N, true);
}

// ==== the game's picture list ===========================================================================================
// The picture list is a table of 16-byte records in the game's RAM. The pet is the 32x32 record whose image is in the
// Tamagotchis' picture area. Scenes edit that record (image, position, size) and have the game's renderer redraw the room.

static uint32_t paletteHigh = 0, paletteLow = 0;  // the game's colour tables (high / low byte of each RGB565 entry)
static int paletteBase = 0;                       // the pet's first palette slot
static uint32_t paletteLoadedFor = 0;             // the image whose palette is in the tables now

static bool findPetRecord(uint32_t *record) {
  uint32_t countAddress = 0, table = 0;
  hlepc_get_cfg(&countAddress, &table);
  if (!table)
    return false;
  const int count = mem_read8(E, countAddress);
  if (count < 6 || count > 40)
    return false;
  for (int i = 0; i < count; i++) {
    const uint32_t r = table + (uint32_t)i * OBJECT_SIZE, image = mem_read32(E, r + OBJ_IMAGE);
    if (image >= PET_IMAGE_LO && image < ROM_IMAGE_HI && mem_read8(E, r + OBJ_WIDTH) == 32 &&
        mem_read8(E, r + OBJ_HEIGHT) == 32) {
      *record = r;
      return true;
    }
  }
  return false;
}

static bool imageInfo(uint32_t image, int *w, int *h, int *paletteCount) {
  if (image < ROM_IMAGE_LO || image >= ROM_IMAGE_HI)
    return false;
  const uint8_t *q = rom_ptr(E, image & ROM_IMAGE_MASK);
  if (q[5] != 0xFF || q[0] < 8 || q[0] > 128 || q[1] < 8 || q[1] > 128 || q[2] < 2 || q[2] > 16)
    return false;
  *w = q[0];
  *h = q[1];
  *paletteCount = q[2];
  return true;
}

// The pose table lists a character's poses, then a 48x48 approach frame and two 80x64 close-up frames.
static bool findCloseUpFrames(uint32_t pose, uint32_t *approach, uint32_t *faceA, uint32_t *faceB) {
  int index = -1;
  for (uint32_t a = POSE_TABLE_LO; a < POSE_TABLE_HI; a += 4) {
    if (mem_read32(E, a) == pose) {
      index = (int)((a - POSE_TABLE_LO) / 4);
      break;
    }
  }
  int w, h, pc;
  if (index < 0 || !imageInfo(pose, &w, &h, &pc))
    return false;
  for (int k = index; k < index + 90; k++) {
    const uint32_t v0 = mem_read32(E, POSE_TABLE_LO + (uint32_t)k * 4);
    const uint32_t v1 = mem_read32(E, POSE_TABLE_LO + (uint32_t)k * 4 + 4);
    const uint32_t v2 = mem_read32(E, POSE_TABLE_LO + (uint32_t)k * 4 + 8);
    int w0, h0, p0, w1, h1, p1, w2, h2, p2;
    if (imageInfo(v0, &w0, &h0, &p0) && imageInfo(v1, &w1, &h1, &p1) && imageInfo(v2, &w2, &h2, &p2) && w0 == 48 &&
        h0 == 48 && w1 == 80 && h1 == 64 && w2 == 80 && h2 == 64) {
      *approach = v0;
      *faceA = v1;
      *faceB = v2;
      return true;
    }
  }
  return false;
}

// Every image has its own colour order: put its palette into the game's colour tables at the pet's slot.
static void loadPalette(uint32_t image) {
  if (image == paletteLoadedFor)
    return;
  int w, h, pc;
  if (!imageInfo(image, &w, &h, &pc))
    return;
  const uint8_t *q = rom_ptr(E, image & ROM_IMAGE_MASK);
  for (int n = 1; n < pc && n < 16; n++) {
    const uint32_t slot = (uint32_t)(paletteBase + n) & 0xFF;
    mem_write8(E, paletteHigh + slot, q[6 + 2 * n]);
    mem_write8(E, paletteLow + slot, q[7 + 2 * n]);
  }
  paletteLoadedFor = image;
}

// Points the pet's record at an image (palette offset stays).
static void setPetImage(uint32_t record, uint32_t image, int x, int y) {
  int w, h, pc;
  if (!imageInfo(image, &w, &h, &pc))
    return;
  loadPalette(image);
  mem_write16(E, record + OBJ_IMAGE, (uint16_t)(image & 0xFFFF));
  mem_write16(E, record + OBJ_IMAGE + 2, (uint16_t)(image >> 16));
  mem_write16(E, record + OBJ_X, (uint16_t)(int16_t)x);
  mem_write16(E, record + OBJ_Y, (uint16_t)(int16_t)y);
  mem_write8(E, record + OBJ_WIDTH, (uint8_t)w);
  mem_write8(E, record + OBJ_HEIGHT, (uint8_t)h);
  mem_write8(E, record + OBJ_FLAGS, 0);
  mem_write16(E, record + OBJ_FRAME, (uint16_t)(2 * pc));
}

// The game's red "!" is appended to the picture list as an extra record while it is shown.
static uint32_t markRecord = 0, markCountAddress = 0;
static int markOldCount = 0;
static uint8_t markPaletteSaved[12];
constexpr int MARK_PALETTE_ENTRIES = 6;

static void showMark(int x, int y) {
  int w, h, pc;
  if (!imageInfo(MARK_IMAGE, &w, &h, &pc) || w != 16 || h != 16)
    return;
  uint32_t countAddress = 0, table = 0;
  hlepc_get_cfg(&countAddress, &table);
  const int count = mem_read8(E, countAddress);
  if (count < 6 || count > 30)
    return;
  const uint32_t record = table + (uint32_t)count * OBJECT_SIZE;
  if (!markRecord) {
    markOldCount = count;
    markCountAddress = countAddress;
    const uint8_t *q = rom_ptr(E, MARK_IMAGE & ROM_IMAGE_MASK);
    for (int i = 0; i < MARK_PALETTE_ENTRIES; i++) {
      const uint32_t slot = (uint32_t)(MARK_PALETTE_SLOT + i);
      markPaletteSaved[2 * i] = mem_read8(E, paletteHigh + slot);
      markPaletteSaved[2 * i + 1] = mem_read8(E, paletteLow + slot);
    }
    for (int i = 1; i < pc && i < MARK_PALETTE_ENTRIES; i++) {
      const uint32_t slot = (uint32_t)(MARK_PALETTE_SLOT + i);
      mem_write8(E, paletteHigh + slot, q[6 + 2 * i]);
      mem_write8(E, paletteLow + slot, q[7 + 2 * i]);
    }
    for (int i = 0; i < OBJECT_SIZE; i++)
      mem_write8(E, record + i, 0);
    mem_write16(E, record + OBJ_IMAGE, (uint16_t)(MARK_IMAGE & 0xFFFF));
    mem_write16(E, record + OBJ_IMAGE + 2, (uint16_t)(MARK_IMAGE >> 16));
    mem_write8(E, record + OBJ_WIDTH, 16);
    mem_write8(E, record + OBJ_HEIGHT, 16);
    mem_write8(E, record + OBJ_PALETTE, MARK_PALETTE_SLOT);
    mem_write16(E, record + OBJ_FRAME, (uint16_t)(2 * pc));
    mem_write8(E, countAddress, (uint8_t)(count + 1));
    markRecord = record;
  }
  mem_write16(E, markRecord + OBJ_X, (uint16_t)(int16_t)x);
  mem_write16(E, markRecord + OBJ_Y, (uint16_t)(int16_t)y);
}

static void hideMark() {
  if (!markRecord)
    return;
  mem_write8(E, markCountAddress, (uint8_t)markOldCount);
  for (int i = 0; i < OBJECT_SIZE; i++)
    mem_write8(E, markRecord + i, 0);
  for (int i = 0; i < MARK_PALETTE_ENTRIES; i++) {
    const uint32_t slot = (uint32_t)(MARK_PALETTE_SLOT + i);
    mem_write8(E, paletteHigh + slot, markPaletteSaved[2 * i]);
    mem_write8(E, paletteLow + slot, markPaletteSaved[2 * i + 1]);
  }
  markRecord = 0;
}

// Redraws the room with the game's own routine.
static void paintRoom() {
  hlepc_repaint(E, PICTURE_ROWS_Y0, PICTURE_ROWS_Y1, 0, PANEL_W - 1);
  renderLcd(true);
}

// ==== test hooks and touch input ======================================================================================

void pettingTestTap() {
  testTap = true;
}
void pettingTestLongPress() {
  testLongPress = true;
}
void pettingTestRub(uint32_t ms) {
  testRubUntil = millis() + ms;
  Serial.printf("[pet] synthetic rub for %u s\n", (unsigned)(ms / 1000));
}

// A finger position: the real touch chip, or a synthetic left-right rub for testing without fingers.
static bool readFinger(int *x, int *y) {
  const uint32_t ms = millis();
  if (ms < testRubUntil) {
    *x = 240 + (int)(85 * sinf(ms * 0.012f));
    *y = 250;
    return true;
  }
  return touchRead(x, y);
}

void pettingCapturePanel() {
  static uint16_t *shot = nullptr;
  if (!shot)
    shot = (uint16_t *)heap_caps_malloc((size_t)LCD_PX * LCD_PX * 2, MALLOC_CAP_SPIRAM);
  if (!shot)
    return;
  displayCaptureStart(shot);
  const uint32_t t0 = millis();
  while (!displayCaptureDone() && millis() - t0 < 600) {
    renderLcd(true);
    delay(5);
  }
  displayCaptureStop();
  char header[40];
  const int headerLength = snprintf(header, sizeof header, "[shot] %d %d#", LCD_PX, LCD_PX);
  Serial.write((const uint8_t *)header, headerLength);
  const uint8_t *bytes = (const uint8_t *)shot;
  const int total = LCD_PX * LCD_PX * 2;
  for (int o = 0; o < total; o += 256) {
    const int chunk = min(256, total - o);
    while (Serial.availableForWrite() < chunk)
      delay(1);
    Serial.write(bytes + o, chunk);
  }
}

// Serial commands that still work while a scene has the game paused.
static void serviceTestCommands() {
  while (Serial.available()) {
    const int ch = Serial.read();
    if (ch == ';')
      pettingTestRub(6000);
    else if (ch == '$')
      pettingCapturePanel();
  }
}

// Waits while still answering the serial test commands.
static void waitAnswering(uint32_t ms) {
  const uint32_t t0 = millis();
  while (millis() - t0 < ms) {
    serviceTestCommands();
    delay(5);
  }
}

// Detects direction reversals of a finger moving left and right.
struct StrokeTracker {
  bool down = false;
  int extreme = 0;  // the furthest the finger got in the current direction
  int direction = 0;
  uint32_t reversalAt[4] = {0, 0, 0, 0};
  int reversals = 0;
  uint32_t lastReversal = 0;

  void lift() {
    down = false;
    direction = 0;
    reversals = 0;
  }
  // The finger is at x. True when this sample reversed the direction (one stroke).
  bool update(int x, uint32_t ms) {
    if (!down) {
      down = true;
      extreme = x;
      direction = 0;
      return false;
    }
    if (direction == 0) {
      if (abs(x - extreme) >= STROKE_PX) {
        direction = x > extreme ? 1 : -1;
        extreme = x;
      }
      return false;
    }
    const bool reversed = direction > 0 ? (x <= extreme - STROKE_PX) : (x >= extreme + STROKE_PX);
    if (reversed) {
      direction = -direction;
      extreme = x;
      reversalAt[reversals++ & 3] = ms;
      lastReversal = ms;
      return true;
    }
    if (direction > 0 ? x > extreme : x < extreme)
      extreme = x;
    return false;
  }
  int recentReversals(uint32_t ms, uint32_t window) const {
    int n = 0;
    for (int k = 0; k < 4 && k < reversals; k++) {
      if (ms - reversalAt[k] < window)
        n++;
    }
    return n;
  }
};

static bool insidePicture(int x, int y) {
  return x >= LCD_X0 && x < LCD_X0 + LCD_PX && y >= LCD_Y0 && y < LCD_Y0 + LCD_PX;
}

// ==== the scene =========================================================================================================

namespace scene {

static uint32_t record;        // the pet's picture-list record
static uint32_t faceA, faceB;  // the close-up's calm and happy faces
static bool bobUp, stroking;   // the close-up bobs one game pixel; faster while being stroked
static uint32_t bobChangedAt;

static int bobY() {
  const uint32_t now = millis();
  if (now - bobChangedAt >= (stroking ? BOB_STEP_STROKING_MS : BOB_STEP_MS)) {
    bobUp = !bobUp;
    bobChangedAt = now;
  }
  return CLOSEUP_Y - (bobUp ? 1 : 0);
}

static void showCloseUp(uint32_t face, int y) {
  setPetImage(record, face, CLOSEUP_X, y);
  paintRoom();
}

// Shows a face for a while, bobbing.
static void holdFace(uint32_t face, uint32_t ms) {
  const uint32_t t0 = millis();
  int lastY = -999;
  uint32_t lastFace = 0;
  while (millis() - t0 < ms) {
    serviceTestCommands();
    const int y = bobY();
    if (y != lastY || face != lastFace) {
      lastY = y;
      lastFace = face;
      showCloseUp(face, y);
    }
    delay(8);
  }
}

// It stays until nobody touches the picture for a while: strokes left and right switch the face, hearts follow the
// finger. Returns when the scene is over (timeout, key press, or twenty strokes).
static void strokePhase() {
  StrokeTracker tracker;
  int fingerX = 0, fingerY = 0, previousX = 0, strokes = 0, face = 0;
  uint32_t lastTouch = millis(), lastHeart = 0, shownHappy = 0, lastSwitch = 0, lastMove = 0, lastTrill = 0;
  int lastDrawnY = -999;
  uint8_t previousKeys = buttonsRead();

  while (millis() - lastTouch < SCENE_IDLE_TIMEOUT_MS) {
    const uint32_t ms = millis();
    serviceTestCommands();
    const uint8_t keys = buttonsRead();
    if (keys & (uint8_t)~previousKeys)
      break;  // a key press ends the scene
    previousKeys = keys;

    int x, y;
    const bool touching = readFinger(&x, &y);
    if (touching && insidePicture(x, y)) {
      fingerX = x;
      fingerY = y;
      lastTouch = ms;
      if (tracker.update(x, ms)) {
        strokes++;
        if (ms - lastSwitch >= FACE_SWITCH_MIN_MS) {
          lastSwitch = ms;
          face ^= 1;
          showCloseUp(face ? faceB : faceA, bobY());
          shownHappy = ms;
        }
      }
    } else {
      tracker.lift();
    }
    const bool down = tracker.down;
    if (down && abs(fingerX - previousX) >= 3)
      lastMove = ms;
    previousX = fingerX;
    const bool moving = down && ms - lastMove < MOVING_MS;
    if (moving && ms - lastTrill >= TRILL_INTERVAL_MS) {
      lastTrill = ms;
      playTune("stroke", TUNE_STROKE);
    }
    stroking = down;
    if (moving && ms - lastHeart > SCENE_HEART_INTERVAL_MS) {
      lastHeart = ms;
      spawnHeart(fingerX, fingerY);
    }
    if (!down && face && ms - shownHappy > FACE_REST_MS) {  // back to the calm face a moment after the finger stops
      face = 0;
      showCloseUp(faceA, bobY());
    }
    const int bob = bobY();
    if (bob != lastDrawnY) {
      lastDrawnY = bob;
      showCloseUp(face ? faceB : faceA, bob);
    }

    if (strokes >= STROKES_TO_WIN) {  // stroked enough: the win fanfare, a happy face and a burst of hearts
      Serial.printf("[pet] stroked %d times: win jingle, going home\n", STROKES_TO_WIN);
      playTune("win", TUNE_WIN);
      for (int k = 0; k < 8; k++)
        spawnHeart(240, 300 - (k % 3) * 20);
      const uint32_t t0 = millis();
      int shownY = -999;
      while (millis() - t0 < WIN_SHOW_MS) {
        const int by = bobY();
        if (by != shownY) {
          shownY = by;
          showCloseUp(faceB, by);
        }
        moveHearts();
        if (heartsVisible)
          renderLcd(true);
        delay(8);
      }
      return;
    }
    const bool hadHearts = heartsVisible;
    moveHearts();
    if (heartsVisible || hadHearts)
      renderLcd(true);
    delay(8);
  }
}

// The whole scene for the pet at `petRecord`. The game is paused for as long as it lasts.
static void run(uint32_t petRecord) {
  record = petRecord;
  const uint32_t pose = mem_read32(E, record);
  uint32_t approach;
  if (!findCloseUpFrames(pose, &approach, &faceA, &faceB)) {
    Serial.println("[pet] this Tamagotchi's close-up frames were not found");
    return;
  }
  uint8_t original[OBJECT_SIZE];
  for (int i = 0; i < OBJECT_SIZE; i++)
    original[i] = mem_read8(E, record + i);
  const int roomY = (int16_t)mem_read16(E, record + OBJ_Y);
  Serial.printf("[pet] coming up: pose %06x, approach %06x, close-up %06x/%06x\n", (unsigned)pose, (unsigned)approach,
                (unsigned)faceA, (unsigned)faceB);

  audioSilence();
  clearHearts();
  hlepc_get_tabs(&paletteHigh, &paletteLow);
  paletteBase = mem_read8(E, record + OBJ_PALETTE);
  paletteLoadedFor = pose;
  uint8_t paletteSaved[32];
  for (int n = 0; n < 16; n++) {
    const uint32_t slot = (uint32_t)(paletteBase + n) & 0xFF;
    paletteSaved[2 * n] = mem_read8(E, paletteHigh + slot);
    paletteSaved[2 * n + 1] = mem_read8(E, paletteLow + slot);
  }

  // 1) it snaps to the middle of the room with the red "!" above it (the game's attention pose and mark)
  int w, h, pc;
  const bool haveExclamationPose =
      imageInfo(EXCLAMATION_POSE, &w, &h, &pc) && w == 32 && pose >= POSE_RANGE_LO && pose < POSE_RANGE_HI;
  setPetImage(record, haveExclamationPose ? EXCLAMATION_POSE : pose, MIDDLE_X, EXCLAMATION_Y);
  showMark(MARK_X, MARK_Y);
  paintRoom();
  playTune("exclamation", TUNE_EXCLAMATION);  // the chirp plays exactly now, as the "!" appears
  waitAnswering(1300);
  hideMark();
  setPetImage(record, pose, MIDDLE_X, roomY);
  paintRoom();
  delay(150);
  setPetImage(record, pose, MIDDLE_X, roomY);
  paintRoom();
  delay(300);

  // 2) it comes up to the screen: the 48x48 approach frame, then the 80x64 close-up
  setPetImage(record, approach, APPROACH_X, APPROACH_Y);
  paintRoom();
  waitAnswering(550);

  // 3) it plays its animation first (the two faces, like the game's own close-up), then rests
  bobUp = false;
  stroking = false;
  bobChangedAt = millis();
  holdFace(faceA, 380);
  for (int k = 0; k < 4; k++)
    holdFace((k & 1) ? faceA : faceB, (k & 1) ? 400 : 520);
  holdFace(faceA, 300);

  // 4) and only then waits for a touch
  strokePhase();

  // 5) it goes back: the approach frame for a moment, then the pet is exactly where the game had it
  setPetImage(record, approach, APPROACH_X, APPROACH_Y);
  paintRoom();
  delay(350);
  hideMark();
  for (int i = 0; i < OBJECT_SIZE; i++)
    mem_write8(E, record + i, original[i]);
  for (int n = 0; n < 16; n++) {
    const uint32_t slot = (uint32_t)(paletteBase + n) & 0xFF;
    mem_write8(E, paletteHigh + slot, paletteSaved[2 * n]);
    mem_write8(E, paletteLow + slot, paletteSaved[2 * n + 1]);
  }
  clearHearts();
  paintRoom();
  while (buttonsRead() & (KEY_A | KEY_B | KEY_C))
    delay(10);
  buttonsClear();
  emuReanchorClock();  // the game goes on from where it was
  needLift = true;
  Serial.println("[pet] back in the room");
}

}  // namespace scene

// ==== in the room: rubbing makes hearts, a tap or a long press starts the scene =========================================

void pettingBegin() {
  displaySetOverlay(blendHearts, &heartsVisible);
  if (!TOUCH_FEATURE) {
    touchSleep();  // it scans at full rate from power-on
    Serial.println("[touch] controller put to sleep (touch is switched off)");
  } else if (game.configRow != CONFIG_PLUS_COLOR) {
    touchSleep();  // not used by the other games, but it scans at full rate from power-on
    Serial.println("[touch] controller put to sleep (not used by these games)");
  } else {
    touchAwake = true;
    Serial.println("[touch] left on: tap, hold or rub the picture to pet the Tamagotchi (Plus Color)");
  }
}

void pettingPoll() {
  if (!TOUCH_FEATURE || game.configRow != CONFIG_PLUS_COLOR || !touchAvailable())
    return;
  static uint32_t lastPoll = 0, lastTick = 0, lastHeart = 0;
  const uint32_t ms = millis();

  if (!panelOn()) {  // the handheld's screen is off: nothing to rub, the touch chip sleeps
    if (touchAwake) {
      touchSleep();
      touchAwake = false;
    }
    if (heartsVisible)
      clearHearts();
    return;
  }
  if (!touchAwake) {
    touchWake();
    touchAwake = true;
    touchReadyAt = ms + TOUCH_WAKE_SETTLE_MS;  // wake-up is a reset pulse: the chip needs a moment
    lastPoll = ms;
    Serial.println("[pet] touch chip awake");
    return;
  }
  if ((int32_t)(ms - touchReadyAt) < 0)
    return;

  static StrokeTracker tracker;
  static int fingerX = 0, fingerY = 0, downX = 0, downY = 0, maxMove = 0;
  static uint32_t downAt = 0;
  static bool wasDown = false, longDone = false;

  if (ms - lastPoll >= POLL_INTERVAL_MS) {
    lastPoll = ms;
    int x, y;
    bool touching = readFinger(&x, &y);
    if (needLift) {
      if (!touching)
        needLift = false;
      touching = false;
    }
    if (touching && insidePicture(x, y)) {
      fingerX = x;
      fingerY = y;
      tracker.update(x, ms);
    } else {
      tracker.lift();
    }
    const bool down = tracker.down;

    // A quick touch that barely moves is a tap; a finger held still is a long press.
    if (down && !wasDown) {
      downAt = ms;
      downX = fingerX;
      downY = fingerY;
      maxMove = 0;
    }
    if (down)
      maxMove = max(maxMove, abs(fingerX - downX) + abs(fingerY - downY));
    if (!down)
      longDone = false;
    bool longPress =
        down && !longDone && ms - downAt >= LONG_PRESS_MS && maxMove < TAP_MAX_MOVE_PX && tracker.reversals == 0;
    if (longPress)
      longDone = true;
    const bool tapped =
        (!down && wasDown && ms - downAt < TAP_MAX_MS && maxMove < TAP_MAX_MOVE_PX && tracker.reversals == 0) ||
        testTap;
    testTap = false;
    wasDown = down;
    if (testLongPress) {
      longPress = true;
      testLongPress = false;
    }

    if (tapped || longPress) {
      uint32_t record;
      if (findPetRecord(&record)) {
        scene::run(record);
        wasDown = down;
        lastPoll = millis();
        return;
      }
      Serial.println("[pet] touch: the Tamagotchi is not in the room right now");
    }
    const bool rubbing = down && tracker.recentReversals(ms, RUB_WINDOW_MS) >= RUB_MIN_REVERSALS &&
                         ms - tracker.lastReversal < RUB_LAST_REVERSAL_MS;
    if (rubbing && ms - lastHeart > ROOM_HEART_INTERVAL_MS) {
      lastHeart = ms;
      spawnHeart(fingerX, fingerY);
    }
  }
  if (ms - lastTick >= 16) {
    lastTick = ms;
    moveHearts();
  }
}

// ==== diagnostics ===================================================================================================

void pettingDumpObjects() {
  uint32_t countAddress = 0, table = 0;
  hlepc_get_cfg(&countAddress, &table);
  if (!table) {
    Serial.println("[obj] no config yet");
    return;
  }
  const int count = mem_read8(E, countAddress);
  Serial.printf("[obj] count %d (table %x)\n", count, (unsigned)table);
  for (int i = 0; i < count && i < 40; i++) {
    const uint32_t r = table + (uint32_t)i * OBJECT_SIZE, image = mem_read32(E, r);
    const uint8_t *header = image >= ROM_IMAGE_LO && image < ROM_IMAGE_HI ? rom_ptr(E, image & ROM_IMAGE_MASK) : NULL;
    Serial.printf("[obj] %2d img %06x x %4d y %4d w %3d h %3d pal %02x flg %02x frame %04x", i, (unsigned)image,
                  (int16_t)mem_read16(E, r + OBJ_X), (int16_t)mem_read16(E, r + OBJ_Y), mem_read8(E, r + OBJ_WIDTH),
                  mem_read8(E, r + OBJ_HEIGHT), mem_read8(E, r + OBJ_PALETTE), mem_read8(E, r + OBJ_FLAGS),
                  mem_read16(E, r + OBJ_FRAME));
    if (header)
      Serial.printf("  [hdr w %d h %d pal %d flg %02x frames %d]", header[0], header[1], header[2], header[3],
                    header[4]);
    Serial.println();
  }
}
