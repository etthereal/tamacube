#include "screen.h"

#include <TamaBoard.h>
#include <board_panel.h>
#include <driver/spi_master.h>

#include "../core/smart_if.h"
#include "input.h"

constexpr int PICTURE_SIZE = 128;
constexpr int SCALE = 3;
constexpr int LCD_PX = PICTURE_SIZE * SCALE;
constexpr int LCD_X0 = (LCD_WIDTH - LCD_PX) / 2;
constexpr int LCD_Y0 = (LCD_HEIGHT - LCD_PX) / 2;
constexpr int BAND_SRC = 4;
constexpr int BAND_DST = BAND_SRC * SCALE;
constexpr int BANDS = PICTURE_SIZE / BAND_SRC;
constexpr int BANDS_PER_INPUT_POLL = 8;
constexpr int32_t PANEL_BUS_HZ = 80000000;
constexpr uint8_t BOOT_BRIGHTNESS = 160;
constexpr int64_t INPUT_POLL_US = 10000;
constexpr uint32_t CAPTURE_TIMEOUT_MS = 300, ASLEEP_POLL_MS = 20;

// Shared: the bands go out through their own device on the same bus.
static Arduino_DataBus *bus = new Arduino_ESP32QSPI(LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3, true);
Arduino_CO5300 *gfx = new BoardPanel(bus, LCD_RESET, 0, LCD_WIDTH, LCD_HEIGHT, 0, 0, 0, 0);  // keeps the loading screen through a switch

static uint16_t *band;     // DMA band buffer (internal RAM)
static uint16_t *picture;  // the 128 x 128 picture (PSRAM)
static uint16_t *volatile captureOut = NULL;
static volatile bool menuOpen = false, skipUnchanged = true, asleep = false, asleepDone = false;
static volatile int64_t frameUs = 50000;  // making a picture competes with the emulation for PSRAM: more often than this costs speed
static volatile uint32_t renderUs = 0, pictureUs = 0, frames = 0, drawn = 0;
constexpr int64_t SNAP_WAIT_US = 40000;  // longer than a frame interrupt's 29 ms: past it, draw the live picture ...
constexpr int64_t SNAP_SLOW_WAIT_US = 1000000;  // ... unless the game is running, only slowly (a card download): then wait this long at most
constexpr uint32_t CARD_READ_SHOWN_MS = 700;  // "Reading the card" stays this long after the game's last read
static volatile bool frameSnapshot = true;  // draw from the copy taken at a frame interrupt (makePicture)
static volatile uint32_t snapWaitUs = 0, snapMisses = 0;
static TaskHandle_t task = NULL;
static spi_device_handle_t bandDevice = NULL;

// The emulator renders the picture for this task and, for the camera, on the emulation's core: they must not overlap.
static SemaphoreHandle_t renderMutex;
static void renderLock(int take) {
  if (take)
    xSemaphoreTake(renderMutex, portMAX_DELAY);
  else
    xSemaphoreGive(renderMutex);
}

bool screenBegin() {
  renderMutex = xSemaphoreCreateMutex();
  sm_set_render_lock(renderLock);
  const bool keep = boardLoadingSurvivedRestart();  // a switch's loading screen is on the panel: it stays (no reset, no clearing)
  if (!gfx->begin(PANEL_BUS_HZ))
    Serial.println("[smart] gfx begin failed");
  boardPanelReleasePins();
  bus->writeC8D8(0x36, boardMadctl());  // the screen direction chosen at first-run setup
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
    Serial.println("[smart] no SPI device for the picture");
  band = (uint16_t *)heap_caps_malloc(LCD_PX * BAND_DST * 2, MALLOC_CAP_DMA);
  picture = (uint16_t *)heap_caps_malloc(PICTURE_SIZE * PICTURE_SIZE * 2, MALLOC_CAP_SPIRAM);
  return band && picture;
}

void screenMessage(const char *text) {
  gfx->setTextSize(3);
  gfx->setCursor(20, 200);
  gfx->print(text);
}

