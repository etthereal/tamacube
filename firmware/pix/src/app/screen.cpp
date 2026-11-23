#include "screen.h"

#include <TamaBoard.h>
#include <board_panel.h>
#include <driver/spi_master.h>

#include "core.h"
#include "input.h"
#include "survey.h"
#include "ui.h"

constexpr int PICTURE_SIZE = PIX_PICTURE_W;
constexpr int SCALE = SCREEN_SCALE;
constexpr int LCD_PX = SCREEN_PICTURE_PX;
constexpr int LCD_X0 = SCREEN_PICTURE_X0;
constexpr int LCD_Y0 = SCREEN_PICTURE_Y0;
constexpr int BAND_SRC = 4;  // toy rows per DMA band (12 panel rows: DMA-capable internal RAM is scarce)
constexpr int BAND_DST = BAND_SRC * SCALE;
constexpr int BANDS = PICTURE_SIZE / BAND_SRC;
constexpr int BANDS_PER_INPUT_POLL = 8;
constexpr int STRIP_H = LCD_Y0;  // the frame above and below the picture: 48 rows each
constexpr int BOTTOM_STRIP_Y = LCD_Y0 + LCD_PX;
constexpr int32_t PANEL_BUS_HZ = 80000000;
constexpr uint8_t BOOT_BRIGHTNESS = 160;
constexpr int64_t FRAME_US = 26000;  // the toy has 75 frames a second and its game draws on every second one: 38 passes a second here
constexpr int64_t INPUT_POLL_US = 10000;
constexpr size_t STATUS_BYTES = 64;
constexpr uint16_t COLOUR_PILL = uiRgb(44, 40, 70), COLOUR_PILL_LIT = uiRgb(110, 84, 214), COLOUR_TEXT_DIM = uiRgb(150, 146, 180);

// Shared: the bands go out through their own device on the same bus (as in the Smart app).
static Arduino_DataBus *bus = new Arduino_ESP32QSPI(LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3, true);
Arduino_CO5300 *gfx = new BoardPanel(bus, LCD_RESET, 0, LCD_WIDTH, LCD_HEIGHT, 0, 0, 0, 0);  // keeps the loading screen through a switch

static uint16_t *band;       // DMA band buffer (internal RAM)
static uint16_t *picture;    // the picture being drawn (PSRAM)
static uint16_t *presented;  // the newest picture from the emulation (PSRAM), under pictureMutex
static uint16_t *strip;      // a status strip being drawn, 480 x 48 (PSRAM)
static char *status;         // the top strip's line, under pictureMutex
static SemaphoreHandle_t pictureMutex;
static volatile bool newPicture = false, newStatus = true, menuOpen = false, toyOff = false;
static spi_device_handle_t bandDevice = NULL;

bool screenBegin() {
  pictureMutex = xSemaphoreCreateMutex();
  const bool keep = boardLoadingSurvivedRestart();  // a switch's loading screen is on the panel: it stays (no reset, no clearing)
  if (!gfx->begin(PANEL_BUS_HZ))
    Serial.println("[pix] gfx begin failed");
  boardPanelReleasePins();
  bus->writeC8D8(0x36, boardMadctl());  // the screen direction chosen at first-run setup (in the Tamagotchi app)
  if (!keep) {
    gfx->setBrightness(BOOT_BRIGHTNESS);
    gfx->fillScreen(RGB565_BLACK);
  }
  spi_device_interface_config_t device = {};
  device.command_bits = 8;
  device.address_bits = 24;
  device.clock_speed_hz = PANEL_BUS_HZ;
  device.spics_io_num = -1;  // the library drives the chip select by hand: so do we
  device.flags = SPI_DEVICE_HALFDUPLEX;
  device.queue_size = 1;
  if (spi_bus_add_device(ESP32QSPI_SPI_HOST, &device, &bandDevice) != ESP_OK)
    Serial.println("[pix] no SPI device for the picture");
  band = (uint16_t *)heap_caps_malloc(LCD_PX * BAND_DST * 2, MALLOC_CAP_DMA);
  picture = (uint16_t *)heap_caps_calloc(PICTURE_SIZE * PICTURE_SIZE, 2, MALLOC_CAP_SPIRAM);
  presented = (uint16_t *)heap_caps_calloc(PICTURE_SIZE * PICTURE_SIZE, 2, MALLOC_CAP_SPIRAM);
  strip = (uint16_t *)heap_caps_malloc((size_t)UI_W * STRIP_H * 2, MALLOC_CAP_SPIRAM);
  status = (char *)heap_caps_calloc(1, STATUS_BYTES, MALLOC_CAP_SPIRAM);
  return band && picture && presented && strip && status;
}

