#include "board_touch.h"

#include <Preferences.h>
#include <Wire.h>

#include "board_pins.h"

#if defined(TAMA_BOARD_LCD154)

namespace {
constexpr uint8_t CST816_ADDR = 0x15;
constexpr const char *NVS_NAMESPACE = "tama";
constexpr const char *NVS_KEY = "touchaff";

// 240x240 físico -> cuadrado central 384x384 (48..431) del lienzo 480x480
const float FACTORY_AFFINE[6] = {1.6f, 0.0f, 48.0f, 0.0f, 1.6f, 48.0f};

bool online = false;
float affine[6];

void cst816Reset() {
  pinMode(TP_RST, OUTPUT);
  digitalWrite(TP_RST, LOW);
  delay(10);
  digitalWrite(TP_RST, HIGH);
  delay(50);
}

void cst816DisableAutoSleep() {
  Wire.beginTransmission(CST816_ADDR);
  Wire.write(0xFE);
  Wire.write(0x01);
  Wire.endTransmission();
}
}  // namespace

bool touchBegin() {
  cst816Reset();
  pinMode(TP_INT, INPUT_PULLUP);
  bool found = false;
  for (int i = 0; i < 3; i++) {
    Wire.beginTransmission(CST816_ADDR);
    if (Wire.endTransmission() == 0) {
      found = true;
      break;
    }
    delay(20);
  }
  if (!found) {
    Serial.println("[touch] CST816S not online");
    return false;
  }
  cst816DisableAutoSleep();
  Serial.println("[touch] CST816S online");

  Preferences nvs;
  const bool haveCalibration =
      nvs.begin(NVS_NAMESPACE, true) && nvs.getBytes(NVS_KEY, affine, sizeof affine) == sizeof affine;
  nvs.end();
  if (!haveCalibration)
    memcpy(affine, FACTORY_AFFINE, sizeof affine);
  online = true;
  return true;
}

bool touchAvailable() {
  return online;
}

bool touchReadRaw(int *rx, int *ry) {
  if (!online)
    return false;
  Wire.beginTransmission(CST816_ADDR);
  Wire.write(0x01);
  if (Wire.endTransmission(false) != 0)
    return false;
  if (Wire.requestFrom(CST816_ADDR, (uint8_t)6) != 6)
    return false;
  uint8_t bb[6];
  for (int i = 0; i < 6; i++)
    bb[i] = Wire.read();
  const uint8_t *b = bb + 1;
  if ((b[0] & 0x0F) == 0)
    return false;
  const int x = ((b[1] & 0x0F) << 8) | b[2];
  const int y = ((b[3] & 0x0F) << 8) | b[4];
  *rx = constrain(x, 0, 239);
  *ry = constrain(y, 0, 239);
  return true;
}

bool touchRead(int *x, int *y) {
  int rx, ry;
  if (!touchReadRaw(&rx, &ry))
    return false;
  const float gx = affine[0] * rx + affine[1] * ry + affine[2];
  const float gy = affine[3] * rx + affine[4] * ry + affine[5];
  *x = constrain((int)lroundf(gx), 0, LCD_WIDTH - 1);
  *y = constrain((int)lroundf(gy), 0, LCD_HEIGHT - 1);
  return true;
}

int touchReadAll(int *xs, int *ys, int max) {
  if (!online || max <= 0)
    return 0;
  return touchRead(&xs[0], &ys[0]) ? 1 : 0;
}

bool touchTapEvent(int *x, int *y) {
  static bool wasDown = false;
  int tx, ty;
  const bool down = touchRead(&tx, &ty);
  const bool event = down && !wasDown;
  if (event) {
    *x = tx;
    *y = ty;
  }
  wasDown = down;
  return event;
}

void touchSleep() {
  if (!online)
    return;
  Wire.beginTransmission(CST816_ADDR);
  Wire.write(0xA5);
  Wire.write(0x03);
  Wire.endTransmission();
}

void touchWake() {
  if (!online)
    return;
  cst816Reset();
  cst816DisableAutoSleep();
  pinMode(TP_INT, INPUT_PULLUP);
}

void touchGetCalibration(float a[6]) {
  memcpy(a, affine, sizeof affine);
}
void touchUseCalibration(const float a[6]) {
  memcpy(affine, a, sizeof affine);
}

void touchSaveCalibration(const float a[6]) {
  touchUseCalibration(a);
  Preferences nvs;
  if (nvs.begin(NVS_NAMESPACE, false))
    nvs.putBytes(NVS_KEY, affine, sizeof affine);
  nvs.end();
}

void touchForgetCalibration() {
  Preferences nvs;
  if (nvs.begin(NVS_NAMESPACE, false))
    nvs.remove(NVS_KEY);
  nvs.end();
  memcpy(affine, FACTORY_AFFINE, sizeof affine);
}

void touchPrintCalibration() {
  Serial.printf("[touch] affine %.5f %.5f %.3f  %.5f %.5f %.3f\n", affine[0], affine[1], affine[2], affine[3],
                affine[4], affine[5]);
}