// The picture on the panel, not a new one: the renderer owns the picture generator's buffers, so a second caller would corrupt both.
void screenCapturePicture(uint16_t *out) {
  captureOut = out;
  const uint32_t t0 = millis();
  while (captureOut && millis() - t0 < CAPTURE_TIMEOUT_MS)
    delay(1);
  if (captureOut) {  // the renderer is off the panel (a menu is open): the last picture will do
    captureOut = NULL;
    memcpy(out, picture, PICTURE_SIZE * PICTURE_SIZE * 2);
  }
}
void screenSetPace(uint32_t frameMs, bool skipIfUnchanged) {
  frameUs = (int64_t)frameMs * 1000;
  skipUnchanged = skipIfUnchanged;
}
bool screenInPicture(int x, int y) {
  return x >= LCD_X0 && x < LCD_X0 + LCD_PX && y >= LCD_Y0 && y < LCD_Y0 + LCD_PX;
}
void screenSetMenuOpen(bool open) {
  menuOpen = open;
}
bool screenMenuOpen() {
  return menuOpen;
}
void screenSetAsleep(bool now) {
  asleep = now;
  if (!now)
    asleepDone = false;
}
bool screenAsleepDone() {
  return asleepDone;
}
ScreenStats screenStats() {
  return {frames, drawn, renderUs, pictureUs, snapWaitUs, snapMisses};
}
void screenSetFrameSnapshot(bool on) {
  frameSnapshot = on;
}
bool screenFrameSnapshot() {
  return frameSnapshot;
}
uint16_t *screenBand() {
  return band;
}
const uint16_t *screenPicture() {
  return picture;
}
TaskHandle_t screenTask() {
  return task;
}

// One DMA transfer per band. The library's writePixels() cuts a frame into 150 pieces and byte-swaps each by hand: 41 ms a frame, of which the bus needs 8.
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

// Only the bands that changed go to the panel: the bus is the slowest part of a frame, and a menu's picture mostly stands still.
static bool hashBands(uint32_t *hashes, bool *black) {
  uint32_t any = 0;
  bool changed = false;
  const uint16_t *p = picture;
  for (int g = 0; g < BANDS; g++) {
    uint32_t hash = 2166136261u;
    for (int i = 0; i < PICTURE_SIZE * BAND_SRC; i++) {
      any |= *p;
      hash = (hash ^ *p++) * 16777619u;
    }
    hashes[g] = hash;
    changed |= hash != bandHashes[g];
  }
  *black = !any;
  return changed;
}

static void drawBands(const uint32_t *hashes, bool all) {
  for (int g = 0; g < BANDS; g++) {
    if (!all && hashes[g] == bandHashes[g])
      continue;
    bandHashes[g] = hashes[g];
    for (int r = 0; r < BAND_SRC; r++) {
      uint16_t *dst = band + (size_t)r * SCALE * LCD_PX;
      const uint16_t *src = picture + (size_t)(g * BAND_SRC + r) * PICTURE_SIZE;
      for (int x = 0; x < PICTURE_SIZE; x++)
        dst[3 * x] = dst[3 * x + 1] = dst[3 * x + 2] = (uint16_t)(src[x] << 8 | src[x] >> 8);  // the panel wants the high byte first
      memcpy(dst + LCD_PX, dst, LCD_PX * 2);
      memcpy(dst + 2 * LCD_PX, dst, LCD_PX * 2);
    }
    sendBand(LCD_Y0 + g * BAND_DST);
    if (g % BANDS_PER_INPUT_POLL == BANDS_PER_INPUT_POLL - 1)
      inputPoll();
  }
}

