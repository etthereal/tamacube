#include "TamaBoard.h"

#include <Preferences.h>
#include <Wire.h>
#include <driver/gpio.h>
#include <soc/gpio_struct.h>

#if defined(TAMA_BOARD_LCD154)
#include <driver/usb_serial_jtag.h>
#endif

#include "es8311/es8311.h"

#if defined(TAMA_BOARD_LCD154)

// ---- Waveshare ESP32-S3-Touch-LCD-1.54: power latch, ADC x3 battery, direct GPIO keys, I2C for ES8311/touch/RTC -----
namespace {
uint16_t readBatteryMv() {
  uint32_t sum = 0;
  for (int i = 0; i < 8; i++)
    sum += analogReadMilliVolts(PIN_BATTERY_ADC);
  return (uint16_t)((sum / 8) * 3);
}

int pctFromMv(int mv) {
  static const int T[][2] = {{3300, 0},  {3500, 5},  {3600, 10}, {3700, 25}, {3750, 40},
                             {3800, 55}, {3900, 70}, {4000, 82}, {4100, 92}, {4180, 100}};
  if (mv <= T[0][0])
    return 0;
  for (unsigned i = 1; i < sizeof(T) / sizeof(T[0]); i++) {
    if (mv < T[i][0])
      return T[i - 1][1] + (mv - T[i - 1][0]) * (T[i][1] - T[i - 1][1]) / (T[i][0] - T[i - 1][0]);
  }
  return 100;
}

bool lcd154UsbPower() {
  return digitalRead(PIN_CHARGE_STAT) == LOW || usb_serial_jtag_is_connected();
}
}  // namespace

uint8_t pmuRead(uint8_t reg) {
  if (reg == 0x00) {
    const bool present = readBatteryMv() >= 2000;
    const bool vbus = lcd154UsbPower();
    return (uint8_t)((present ? 0x08 : 0x00) | (vbus ? 0x20 : 0x00));
  }
  if (reg == 0x01)
    return digitalRead(PIN_CHARGE_STAT) == LOW ? 0x20 : 0x00;
  return 0;
}

void pmuWrite(uint8_t, uint8_t) {}

BatteryStatus pmuReadBattery() {
  static int lastPct = -1;
  const uint16_t mv = readBatteryMv();
  const bool charging = digitalRead(PIN_CHARGE_STAT) == LOW;
  const bool present = mv >= 2000;

  BatteryStatus b;
  b.present = present;
  b.charging = charging;
  b.vbus = charging || usb_serial_jtag_is_connected();
  b.millivolts = mv;
  if (!present) {
    b.percent = -1;
    lastPct = -1;
  } else {
    const int p = pctFromMv(charging ? (int)mv - 120 : (int)mv);
    if (lastPct < 0 || charging)
      lastPct = p;
    else if (p < lastPct)
      lastPct = (lastPct * 3 + p) / 4;
    b.percent = (int8_t)constrain(lastPct, 0, 100);
  }
  return b;
}

void pmuReadPowerReasons(uint8_t *on, uint8_t *off) {
  *on = 0;
  *off = 0;
}

void pmuSoftOff() {
  gpio_hold_dis((gpio_num_t)PIN_POWER_LATCH);
  digitalWrite(PIN_POWER_LATCH, LOW);
}

bool boardKeysNoInterrupt() {
  bool left = false;
  for (const int pin : {PIN_BTN_A, PIN_BTN_B, PIN_BTN_C}) {
    if (GPIO.pin[pin].int_type || GPIO.pin[pin].int_ena)
      left = true;
    gpio_intr_disable((gpio_num_t)pin);
    gpio_set_intr_type((gpio_num_t)pin, GPIO_INTR_DISABLE);
  }
  return left;
}

void boardKeyPinState(int *typeA, int *enableA, int *typeC, int *enableC) {
  *typeA = GPIO.pin[PIN_BTN_A].int_type;
  *enableA = GPIO.pin[PIN_BTN_A].int_ena;
  *typeC = GPIO.pin[PIN_BTN_C].int_type;
  *enableC = GPIO.pin[PIN_BTN_C].int_ena;
}