void screenMessage(const char *text, int y) {
  gfx->setTextSize(2);  // even: every pixel of a character is a 2 x 2 window at even coordinates
  gfx->setTextColor(0xFFFF);
  gfx->setCursor(24, y & ~1);
  gfx->print(text);
}

void screenPresent(const uint16_t *p) {
  xSemaphoreTake(pictureMutex, portMAX_DELAY);
  memcpy(presented, p, PICTURE_SIZE * PICTURE_SIZE * 2);
  newPicture = true;
  xSemaphoreGive(pictureMutex);
}

static volatile uint32_t picturesDrawn = 0, drawUsSum = 0, drawUsMax = 0;

ScreenDrawStats screenTakeDrawStats() {
  const ScreenDrawStats s = {picturesDrawn, drawUsSum, drawUsMax};
  picturesDrawn = drawUsSum = drawUsMax = 0;  // a few counts may be lost to the renderer meanwhile: these are statistics
  return s;
}

// A picture is wanted only when the display task will draw it at its next pass: not while the last one waits, the menu has the panel or
// the toy is off, and not earlier than one toy frame before that pass (a picture made sooner would only be older when it is drawn).
constexpr int64_t PICTURE_LEAD_US = 17000;
static volatile int64_t nextDrawUs = 0;

bool screenWantsPicture() {
  return !newPicture && !menuOpen && !toyOff && esp_timer_get_time() >= nextDrawUs - PICTURE_LEAD_US;
}

void screenSetToyOff(bool off) {
  toyOff = off;
}

void screenSetStatus(const char *text) {
  xSemaphoreTake(pictureMutex, portMAX_DELAY);
  strlcpy(status, text, STATUS_BYTES);
  newStatus = true;
  xSemaphoreGive(pictureMutex);
}

void screenSetMenuOpen(bool open) {
  menuOpen = open;
}
bool screenMenuOpen() {
  return menuOpen;
}
const uint16_t *screenPicture() {
  return picture;
}
uint16_t *screenBand() {
  return band;
}

static volatile bool dotsOn = false;
void screenSetColourDots(bool on) {
  dotsOn = on;
}
bool screenColourDots() {
  return dotsOn;
}
int screenDotAt(int x, int y) {
  if (y < DOT_Y - DOT_RADIUS - 10 || y > DOT_Y + DOT_RADIUS + 10)
    return -1;
  for (int i = 0; i < DOT_COUNT; i++) {
    if (x >= screenDotX(i) - DOT_PITCH / 2 && x < screenDotX(i) + DOT_PITCH / 2)
      return i;
  }
  return -1;
}

// The dots' part of one band of the picture, painted into the band buffer after the picture's rows: the colour, a white ring and a
// dark edge round it so that every dot shows on any picture.
static bool bandHasDots(int g) {
  const int y0 = LCD_Y0 + g * BAND_DST;
  return y0 + BAND_DST > DOT_Y - DOT_RADIUS && y0 <= DOT_Y + DOT_RADIUS;
}
static void paintDots(int g) {
  static const uint16_t COLOURS[DOT_COUNT] = {uiRgb(237, 28, 36), uiRgb(255, 242, 0), uiRgb(63, 72, 204), uiRgb(255, 255, 255), uiRgb(0, 0, 0)};
  const uint16_t edge = uiRgb(40, 40, 48), ring = uiRgb(255, 255, 255);
  const int y0 = LCD_Y0 + g * BAND_DST;
  for (int k = 0; k < BAND_DST; k++) {
    const int dy = y0 + k - DOT_Y;
    if (dy < -DOT_RADIUS || dy > DOT_RADIUS)
      continue;
    uint16_t *row = band + (size_t)k * LCD_PX;
    for (int i = 0; i < DOT_COUNT; i++) {
      const int cx = screenDotX(i) - LCD_X0;
      for (int dx = -DOT_RADIUS; dx <= DOT_RADIUS; dx++) {
        const int d2 = dx * dx + dy * dy;
        if (d2 > DOT_RADIUS * DOT_RADIUS)
          continue;
        const uint16_t c = d2 > (DOT_RADIUS - 2) * (DOT_RADIUS - 2) ? edge : d2 > (DOT_RADIUS - 5) * (DOT_RADIUS - 5) ? ring : COLOURS[i];
        row[cx + dx] = (uint16_t)(c << 8 | c >> 8);
      }
    }
  }
}