// The picture as the game had it at its last frame interrupt. Drawn from live memory, it could catch the game half-way through its frame
// update (a sprite written, its palette not yet): black lines that stayed until that part of the picture changed. The copy is taken on the
// game's core when it next raises the frame interrupt (every 29 ms); input is read while waiting. With no frame interrupt in time (the
// game stopped or restarting) or no memory for the copy, the live picture is drawn as before.
static void makePicture() {
  snapWaitUs = 0;
  if (frameSnapshot && sm_frame_snap_request()) {
    const int64_t t0 = esp_timer_get_time();
    int64_t deadline = t0 + SNAP_WAIT_US;
    uint64_t cyclesSeen = sm_cycles();
    while (!sm_frame_snap_ready()) {
      const int64_t now = esp_timer_get_time();
      if (now >= deadline) {
        // No frame interrupt in time. While the game's clock still moves it is only slow (a card download runs at a fraction of real
        // time): the live picture would be one caught mid-update, often black. Keep the one on the panel and wait on.
        const uint64_t cycles = sm_cycles();
        if (cycles == cyclesSeen || now - t0 >= SNAP_SLOW_WAIT_US)
          break;
        cyclesSeen = cycles;
        deadline = now + SNAP_WAIT_US;
      }
      vTaskDelay(1);
      inputPoll();
    }
    snapWaitUs = (uint32_t)(esp_timer_get_time() - t0);
    if (sm_frame_snap_ready()) {
      sm_picture565_snap(picture);
      return;
    }
    snapMisses++;
  }
  sm_picture565(picture);
}

// The game reads a whole TamaSma Card with its picture black before it asks "MAX 3 USES" (a few seconds here). So that the board does not
// look dead: true while the picture is black and the game has read from the card within the last moment.
static bool cardReadGoingOn(bool black) {
  static uint32_t lastReads = 0, lastReadMs = 0;
  uint32_t stats[2];
  sm_card_stats(stats);
  const uint32_t ms = millis();
  if (stats[0] != lastReads) {
    lastReads = stats[0];
    lastReadMs = ms ? ms : 1;
  }
  return black && lastReadMs && sm_card_in() && ms - lastReadMs < CARD_READ_SHOWN_MS;
}

static void rendererTask(void *) {
  bool panelCurrent = false;  // the panel shows the picture in bandHashes
  bool captionShown = false;  // "Reading the card" is on the panel, over the black picture
  static uint32_t hashes[BANDS];
  for (;;) {
    if (asleep) {  // the panel goes dark and this task keeps off the buses, so the chip can nap at any moment
      if (!asleepDone) {
        gfx->displayOff();
        panelCurrent = false;
        asleepDone = true;
      }
      vTaskDelay(pdMS_TO_TICKS(ASLEEP_POLL_MS));
      if (asleep)
        continue;
      gfx->displayOn();
    }
    const int64_t t0 = esp_timer_get_time();
    inputPoll();
    if (menuOpen) {
      panelCurrent = false;  // the menu drew over everything
      captionShown = false;
    } else {
      makePicture();
      const int64_t t1 = esp_timer_get_time();
      pictureUs = (uint32_t)(t1 - t0) - snapWaitUs;
      frames++;
      bool black;
      const bool changed = hashBands(hashes, &black);
      if (!panelCurrent || changed || !skipUnchanged) {
        drawBands(hashes, !panelCurrent || !skipUnchanged);
        panelCurrent = true;
        renderUs = (uint32_t)(esp_timer_get_time() - t0);
        drawn++;
      }
      const bool caption = cardReadGoingOn(black);
      if (caption && !captionShown) {
        gfx->setTextSize(3);
        gfx->setTextColor(0xFFFF);
        gfx->setCursor(LCD_X0 + 21, LCD_Y0 + LCD_PX / 2 - 12);
        gfx->print("Reading the card...");
      } else if (!caption && captionShown) {
        gfx->fillRect(LCD_X0, LCD_Y0 + LCD_PX / 2 - 16, LCD_PX, 36, RGB565_BLACK);
        panelCurrent = false;  // the next picture is drawn whole
      }
      captionShown = caption;
      if (captureOut) {
        memcpy(captureOut, picture, PICTURE_SIZE * PICTURE_SIZE * 2);
        captureOut = NULL;
      }
    }
    int64_t left = frameUs - (esp_timer_get_time() - t0);
    do {  // input is read through the wait too: a frame is not drawn when nothing changed
      vTaskDelay(left >= INPUT_POLL_US ? pdMS_TO_TICKS(INPUT_POLL_US / 1000) : 1);
      inputPoll();
      left = frameUs - (esp_timer_get_time() - t0);
    } while (left > 0);
  }
}

void screenStartTask() {
  xTaskCreatePinnedToCore(rendererTask, "gfx", 6144, NULL, 1, &task, 0);
}