void boardBegin() {
  // Mantener alimentación activa en batería incluso en light sleep
  gpio_hold_dis((gpio_num_t)PIN_POWER_LATCH);
  pinMode(PIN_POWER_LATCH, OUTPUT);
  digitalWrite(PIN_POWER_LATCH, HIGH);
  gpio_hold_en((gpio_num_t)PIN_POWER_LATCH);

  boardKeysNoInterrupt();
  Wire.begin(IIC_SDA, IIC_SCL);
  Wire.setClock(400000);
  for (uint8_t addr = 1; addr < 127; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0)
      Serial.printf("[i2c] device at 0x%02x\n", addr);
  }
  analogReadResolution(12);
  analogSetPinAttenuation(PIN_BATTERY_ADC, ADC_11db);
  pinMode(PIN_CHARGE_STAT, INPUT_PULLUP);
  pinMode(PIN_BTN_A, INPUT_PULLUP);
  pinMode(PIN_BTN_B, INPUT_PULLUP);
  pinMode(PIN_BTN_C, INPUT_PULLUP);
}

RawKeys boardReadKeys() {
  RawKeys k;
  k.a = digitalRead(PIN_BTN_A) == LOW;
  k.b = digitalRead(PIN_BTN_B) == LOW;
  k.c = digitalRead(PIN_BTN_C) == LOW;
  return k;
}

void boardMicOff() {}  // esta placa no tiene chip de micrófono ES7210

#elif !defined(TAMA_BOARD_DEVKIT)

// ---- AXP2101 registers used here ----------------------------------------------------------------------------------
namespace {
constexpr uint8_t REG_STATUS1 = 0x00;        // bit 3 battery present, bit 5 VBUS good
constexpr uint8_t REG_STATUS2 = 0x01;        // bits 7:5 charge state (1 = charging)
constexpr uint8_t REG_POWER_ON_REASON = 0x20, REG_POWER_OFF_REASON = 0x21;
constexpr uint8_t REG_COMMON_CONFIG = 0x10;  // bit 0 = soft power off
constexpr uint8_t REG_ADC_ENABLE = 0x30;     // bit 0 = battery voltage ADC
constexpr uint8_t REG_IRQ_ENABLE2 = 0x42;    // bits 1:0 = power key press / release interrupts
constexpr uint8_t REG_IRQ_STATUS2 = 0x49;    // bit 1 = key pressed, bit 0 = key released
constexpr uint8_t REG_VBAT_HIGH = 0x34;
constexpr uint8_t REG_VBAT_LOW = 0x35;
constexpr uint8_t REG_GAUGE_PERCENT = 0xA4;

constexpr uint32_t KEY_POLL_US = 20000;
}  // namespace

uint8_t pmuRead(uint8_t reg) {
  Wire.beginTransmission(PMU_I2C_ADDRESS);
  Wire.write(reg);
  Wire.endTransmission(false);
  Wire.requestFrom((uint8_t)PMU_I2C_ADDRESS, (uint8_t)1);
  return Wire.available() ? Wire.read() : 0;
}

void pmuWrite(uint8_t reg, uint8_t value) {
  Wire.beginTransmission(PMU_I2C_ADDRESS);
  Wire.write(reg);
  Wire.write(value);
  Wire.endTransmission();
}

BatteryStatus pmuReadBattery() {
  const uint8_t s1 = pmuRead(REG_STATUS1), s2 = pmuRead(REG_STATUS2), percent = pmuRead(REG_GAUGE_PERCENT);
  BatteryStatus b;
  b.present = (s1 & 0x08) != 0;
  b.vbus = (s1 & 0x20) != 0;
  b.charging = (s2 >> 5) == 1;
  b.percent = !b.present ? -1 : (percent > 100 ? 100 : (int8_t)percent);
  b.millivolts = (uint16_t)(((pmuRead(REG_VBAT_HIGH) & 0x1F) << 8) | pmuRead(REG_VBAT_LOW));
  return b;
}