#else

#include <TouchDrvCSTXXX.hpp>

#ifdef TAMA_BOARD_DEVKIT
#define TP_RST -1
#define TP_INT -1
#define IIC_SDA -1
#define IIC_SCL -1
#endif

static TouchDrvCST92xx chip;
static bool online = false;
static float affine[6];

static const float FACTORY_AFFINE[6] = {-0.894f, -0.016f, 451.9f, 0.021f, -0.987f, 469.9f};

constexpr const char *NVS_NAMESPACE = "tama";
constexpr const char *NVS_KEY = "touchaff";

static void IRAM_ATTR onTouchInterrupt() {}

bool touchBegin() {
#ifdef TAMA_BOARD_DEVKIT
  Serial.println("[touch] this board has no touch screen");
  return false;
#endif
  chip.setPins(TP_RST, TP_INT);
  if (!chip.begin(Wire, CST92XX_SLAVE_ADDRESS, IIC_SDA, IIC_SCL)) {
    Serial.println("[touch] not online");
    return false;
  }
  Serial.print("[touch] ");
  Serial.println(chip.getModelName());
  chip.setMaxCoordinates(LCD_WIDTH, LCD_HEIGHT);
  chip.setSwapXY(true);
  chip.setMirrorXY(true, false);
  attachInterrupt(digitalPinToInterrupt(TP_INT), onTouchInterrupt, FALLING);

  Preferences nvs;
  const bool haveCalibration =
      nvs.begin(NVS_NAMESPACE, true) && nvs.getBytes(NVS_KEY, affine, sizeof affine) == sizeof affine;
  nvs.end();
  if (!haveCalibration)
    memcpy(affine, FACTORY_AFFINE, sizeof affine);
  online = true;
  return true;
}

bool touchAvailable() {
  return online;
}

constexpr int MAX_FINGERS = 8;

bool touchReadRaw(int *rx, int *ry) {
  if (!online)
    return false;
  int16_t x[MAX_FINGERS], y[MAX_FINGERS];
  if (!chip.getPoint(x, y, 1))
    return false;
  *rx = x[0];
  *ry = y[0];
  return true;
}

int touchReadAll(int *xs, int *ys, int max) {
  if (!online || max <= 0)
    return 0;
  int16_t x[MAX_FINGERS], y[MAX_FINGERS];
  int n = chip.getPoint(x, y, (uint8_t)min(max, MAX_FINGERS));
  if (n > max)
    n = max;
  for (int i = 0; i < n; i++) {
    const float gx = affine[0] * x[i] + affine[1] * y[i] + affine[2];
    const float gy = affine[3] * x[i] + affine[4] * y[i] + affine[5];
    xs[i] = constrain((int)lroundf(gx), 0, LCD_WIDTH - 1);
    ys[i] = constrain((int)lroundf(gy), 0, LCD_HEIGHT - 1);
  }
  return n;
}

bool touchRead(int *x, int *y) {
  int rx, ry;
  if (!touchReadRaw(&rx, &ry))
    return false;
  const float gx = affine[0] * rx + affine[1] * ry + affine[2];
  const float gy = affine[3] * rx + affine[4] * ry + affine[5];
  *x = constrain((int)lroundf(gx), 0, LCD_WIDTH - 1);
  *y = constrain((int)lroundf(gy), 0, LCD_HEIGHT - 1);
  return true;
}

bool touchTapEvent(int *x, int *y) {
  static bool wasDown = false;
  int tx, ty;
  const bool down = touchRead(&tx, &ty);
  const bool event = down && !wasDown;
  if (event) {
    *x = tx;
    *y = ty;
  }
  wasDown = down;
  return event;
}

void touchSleep() {
  if (online)
    chip.sleep();
}

void touchWake() {
  if (!online)
    return;
  chip.wakeup();
  pinMode(TP_INT, INPUT_PULLUP);
}

void touchGetCalibration(float a[6]) {
  memcpy(a, affine, sizeof affine);
}
void touchUseCalibration(const float a[6]) {
  memcpy(affine, a, sizeof affine);
}

void touchSaveCalibration(const float a[6]) {
  touchUseCalibration(a);
  Preferences nvs;
  if (nvs.begin(NVS_NAMESPACE, false))
    nvs.putBytes(NVS_KEY, affine, sizeof affine);
  nvs.end();
}

void touchForgetCalibration() {
  Preferences nvs;
  if (nvs.begin(NVS_NAMESPACE, false))
    nvs.remove(NVS_KEY);
  nvs.end();
  memcpy(affine, FACTORY_AFFINE, sizeof affine);
}

void touchPrintCalibration() {
  Serial.printf("[touch] affine %.5f %.5f %.3f  %.5f %.5f %.3f\n", affine[0], affine[1], affine[2], affine[3],
                affine[4], affine[5]);
}

#endif