// One DMA transfer per band, as in the Smart app: the library's writePixels() is five times slower.
static void sendBand(int y) {
  gfx->startWrite();
  gfx->writeAddrWindow(LCD_X0, y, LCD_PX, BAND_DST);
  gfx->endWrite();
  spi_transaction_t t = {};
  t.flags = SPI_TRANS_MODE_QIO;
  t.cmd = 0x32;       // quad pixel write
  t.addr = 0x003c00;  // to the panel's RAM (its command 0x2c)
  t.tx_buffer = band;
  t.length = LCD_PX * BAND_DST * 16;
  spi_device_acquire_bus(bandDevice, portMAX_DELAY);
  digitalWrite(LCD_CS, LOW);
  spi_device_polling_transmit(bandDevice, &t);
  digitalWrite(LCD_CS, HIGH);
  spi_device_release_bus(bandDevice);
}

static uint32_t bandHashes[BANDS];  // what the panel shows

// Only the bands that changed go to the panel.
static bool dotsDrawn = false;  // the panel shows the dots

static void drawPicture(bool all) {
  const uint16_t *p = picture;
  const bool dots = dotsOn;
  dotsDrawn = dots;
  for (int g = 0; g < BANDS; g++) {
    uint32_t hash = 2166136261u;
    for (int i = 0; i < PICTURE_SIZE * BAND_SRC; i++)
      hash = (hash ^ p[g * PICTURE_SIZE * BAND_SRC + i]) * 16777619u;
    const bool dotsHere = dots && bandHasDots(g);
    if (dotsHere)
      hash ^= 0x5bd1e995u;  // a band with the dots on it is another picture than the same band without
    if (!all && hash == bandHashes[g])
      continue;
    bandHashes[g] = hash;
    for (int r = 0; r < BAND_SRC; r++) {
      uint16_t *dst = band + (size_t)r * SCALE * LCD_PX;
      const uint16_t *src = p + (size_t)(g * BAND_SRC + r) * PICTURE_SIZE;
      for (int x = 0; x < PICTURE_SIZE; x++)
        dst[3 * x] = dst[3 * x + 1] = dst[3 * x + 2] = (uint16_t)(src[x] << 8 | src[x] >> 8);  // the panel wants the high byte first
      memcpy(dst + LCD_PX, dst, LCD_PX * 2);
      memcpy(dst + 2 * LCD_PX, dst, LCD_PX * 2);
    }
    if (dotsHere)
      paintDots(g);
    sendBand(LCD_Y0 + g * BAND_DST);
    if (g % BANDS_PER_INPUT_POLL == BANDS_PER_INPUT_POLL - 1)
      inputPoll();
  }
}

static void pill(int centreX, int y, int w, const char *label, bool lit) {
  uiFillRound(centreX - w / 2, y, w, 30, 12, lit ? COLOUR_PILL_LIT : COLOUR_PILL, 16);
  uiTextCentered(UI_FONT_SMALL, centreX, y + 22, label, lit ? UI_WHITE : COLOUR_TEXT_DIM);
}

// The cell and USB power, read here every 2 s: this task is the only one that talks to the power chip (it reads key B there many
// times a frame, and a second task reading the chip got wrong answers now and then). "On battery" needs two readings in a row that
// say a cell is fitted, at a believable voltage, and USB power absent: a wrong "on battery" would put the chip to sleep on USB.
constexpr int64_t BATTERY_READ_US = 2000000;
static BatteryStatus batteryNow = {};
static volatile bool batteryOn = false;

static void batteryPoll(int64_t now) {
  static int64_t readUs = 0;
  static bool last = false;
  if (readUs && now - readUs < BATTERY_READ_US)
    return;
  readUs = now ? now : 1;
  const BatteryStatus b = pmuReadBattery();
  const bool on = b.present && !b.vbus && b.millivolts > 2500 && b.millivolts < 5000;
  batteryOn = on && last;
  last = on;
  batteryNow = b;
}

bool screenOnBattery() {
  return batteryOn;
}
BatteryStatus screenBattery() {
  return batteryNow;  // for a status line: a reading torn by the other task would only print oddly
}