void pmuReadPowerReasons(uint8_t *on, uint8_t *off) {
  *on = pmuRead(REG_POWER_ON_REASON);
  *off = pmuRead(REG_POWER_OFF_REASON);
}

void pmuSoftOff() {
  pmuWrite(REG_COMMON_CONFIG, pmuRead(REG_COMMON_CONFIG) | 0x01);
}

bool boardKeysNoInterrupt() {
  bool left = false;
  for (const int pin : {PIN_BTN_A, PIN_BTN_C}) {
    if (GPIO.pin[pin].int_type || GPIO.pin[pin].int_ena)
      left = true;
    gpio_intr_disable((gpio_num_t)pin);
    gpio_set_intr_type((gpio_num_t)pin, GPIO_INTR_DISABLE);
  }
  return left;
}

void boardKeyPinState(int *typeA, int *enableA, int *typeC, int *enableC) {
  *typeA = GPIO.pin[PIN_BTN_A].int_type;
  *enableA = GPIO.pin[PIN_BTN_A].int_ena;
  *typeC = GPIO.pin[PIN_BTN_C].int_type;
  *enableC = GPIO.pin[PIN_BTN_C].int_ena;
}

void boardBegin() {
  int typeA, enableA, typeC, enableC;
  boardKeyPinState(&typeA, &enableA, &typeC, &enableC);
  if (boardKeysNoInterrupt())
    Serial.printf("[board] key pins had interrupt settings left from before this start (A type %d enable %d, C type %d enable %d): "
                  "cleared\n", typeA, enableA, typeC, enableC);
  Wire.begin(IIC_SDA, IIC_SCL);
  Wire.setClock(400000);
  for (uint8_t addr = 1; addr < 127; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0)
      Serial.printf("[i2c] device at 0x%02x\n", addr);
  }
  pmuWrite(REG_ADC_ENABLE, pmuRead(REG_ADC_ENABLE) | 0x01);
  pmuWrite(REG_IRQ_ENABLE2, pmuRead(REG_IRQ_ENABLE2) | 0x03);
  pmuWrite(REG_IRQ_STATUS2, 0xFF);
  pinMode(PIN_BTN_A, INPUT_PULLUP);
  pinMode(PIN_BTN_C, INPUT_PULLUP);
}

RawKeys boardReadKeys() {
  static bool powerKeyDown = false, tapEnds = false;
  static uint64_t lastPollUs = 0;
  const uint64_t now = esp_timer_get_time();
  if (now - lastPollUs > KEY_POLL_US) {
    lastPollUs = now;
    if (tapEnds) {
      powerKeyDown = false;
      tapEnds = false;
    }
    const uint8_t flags = pmuRead(REG_IRQ_STATUS2);
    if (flags & 0x03) {
      if ((flags & 0x03) == 0x03 && !powerKeyDown) {
        powerKeyDown = true;
        tapEnds = true;
      } else {
        if (flags & 0x02)
          powerKeyDown = true;
        if (flags & 0x01)
          powerKeyDown = false;
      }
      pmuWrite(REG_IRQ_STATUS2, flags & 0x03);
    }
  }
  RawKeys k;
  k.a = digitalRead(PIN_BTN_A) == LOW;
  k.b = powerKeyDown;
  k.c = digitalRead(PIN_BTN_C) == LOW;
  return k;
}

void boardMicOff() {
  static const uint8_t writes[][2] = {{0x47, 0xFF}, {0x48, 0xFF}, {0x49, 0xFF}, {0x4A, 0xFF},
                                      {0x4B, 0xFF}, {0x4C, 0xFF}, {0x06, 0x07}};
  for (const auto &w : writes) {
    Wire.beginTransmission(ES7210_I2C_ADDRESS);
    Wire.write(w[0]);
    Wire.write(w[1]);
    Wire.endTransmission();
  }
  Wire.beginTransmission(ES7210_I2C_ADDRESS);
  Wire.write(0x06);
  Wire.endTransmission(false);
  Wire.requestFrom((uint8_t)ES7210_I2C_ADDRESS, (uint8_t)1);
  Serial.printf("[mic] ES7210 powered down (reg 0x06 reads %02x, should be 07)\n", Wire.available() ? Wire.read() : -1);
}