// The cell in the top strip's right corner (the owner asked for a battery icon there, 15 November, and for it to match the
// Tamagotchi app's): the same meter as firmware/tama/src/app/battery_meter.cpp, at the same place on the panel. The per cent in
// white 5 x 7 digits at double size, then a white battery body with a dark cell, filled as far as the cell is charged: cyan
// with a yellow bolt while it charges, else green from 40%, orange from 20%, red below. "--%" and an empty cell when the gauge
// gives no reading. On the black strip; the black outlines only show where the bolt lies on the fill.
constexpr int METER_X = 324, METER_Y = 8;  // the meter is 112 x 32 from here: its right edge clear of the panel's rounded corner
constexpr uint16_t METER_WHITE = 0xFFFF, METER_BLACK = 0x0000, METER_CHARGING = 0x07FF, METER_GOOD = 0x07E0, METER_LOW = 0xFD20,
                   METER_EMPTY = 0xF800, METER_BOLT = 0xFFE0;
static const uint8_t METER_GLYPHS[12][7] = {
    // 0-9, then '%' and '-'
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, {0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E},
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
    {0x19, 0x1A, 0x02, 0x04, 0x08, 0x0B, 0x13}, {0x00, 0x00, 0x00, 0x0E, 0x00, 0x00, 0x00}};
static const uint8_t METER_BOLT_ROWS[7] = {0x06, 0x0C, 0x18, 0x3E, 0x0C, 0x18, 0x30};

static void meterRect(int x0, int y0, int x1, int y1, uint16_t colour) {  // in the meter's own coordinates, as the Tamagotchi app's
  uiFillRect(METER_X + x0, METER_Y + y0, x1 - x0, y1 - y0, colour);
}

// One 2 x 2 dot per set bit of a glyph row. Pass 0 draws each dot's black outline, pass 1 the dot itself on top.
static void meterBits(const uint8_t *rows, int width, int originX, int originY, uint16_t colour, int pass) {
  for (int r = 0; r < 7; r++) {
    for (int c = 0; c < width; c++) {
      if (!(rows[r] & (1 << (width - 1 - c))))
        continue;
      const int x = originX + c * 2, y = originY + r * 2;
      if (pass == 0)
        meterRect(x - 1, y - 1, x + 3, y + 3, METER_BLACK);
      else
        meterRect(x, y, x + 2, y + 2, colour);
    }
  }
}

static int batteryShownKey() {  // changes when the meter would look different
  const BatteryStatus b = batteryNow;
  return !b.present || b.percent < 0 ? -1 : b.percent | (b.charging ? 0x100 : 0);
}

static void drawBattery() {
  const BatteryStatus b = batteryNow;
  const bool known = b.present && b.percent >= 0;
  char text[8];
  if (known)
    snprintf(text, sizeof text, "%d%%", (int)b.percent);
  else
    strcpy(text, "--%");
  const int n = strlen(text), originX = 58 - n * 12 + 1;
  for (int pass = 0; pass < 2; pass++) {
    for (int k = 0; k < n; k++) {
      const int glyph = text[k] == '%' ? 10 : text[k] == '-' ? 11 : text[k] - '0';
      meterBits(METER_GLYPHS[glyph], 5, originX + k * 12, 9, METER_WHITE, pass);
    }
  }
  const uint16_t fill = b.charging ? METER_CHARGING : b.percent >= 40 ? METER_GOOD : b.percent >= 20 ? METER_LOW : METER_EMPTY;
  meterRect(62, 6, 102, 26, METER_WHITE);  // white body and nub
  meterRect(102, 12, 108, 20, METER_WHITE);
  meterRect(65, 9, 99, 23, METER_BLACK);  // dark cell
  int fillWidth = known ? 32 * b.percent / 100 : 0;
  if (known && b.percent > 0 && fillWidth < 2)
    fillWidth = 2;
  if (fillWidth > 0)
    meterRect(66, 10, 66 + fillWidth, 22, fill);
  if (known && b.charging) {
    for (int pass = 0; pass < 2; pass++)
      meterBits(METER_BOLT_ROWS, 7, 77, 9, METER_BOLT, pass);
  }
}

// The top strip: the status line, or while the shutter (key C) is held a lit "Shutter"; the cell in its right corner.
static void drawTopStrip(unsigned mask) {
  char line[STATUS_BYTES];
  xSemaphoreTake(pictureMutex, portMAX_DELAY);
  strlcpy(line, status, sizeof line);
  xSemaphoreGive(pictureMutex);
  uiSetTarget(strip, STRIP_H);
  memset(strip, 0, (size_t)UI_W * STRIP_H * 2);
  if (mask & PIX_KEY_SHUTTER)
    pill(240, 12, 160, "Shutter (key C)", true);
  else
    uiTextCentered(UI_FONT_SMALL, 240, 32, line, UI_DIM);
  drawBattery();
  uiPushAt(strip, 0, STRIP_H);
}

// The bottom strip: A, B, C, each under the third of the panel that is its touch zone.
static void drawBottomStrip(unsigned mask) {
  uiSetTarget(strip, STRIP_H);
  memset(strip, 0, (size_t)UI_W * STRIP_H * 2);
  static const char *const LABELS[3] = {"A", "B", "C"};
  for (int i = 0; i < 3; i++)
    pill(LCD_WIDTH / 6 + i * LCD_WIDTH / 3, 6, 96, LABELS[i], (mask & (PIX_KEY_A << i)) != 0);
  uiPushAt(strip, BOTTOM_STRIP_Y, STRIP_H);
}

static volatile int jobWanted = 0;

static void rendererTask(void *) {
  bool panelCurrent = false;  // the panel shows the picture in bandHashes and the strips for stripsMask
  bool panelDark = false;     // displayOff() while the toy is switched off
  unsigned stripsMask = 0;
  int stripsBattery = -2;  // the cell as the top strip shows it
  for (;;) {
    const int64_t t0 = esp_timer_get_time();
    nextDrawUs = t0 + FRAME_US;
    inputPoll();
    batteryPoll(t0);
    if (jobWanted) {  // survey.h: the chips' settings, or the power survey (which needs the toy off and the panel dark, and leaves them so)
      if (jobWanted != SURVEY_RUN || (toyOff && panelDark && !menuOpen))
        surveyJob(jobWanted);
      else
        surveyRefused();
      jobWanted = 0;
      continue;
    }
    if (menuOpen) {
      panelCurrent = false;  // the menu drew over everything
      if (panelDark) {       // the menu needs the panel lit
        gfx->displayOn();
        panelDark = false;
      }
    } else if (toyOff) {
      if (!panelDark) {
        gfx->fillScreen(RGB565_BLACK);  // nothing of the last picture is left when it comes on again
        gfx->displayOff();
        panelDark = true;
        panelCurrent = false;
      }
      inputTouchOn(false);  // the keys wake the toy, the glass does not: the touch chip sleeps until it is on again
      newPicture = false;  // pictures of a switched-off toy are black anyway
    } else {
      inputTouchOn(true);
      if (panelDark) {
        gfx->displayOn();
        panelDark = false;
      }
      bool fresh = false;
      if (newPicture) {
        xSemaphoreTake(pictureMutex, portMAX_DELAY);
        memcpy(picture, presented, PICTURE_SIZE * PICTURE_SIZE * 2);
        newPicture = false;
        xSemaphoreGive(pictureMutex);
        fresh = true;
      }
      if (fresh || !panelCurrent || dotsDrawn != dotsOn) {
        const int64_t d0 = esp_timer_get_time();
        drawPicture(!panelCurrent);
        const uint32_t us = (uint32_t)(esp_timer_get_time() - d0);
        picturesDrawn = picturesDrawn + 1;
        drawUsSum = drawUsSum + us;
        if (us > drawUsMax)
          drawUsMax = us;
      }
      const unsigned mask = inputMask();
      const int cell = batteryShownKey();
      if (!panelCurrent || newStatus || ((mask ^ stripsMask) & PIX_KEY_SHUTTER) || cell != stripsBattery) {
        newStatus = false;
        stripsBattery = cell;
        drawTopStrip(mask);
      }
      if (!panelCurrent || ((mask ^ stripsMask) & (PIX_KEY_A | PIX_KEY_B | PIX_KEY_C)))
        drawBottomStrip(mask);
      stripsMask = mask;
      panelCurrent = true;
    }
    int64_t left = FRAME_US - (esp_timer_get_time() - t0);
    do {  // input is read through the wait too, and at once when screenPollNow() asks
      ulTaskNotifyTake(pdTRUE, left >= INPUT_POLL_US ? pdMS_TO_TICKS(INPUT_POLL_US / 1000) : 1);
      inputPoll();
      left = FRAME_US - (esp_timer_get_time() - t0);
    } while (left > 0);
  }
}

static TaskHandle_t rendererHandle = NULL;

void screenStartTask() {
  xTaskCreatePinnedToCore(rendererTask, "gfx", 8192, NULL, 1, &rendererHandle, 0);  // 8 KB since the survey: it wakes the sound chip from here
}

void screenPollNow() {
  if (rendererHandle)
    xTaskNotifyGive(rendererHandle);
}

void screenRunJob(int job) {
  if (!rendererHandle)
    return;
  jobWanted = job;
  screenPollNow();
  while (jobWanted)
    delay(10);
}