#else  // TAMA_BOARD_DEVKIT

uint8_t pmuRead(uint8_t reg) {
  return reg == 0x00 ? 0x20 : 0;
}
void pmuWrite(uint8_t, uint8_t) {}

BatteryStatus pmuReadBattery() {
  BatteryStatus b;
  b.present = false;
  b.charging = false;
  b.vbus = true;
  b.percent = -1;
  b.millivolts = 0;
  return b;
}

void pmuSoftOff() {}

void boardBegin() {
  pinMode(PIN_BTN_A, INPUT_PULLUP);
  pinMode(PIN_BTN_B, INPUT_PULLUP);
  pinMode(PIN_BTN_C, INPUT_PULLUP);
}

RawKeys boardReadKeys() {
  RawKeys k;
  k.a = digitalRead(PIN_BTN_A) == LOW;
  k.b = digitalRead(PIN_BTN_B) == LOW;
  k.c = digitalRead(PIN_BTN_C) == LOW;
  return k;
}

void boardMicOff() {}

bool boardKeysNoInterrupt() {
  bool left = false;
  for (const int pin : {PIN_BTN_A, PIN_BTN_C}) {
    if (GPIO.pin[pin].int_type || GPIO.pin[pin].int_ena)
      left = true;
    gpio_intr_disable((gpio_num_t)pin);
    gpio_set_intr_type((gpio_num_t)pin, GPIO_INTR_DISABLE);
  }
  return left;
}

#endif

// ---- audio: ES8311 codec (AMOLED 2.16 & LCD 1.54) vs piezo (DEVKIT) ------------------------------------------------

#ifndef TAMA_BOARD_DEVKIT

namespace {
constexpr uint32_t AMP_SETTLE_MS = 30;
}  // namespace

static es8311_handle_t codec = NULL;
static uint32_t codecRate = 0;
static uint8_t codecVolume = 0;
static bool codecStandby = false;

static bool codecConfigure() {
  const es8311_clock_config_t clock = {.mclk_inverted = false,
                                       .sclk_inverted = false,
                                       .mclk_from_mclk_pin = true,
                                       .mclk_frequency = (int)(codecRate * 256),
                                       .sample_frequency = (int)codecRate};
  bool ok = es8311_init(codec, &clock, ES8311_RESOLUTION_16, ES8311_RESOLUTION_16) == ESP_OK;
  ok = es8311_sample_frequency_config(codec, clock.mclk_frequency, clock.sample_frequency) == ESP_OK && ok;
  ok = es8311_microphone_config(codec, false) == ESP_OK && ok;
  ok = es8311_voice_volume_set(codec, codecVolume, NULL) == ESP_OK && ok;
  return ok;
}

static bool codecWrite(uint8_t reg, uint8_t value) {
  const uint8_t bytes[2] = {reg, value};
  return i2cWrite(0, ES8311_ADDRESS_0, bytes, sizeof bytes, 1000) == ESP_OK;
}

int boardAudioReadRegisters(uint8_t *out, int count) {
  if (!codec)
    return 0;
  for (int reg = 0; reg < count; reg++) {
    const uint8_t address = (uint8_t)reg;
    size_t got = 0;
    if (i2cWriteReadNonStop(0, ES8311_ADDRESS_0, &address, 1, out + reg, 1, 1000, &got) != ESP_OK || got != 1)
      return reg;
  }
  return count;
}

bool boardAudioStandby() {
  if (!codec || codecStandby)
    return codecStandby;
  pinMode(PA, OUTPUT);
  digitalWrite(PA, LOW);
  static const uint8_t writes[][2] = {{0x32, 0x00}, {0x17, 0x00}, {0x0E, 0xFF}, {0x12, 0x02}, {0x14, 0x00}, {0x0D, 0xFA},
                                      {0x15, 0x00}, {0x37, 0x08}, {0x45, 0x01}, {0x01, 0x00}, {0x0D, 0xFC}};
  bool ok = true;
  for (const auto &w : writes)
    ok = codecWrite(w[0], w[1]) && ok;
  codecStandby = true;
  return ok;
}

bool boardAudioResume() {
  if (!codec || !codecStandby)
    return codec != NULL;
  codecStandby = false;
  const bool pulls = codecWrite(0x45, 0x00);
  return codecConfigure() && pulls;
}

bool boardAudioBegin(I2SClass &i2s, uint32_t rate, uint8_t volume, const char *tag) {
  i2s.setPins(PIN_ES7210_BCLK, PIN_ES7210_LRCK, PIN_ES8311_DOUT, PIN_ES7210_DIN, PIN_ES7210_MCLK);
  if (!i2s.begin(I2S_MODE_STD, rate, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO, I2S_STD_SLOT_BOTH)) {
    Serial.printf("[%s] i2s begin failed\n", tag);
    return false;
  }
  pinMode(PA, OUTPUT);
  digitalWrite(PA, LOW);
  codec = es8311_create(0, ES8311_ADDRESS_0);
  if (!codec) {
    Serial.printf("[%s] es8311 not found\n", tag);
    return false;
  }
  codecRate = rate;
  codecVolume = volume;
  codecStandby = false;
  codecConfigure();
  delay(AMP_SETTLE_MS);
  digitalWrite(PA, HIGH);
  return true;
}

void boardAudioOff() {
  pinMode(PA, OUTPUT);
  digitalWrite(PA, LOW);
}

int boardAudioSetVolume(uint8_t volume) {
  if (!codec)
    return -1;
  codecVolume = volume;
  es8311_voice_volume_set(codec, volume, NULL);
  int now = -1;
  es8311_voice_volume_get(codec, &now);
  return now;
}

#else  // TAMA_BOARD_DEVKIT: piezo

bool boardAudioBegin(I2SClass &i2s, uint32_t rate, uint8_t volume, const char *tag) {
  (void)i2s;
  (void)rate;
  (void)volume;
  if (!ledcAttach(PIN_PIEZO, 2000, 10)) {
    Serial.printf("[%s] LEDC on GPIO %d failed\n", tag, PIN_PIEZO);
    return false;
  }
  ledcWrite(PIN_PIEZO, 0);
  return true;
}

void boardAudioOff() {
  ledcWrite(PIN_PIEZO, 0);
}

#endif

// ---- first-run setup and screen orientation -------------------------------------------------------------------------------

namespace {
constexpr const char *NVS_NAMESPACE = "tama";
constexpr uint8_t MADCTL_DEFAULT = 0x60;  // MV | MX
constexpr uint8_t MADCTL_FLIPPED = 0xA0;  // the same, turned 180 degrees

uint8_t readByte(const char *key, uint8_t fallback) {
  Preferences nvs;
  uint8_t value = fallback;
  if (nvs.begin(NVS_NAMESPACE, true))
    value = nvs.getUChar(key, fallback);
  nvs.end();
  return value;
}

bool hasKey(const char *key) {
  Preferences nvs;
  const bool found = nvs.begin(NVS_NAMESPACE, true) && nvs.isKey(key);
  nvs.end();
  return found;
}

void writeByte(const char *key, uint8_t value) {
  Preferences nvs;
  if (nvs.begin(NVS_NAMESPACE, false))
    nvs.putUChar(key, value);
  nvs.end();
}
}  // namespace

bool boardNeedsFirstRunSetup() {
#if defined(TAMA_BOARD_DEVKIT) || defined(TAMA_BOARD_LCD154)
  return false;
#else
  return readByte("setupdone", 0) == 0 && !hasKey("touchaff");
#endif
}
void boardMarkSetupDone() {
  writeByte("setupdone", 1);
}
bool boardRotationFlipped() {
  return readByte("rotflip", 0) != 0;
}
void boardSaveRotation(bool flipped) {
  writeByte("rotflip", flipped ? 1 : 0);
}
uint8_t boardMadctl() {
  return boardRotationFlipped() ? MADCTL_FLIPPED : MADCTL_DEFAULT;
}
