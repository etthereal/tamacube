// Tamagotchi Pix on the Waveshare ESP32-S3-Touch-AMOLED-2.16: the third app on the chip (app2).
//
// The Pix is a Sonix SNC7320 (an ARM Cortex-M3 class CPU) with an 8 MB flash. Its emulator core is tools/pix/pc_core (checked there
// against the Python machine); tools/build.py copies it into pc_core/ here and builds it through the wrappers in src/core (never edit
// either copy). The toy's flash is /pix_party.bin on the microSD card, read and written back through a page cache (src/app/pixflash);
// its RAM comes from a block of PSRAM (src/app/toyram); the camera sees a picture from /pix_camera (src/app/camera).
//
// On the board: the 128 x 128 picture 3x in the middle of the panel; the touch screen is the toy's three buttons A B C (left, middle,
// right thirds), keys A and B are A and B too, key C is the shutter; hold C alone 1.5 s for the menu (src/app/input.h, menu.h).
// The toy switches itself off about 25 s after the last press: the panel goes dark and any key or touch wakes it, or its clock chip does.
//
// Tasks, as in the Smart app: the core runs in the loop task (core 1), one toy frame per 1/75 s while it keeps up; the renderer, which
// also reads the keys and the touch screen, and the sound task run on core 0. Every pix_* call is made from the loop task.
//
// Memory (8 MB PSRAM; what is taken at start-up, in this order, and why):
//   the machine's state (PixHost.state)  ~272 KB  (150 KB of it the camera scaler's input frame)
//   the toy's RAM                         2.5 MB   640 pages. On the core's checked path at most 310 pages (1.2 MB) existed with
//                                                  pix_drop_cache_ram(1); the rest is margin until long runs are measured
//   the camera picture                    150 KB
//   sound (ring 64 KB, stretcher 35 KB)   ~100 KB
//   the flash cache                       up to 3 MB (768 pages): the 256 pages of main code stay, the rest is shared by the pictures
//                                                  (2.6 MB of them in the flash) and the saves; it takes what is left above the reserve
//   kept free (FLASH_CACHE_RESERVE)       1.4 MB   the menu's canvas (460 KB) and panel copy (200 KB) while the menu is open, the card's
//                                                  file buffers, /pix.sav streaming, the picture copies and what the system takes
// Internal RAM: the interpreter's and the renderer's code (hot.ld puts them into instruction RAM) and their static data; first thing
// in setup(), the toy's 64 KB program RAM (the code it runs most: 87% of the game's fetches), unless less than BOOT_INTERNAL_RESERVE
// would be left (then PSRAM, with a loud log line); then only what must be internal (the display's DMA band, task stacks, the codec's
// and the card's drivers); last at start-up, up to FAST_RAM_INTERNAL_PAGES pages for the toy's fast RAM (its stacks and sprite data),
// as many as fit while 56 KB stay free (toyram.cpp). Everything else the app allocates is in PSRAM. The boot log's [mem] lines show
// each step.
#include <Arduino.h>
#include <Preferences.h>
#include <SD.h>
#include <TamaBoard.h>
#include <board_games.h>
#include <driver/gpio.h>
#include <esp_sleep.h>
#include <sys/time.h>

#include <esp_rom_crc.h>
#include "hal/usb_serial_jtag_ll.h"
#include "src/app/batlog.h"
#include "src/app/survey.h"
#include "src/app/camera.h"
#include "src/app/core.h"
#include "src/app/download.h"
#include "src/app/game.h"
#include "src/app/input.h"
#include "src/app/menu.h"
#include "src/app/pixflash.h"
#include "src/app/profiler.h"
#include "src/app/resume.h"
#include "src/app/screen.h"
#include "src/app/sound.h"
#include "src/app/toyram.h"

SET_LOOP_TASK_STACK_SIZE(16 * 1024);  // the core, the card's file system inside its page callback, and pix_state_load's buffers

Preferences prefs;  // NVS namespace "tama" (shared with the other two apps): the screen direction, touch calibration, "px..." settings

constexpr int TOY_RAM_PAGES = 640;
constexpr int FAST_RAM_INTERNAL_PAGES = 40;  // the core saw about 35 fast-RAM pages in use
constexpr int64_t PICTURE_MIN_US = 26000;   // at most 38 pictures a second: the toy's game draws on every second of its 75 frames
constexpr int FLASH_CACHE_MAX = 768, FLASH_CACHE_MIN = 320;  // at least the 256 pages of main code and some to spare
constexpr size_t FLASH_CACHE_RESERVE = 1400 * 1024;
constexpr size_t PSRAM_AFTER_CACHE = TOY_RAM_PAGES * 4096 + 720 * 1024;  // what start-up takes from PSRAM after the flash cache has
                                                                        // taken its block: the toy's RAM, and 625 KB measured for
                                                                        // the machine state, the pictures and the sound's buffers
constexpr size_t BOOT_INTERNAL_RESERVE = 64 * 1024;  // internal RAM the rest of start-up needs after the program RAM: the display's
                                                     // DMA band and graphics buffers, the screen and sound task stacks, the codec's
                                                     // driver and DMA buffers, the card's file system (about 60 KB by the Smart's
                                                     // [mem] marks, which do the same). The fast-RAM pool is not counted: it only
                                                     // takes what is left above 56 KB at the end, and may get nothing
constexpr int64_t FRAME_US = 1000000 / PIX_FRAME_HZ;
constexpr int64_t LET_TIME_SLIP_US = 250000;  // more than this behind (start-up runs at a fraction of real time): the toy's time slips
constexpr int MIN_TAP_FRAMES = 8;            // a quick tap stays down this many toy frames (107 ms of the toy's time), however slow
constexpr uint32_t WRITE_QUIET_MS = 1500, WRITE_PAGES_PER_PASS = 4;
constexpr uint32_t CLOCK_SAVE_MS = 30000;
constexpr uint64_t STATS_US = 5000000;
constexpr int64_t FIRST_CLOCK_SECONDS = 1794000000;  // a new board's toy clock (early November 2026); the toy's set-up asks for the time
constexpr int AUDIO_CHUNK = 2048;

static uint16_t *picture;   // the core's picture, handed to the renderer (PSRAM)
static int16_t *audio;      // PSRAM
static uint8_t *bootRam;    // the toy's program RAM (PixHost's boot buffer)
static bool running = false, stopped = false, toyWasOn = true;
static int64_t dueUs = 0;          // the wall time the next toy frame is due
static int64_t behindFrames = 0;   // toy time that slipped (busy scenes, or real time that passed while the board was off and the toy
                                   // was too): paid back while the toy is off, by moving its clock on
static uint64_t onFrames = 0, onUs = 0;  // frames run and wall time spent while the toy was on (for the stats)
static void *machineState;               // PixHost.state (PSRAM)
extern "C" uint32_t *pix_pal_mem;        // the core's palette tables (core_board.h PIX_PAL_PTR): PSRAM, 32 KB
static int64_t worstBehindUs = 0;        // the furthest a frame ended behind its time since the last stats (the sound's samples are that late)
static bool bootIsInternal = false;      // where the toy's program RAM went (the stats and the benchmark say)

// ---- timing, for the stats line: where the loop task's time goes ---------------------------------------------------------------
struct Timing {
  uint32_t count = 0, max = 0;
  uint64_t sum = 0;
  void add(uint32_t us) {
    count++;
    sum += us;
    if (us > max)
      max = us;
  }
  uint32_t avg() const {
    return count ? (uint32_t)(sum / count) : 0;
  }
};
// per 5 s: pix_frame (toy on), pix_audio + soundPush, pix_picture565, screenPresent, write-back passes, the gap between loop() passes
static Timing tFrame, tAudio, tPicture, tPresent, tWrite, tGap;
static uint32_t picturesSkippedLate = 0;  // pictures not made because the next frame would have been late
static int64_t pictureCostUs = 20000;     // what a picture costs, kept up to date (a first guess until one is measured)
static int64_t lastPictureUs = 0;

static inline uint32_t usSince(int64_t t0) {
  return (uint32_t)(esp_timer_get_time() - t0);
}

// ---- the toy's clock across restarts --------------------------------------------------------------------------------------------
// The toy's time (pix_clock) and its clock chip (registers, and the offset the owner set) are kept in NVS every 30 s, when the toy
// switches itself off, and before a switch or a power off, as the Smart app keeps its clocks. With them the board's own time in
// microseconds: the ESP32's system time runs on across software restarts and deep sleep (the RTC counter), not across a power cut.
// So after an app switch, a restart or the menu's power off on USB the time that passed is known and the toy's clock moves on by it;
// after a power cut (battery off, the PMU's power off on battery) it is not: the toy's time then stands still for that while, as the
// Smart's does. (The board has no battery-backed clock chip of its own; the system time runs on the chip's internal RC oscillator while
// in deep sleep, a few per cent off.)

static int64_t boardNowUs() {
  timeval tv;
  gettimeofday(&tv, nullptr);
  return (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
}

void clocksSave() {
  if (!running)
    return;
  uint8_t regs[16];
  int64_t offset = 0;
  pix_rtc_get(regs, &offset);
  prefs.putLong64(gameKey("pxclk"), pix_clock());
  prefs.putBytes(gameKey("pxrtcr"), regs, sizeof regs);
  prefs.putLong64(gameKey("pxrtco"), offset);
  prefs.putLong64(gameKey("pxwall"), boardNowUs());
}

// The time to move the toy's clock on by at the start, in toy ticks: none. It was the board's time since clocksSave() where the board
// knew it (an app switch, a restart, the menu's power off on USB: the system time runs on across those), so the time away was made up.
// The owner, 24 November: "while a game is not running, its time should stand still", for every game: the toy comes back at the
// time it was left at, as it already did after a power cut and as the Smart does.
static int64_t ticksSinceSave() {
  return 0;
}

// ---- stopping with a message ----------------------------------------------------------------------------------------------------
static void stopWithMessage(const char *line1, const char *line2) {
  if (stopped)
    return;
  stopped = true;
  boardLoadingForget();
  Serial.printf("[pix] STOPPED: %s %s\n", line1, line2 ? line2 : "");
  screenSetMenuOpen(true);  // the renderer stays off the panel from now on
  delay(80);
  gfx->displayOn();
  gfx->fillScreen(RGB565_BLACK);
  screenMessage(line1, 210);
  if (line2)
    screenMessage(line2, 240);
  screenMessage("Hold C: game list", 290);  // (stoppedCheckLeave)
}

// A stop screen used to have no way out: the keys were not read any more, and after a power cycle the board starts this app again (found
// reading the code, 23 November). Holding C alone, as for the menu, now opens the Tamagotchi app's game list, the one "Game selection"
// shows. Nothing is saved on the way: no toy is running, and the card may be why it stopped.
static void stoppedCheckLeave() {
  static uint32_t heldSince = 0;
  const RawKeys keys = inputKeys();
  if (!keys.c || keys.a || keys.b) {
    heldSince = 0;
    return;
  }
  if (!heldSince) {
    heldSince = millis() | 1;
    return;
  }
  if (millis() - heldSince <= INPUT_MENU_HOLD_MS)
    return;
  heldSince = 0;
  Serial.println("[pix] stopped, C held: to the Tamagotchi app's game list");
  static BoardGame g;  // (zeroed; too big for this task's stack to be worth it)
  g.app = BOARD_APP_TAMA;
  strlcpy(g.path, prefs.getString("sdpath", "").c_str(), sizeof g.path);  // the game that app played last goes on if it is picked
  if (!boardGamesStart(g, prefs)) {
    screenMessage("The Tamagotchi app is not installed", 320);
    return;
  }
  prefs.putBool("pickgame", true);  // its list first (tama.ino), with the Pix as the game it was opened from
  prefs.putBool("frompix", true);
  boardAudioOff();
  delay(100);
  ESP.restart();
}

// ---- start-up ---------------------------------------------------------------------------------------------------------------------
// Internal RAM after each start-up step, so one boot log shows who took what (as the Smart's [mem] lines).
static uint32_t memBefore = 0;
static void memMark(const char *step) {
  const uint32_t now = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  Serial.printf("[mem] %-16s took %6d, internal free %6u (largest %6u)\n", step, (int)(memBefore - now), (unsigned)now,
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  memBefore = now;
}

// The toy's 64 KB program RAM has the first call on internal RAM: on the game's screens most of the toy's instruction fetches come
// from it (87% measured), so in PSRAM it costs more than anything else misplaced. Taken first thing in setup(), while internal RAM is
// one big block, unless less than BOOT_INTERNAL_RESERVE would be left for everything else the board needs internally (then PSRAM, with
// a loud line). The toy's fast-RAM pages only get what is left at the end.
static void takeProgramRam() {
  const size_t freeNow = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) >= PIX_BOOT_BYTES &&
      freeNow >= PIX_BOOT_BYTES + BOOT_INTERNAL_RESERVE)
    bootRam = (uint8_t *)heap_caps_malloc(PIX_BOOT_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  bootIsInternal = bootRam != nullptr;
  if (!bootRam) {
    bootRam = (uint8_t *)heap_caps_malloc(PIX_BOOT_BYTES, MALLOC_CAP_SPIRAM);
    Serial.printf("[pix] !!! PROGRAM RAM IN PSRAM: only %u bytes of internal RAM free at start (largest block %u); the toy will run "
                  "much slower !!!\n",
                  (unsigned)freeNow, (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  }
}

static const char *startCore() {
  if (!bootRam)
    return "No memory for the toy's program RAM";
  Serial.printf("[pix] program RAM in %s RAM; CPU %u MHz\n", bootIsInternal ? "internal" : "PSRAM", (unsigned)getCpuFrequencyMhz());
  toyRamAddInternal(FAST_RAM_INTERNAL_PAGES);  // last: everything else had its internal RAM
  memMark("fast-RAM pool");

  static PixHost host;
  host.ctx = nullptr;
  host.flash_page = pixFlashPage;
  host.ram_page = nullptr;            // ram_page_at is used instead: it says which address the page is for
  host.ram_page_at = toyRamPageAt;
  host.ram_free = toyRamFree;
  host.picture_wait = pictureWait;
  host.audio_rate = PIX_CORE_SOUND_RATE;  // a little under the rate they are played at: the real toy's pitch (core.h)
  host.state = machineState;

  // Where the toy's clock is: as saved, moved on by the time that passed if the board knows it (only used without a resume state:
  // the state has its own clock).
  int64_t clock = prefs.getLong64(gameKey("pxclk"), 0);
  const bool haveClock = clock > 0;
  const int64_t passed = haveClock ? ticksSinceSave() : 0;
  if (!haveClock)
    clock = FIRST_CLOCK_SECONDS * (int64_t)PIX_TICKS_PER_SECOND;
  if (pix_init(&host, bootRam, (clock + passed) / PIX_TICKS_PER_SECOND) != 0)
    return "The Pix core did not start";
  if (pixFlashFailed())
    return "SD card error: restart";
  pix_drop_cache_ram(1);  // the copy of the main code the firmware makes in RAM: the core never reads it (1.2 MB peak instead of 2.2)
  pix_camera_fps(PIX_CAMERA_FPS);  // kept across pix_init()
  pix_qr_host(1);  // the toy's code reader is answered by the board's download list (src/app/download.h); kept across pix_init() too
  const int resumed = resumeLoad();
  if (resumed < 0) {  // broke half-way: start afresh
    if (pix_init(&host, bootRam, (clock + passed) / PIX_TICKS_PER_SECOND) != 0)
      return "The Pix core did not start";
    pix_drop_cache_ram(1);
  }
  cameraApply();  // pix_init() forgets the camera picture
  if (resumed > 0) {
    // The state carries the toy's clock as it was. If the toy was switched off then, the real time since passes for it as for the real
    // toy (paid back below, by moving its clock on); if it was on, it was paused, as the Smart is in the other app.
    if (!pix_power())
      behindFrames += passed / PIX_FRAME_TICKS;
  } else {
    pix_set_clock(clock + passed);
    uint8_t regs[16];
    if (prefs.getBytes(gameKey("pxrtcr"), regs, sizeof regs) == sizeof regs)
      pix_rtc_set(regs, prefs.getLong64(gameKey("pxrtco"), 0));
  }
  pix_buttons(0);
  return nullptr;
}

void setup() {
  // The chip's one USB PHY belongs to the serial / JTAG port: "Load files via USB" lends it to the Tamagotchi app's USB drive, and whose
  // it is survives a restart of the program. That app gives it back before it restarts into this one; this is for a restart that did
  // not come that way (a crash while the drive ran). Harmless when it is already there.
  usb_serial_jtag_ll_phy_enable_external(false);
  Serial.setRxBufferSize(4096);  // the F command takes a file in 4 KB pieces (the default, 256 bytes, loses most of a piece)
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);  // never block the emulation when no serial monitor is attached
  delay(300);
  Serial.println("[pix] boot");
  memBefore = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  Serial.printf("[mem] at start: internal free %u (largest %u)\n", (unsigned)memBefore,
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  takeProgramRam();
  memMark("program RAM");

  // The card first: its cache starts reading the toy's main code (1 MB, 0.8 s over the card's SPI) on the other processor core, while
  // the display, the touch panel and the sound start here. So the cache takes its PSRAM before they take theirs.
  gameBegin();  // which Pix (game.h): before the card, whose file it names
  const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
  const size_t kept = FLASH_CACHE_RESERVE + CAMERA_BYTES + PSRAM_AFTER_CACHE;
  const int slots = (int)min<size_t>(FLASH_CACHE_MAX, largest > kept ? (largest - kept) / PIX_PAGE_BYTES : 0);
  const char *problem = nullptr;
  PixRomStatus rom = PixRomStatus::NoMemory;
  if (slots < FLASH_CACHE_MIN) {
    problem = "Not enough PSRAM for the flash cache";
  } else {
    rom = pixFlashBegin(slots);
    if (rom == PixRomStatus::FileMissing && gameIndex() != 0) {  // the other game was chosen and its file is gone: back to the first
      Serial.printf("[pix] %s is not on the card: back to %s\n", game().romPath, gameAt(0).name);
      gameChoose(0);
      delay(200);
      ESP.restart();
    }
    if (rom != PixRomStatus::Ready)
      problem = pixFlashStatusText(rom);
  }
  Serial.printf("[mem] PSRAM largest block %u at start, flash cache %d pages\n", (unsigned)largest, slots);
  memMark("card+cache");

  if (!screenBegin())
    Serial.println("[pix] no memory for the display buffers");
  boardLoadingShow(gfx, "Pix");  // the name the Tamagotchi app's switch showed: the words stay as they are  // TamaBoard's loading screen until the toy runs (the switch to here was black for seconds)
  boardLoadingProgress(gfx, 25);
  memMark("screen");
  boardBegin();
  prefs.begin("tama", false);
  inputBegin();
  menuBegin();
  Serial.printf("[pix] touch %s\n", touchBegin() ? "ok" : "missing");
  boardMicOff();  // nothing here listens
  surveyChargerOn();  // (a power survey cut short by a restart leaves the charger off)
  memMark("board+prefs+touch");

  picture = (uint16_t *)heap_caps_calloc(PIX_PICTURE_W * PIX_PICTURE_H, 2, MALLOC_CAP_SPIRAM);
  audio = (int16_t *)heap_caps_malloc(AUDIO_CHUNK * sizeof(int16_t), MALLOC_CAP_SPIRAM);
  machineState = heap_caps_aligned_calloc(8, 1, pix_state_bytes(), MALLOC_CAP_SPIRAM);  // the core wants it aligned to 8
  pix_pal_mem = (uint32_t *)heap_caps_calloc(2 * 4096, sizeof(uint32_t), MALLOC_CAP_SPIRAM);  // the picture unit's palette tables
  if (!picture || !audio || !machineState || !pix_pal_mem || !pix_board_nat_log_alloc())
    problem = "No memory for the Pix machine";
  else if (!toyRamBegin(TOY_RAM_PAGES))
    problem = "No memory for the toy's RAM";
  memMark("state+toy RAM");
  boardLoadingProgress(gfx, 50);
  if (!soundBegin())
    Serial.println("[pix] no sound");
  memMark("sound");
  pixFlashLoaded();  // the main code is in, and the read-ahead's stack is internal RAM again before the tasks and the fast-RAM pool
  boardLoadingProgress(gfx, 90);
  memMark("read-ahead");
  if (!problem && !cameraBegin())
    Serial.println("[pix] no memory for the camera picture: the camera sees black");
  memMark("camera");
  screenSetStatus("");  // no title over the toy's screen (the owner asked for "Tamagotchi Pix" to go, 13 November); the strip stays for the shutter's pill
  boardLoadingForget();  // the loading screen off: from here the renderer owns the panel
  gfx->fillScreen(RGB565_BLACK);
  screenStartTask();  // before the core: its stack is internal RAM, and the toy's fast-RAM pages take what is left
  memMark("screen task");
  startDrawTask();
  memMark("drawing task");
  if (!problem)
    problem = startCore();
  Serial.printf("[pix] machine state %u bytes; toy RAM %d + %d internal pages; flash cache %d pages; internal free %u (largest %u), "
                "PSRAM free %u\n",
                (unsigned)pix_state_bytes(), toyRamPages(), toyRamInternalPages(), slots,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
  if (problem) {
    stopWithMessage(problem, rom == PixRomStatus::FileMissing ? "Copy your dump to the card" : nullptr);
    return;
  }
  running = true;
  batlogBegin();
  dueUs = esp_timer_get_time();
  Serial.println("[pix] running");
}

// ---- input --------------------------------------------------------------------------------------------------------------------------

// Holding C alone for 2 s opens the menu, as in the other two apps; the toy is paused while it is open.
static void checkMenuHold() {
  static uint32_t heldSince = 0;
  static bool waitRelease = false;  // the menu closed while C was held (a held C closes it): holding on must not reopen it
  const RawKeys keys = inputKeys();
  if (waitRelease && !keys.c)
    waitRelease = false;
  if (waitRelease || screenMenuOpen() || !keys.c || keys.a || keys.b) {
    heldSince = 0;
    return;
  }
  if (!heldSince) {
    heldSince = millis();
  } else if (millis() - heldSince > INPUT_MENU_HOLD_MS) {
    heldSince = 0;
    soundSetSupply(SOUND_SUPPLY_NONE);  // the toy is paused: a sound cut short now is not the toy's speed
    menuRun();
    waitRelease = true;
    dueUs = esp_timer_get_time();  // the toy was paused: it goes on from now, not racing to catch up
  }
}

// What the toy sees this frame. A button that went down stays down at least MIN_TAP_FRAMES of the toy's frames: the renderer keeps a tap
// up 150 ms of real time, but while the toy runs at a fraction of real time that can be less than one of its frames.
//
// A slide (the toy's cooking wants a finger drawn across its three pads, 11 times): the game counts A, B, C or C, B, A only if each
// next button goes down within about 0.2 s and the first is up when the third goes down. So a touch button that is only being kept
// down by the rule above (the finger has left it) is let go as soon as another touch button goes down, once the toy has had it for
// SLIDE_MIN_FRAMES (it reads its pads every third frame).
constexpr int SLIDE_MIN_FRAMES = 3;

static unsigned toyButtons() {
  static unsigned last = 0;
  static uint8_t framesLeft[4] = {0, 0, 0, 0};
  const unsigned now = inputMask() | (cameraShutterHeld() ? PIX_KEY_SHUTTER : 0u)  // a colour tapped on the screen takes the photo
                       | (downloadPressC() ? PIX_KEY_C : 0u);                      // the download list left with C leaves the toy's screen
  const unsigned rising = now & ~last;
  last = now;
  if (rising & (PIX_KEY_A | PIX_KEY_B | PIX_KEY_C)) {
    for (int i = 0; i < 3; i++) {
      if (!(now & (1u << i)) && framesLeft[i]) {
        const int had = MIN_TAP_FRAMES - framesLeft[i];
        framesLeft[i] = (uint8_t)(had >= SLIDE_MIN_FRAMES ? 0 : SLIDE_MIN_FRAMES - had);
      }
    }
  }
  unsigned mask = now;
  for (int i = 0; i < 4; i++) {
    if (rising & (1u << i))
      framesLeft[i] = MIN_TAP_FRAMES;
    if (framesLeft[i]) {
      mask |= 1u << i;
      framesLeft[i]--;
    }
  }
  return mask;
}

// ---- the frame --------------------------------------------------------------------------------------------------------------------

static bool checkStops(int why) {
  if (pixFlashFailed()) {
    stopWithMessage("SD card error: restart", "(the toy's saves are as last written)");
  } else if (pixFlashFileChanged()) {
    static char changed[48];
    snprintf(changed, sizeof changed, "%s changed on the card:", game().romPath);
    stopWithMessage(changed, "nothing more is saved. Restart.");
  } else if (pix_stat(PIX_STAT_RAM_PAGES_LOST)) {
    char line[48];
    snprintf(line, sizeof line, "(all %d pages in use)", toyRamPages());
    stopWithMessage("Out of memory for the toy's RAM", line);
  } else if (why) {
    char line[48];
    snprintf(line, sizeof line, "reason %d at %08x, pc %08x", why, (unsigned)arm_fault_addr(), (unsigned)arm_fault_pc());
    stopWithMessage("The Pix core stopped", line);
  }
  return stopped;
}

// Whether to make a picture now. The toy runs 75 frames a second whatever a picture costs: a picture is made at most 38 times a second,
// and only once the display task has drawn the last one. With the drawing on the other core (`cheap`) that is all: a picture then
// costs this task under a millisecond, and holding pictures back while the toy was late left a heavy scene (a game's take-off) with
// four pictures a second, which looked far worse than the toy being a fifth slow for two seconds. Without the drawing task a picture
// costs about 6 ms here, and the old rule stands: only if the next frame is then no later than one frame period, and one is made
// anyway after a quarter of a second, so the panel never freezes.
constexpr int64_t PICTURE_FORCED_AFTER_US = 250000;
static uint32_t picturesForced = 0;

static uint32_t picturesSame = 0;  // pictures not made because the core said the last one is still exact (pix_picture_same)

static bool pictureNow(int64_t nextDueUs, bool cheap) {
  const int64_t now = esp_timer_get_time();
  if (!screenWantsPicture() || now - lastPictureUs < PICTURE_MIN_US)
    return false;
  // The core knows exactly whether the picture would be the one the display already has (it notes what the last picture read and
  // watches for writes there): then nothing is made or handed over. Asked at most 38 times a second, like a picture: when the
  // picture unit's memory was written the test compares 28 KB.
  if (pix_picture_same()) {
    picturesSame++;
    lastPictureUs = now;
    return false;
  }
  if (cheap || now + pictureCostUs <= nextDueUs + FRAME_US)
    return true;
  if (now - lastPictureUs >= PICTURE_FORCED_AFTER_US) {
    picturesForced++;
    return true;
  }
  picturesSkippedLate++;
  return false;
}

// ---- pictures drawn on the other processor core -----------------------------------------------------------------------------------
// A picture is made in two steps (pix_machine.h, pix_picture_begin). The first, here on the loop's task, takes what the picture is
// made of as the frame left it and costs a fraction of a millisecond. The second, the drawing (about 6 ms), runs in a task on core
// 0 while the toy's next frame runs here, and hands the picture to the display task. The core calls pictureWait() when the toy is
// about to change memory that the picture still reads: the toy then waits for the drawing, so a picture is always of one moment.
static TaskHandle_t drawTask = NULL;
static SemaphoreHandle_t drawDone = NULL;
static volatile bool drawBusy = false;
static volatile uint32_t drawCount = 0, drawUsSum = 0, drawUsMax = 0;
static uint32_t drawWaits = 0, drawWaitUs = 0, drawWaitMax = 0;

static void drawMain(void *) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    const int64_t t = esp_timer_get_time();
    pix_picture_finish565(picture);
    screenPresent(picture);  // a copy under a lock the display task holds only while it copies
    const uint32_t us = (uint32_t)(esp_timer_get_time() - t);
    drawCount = drawCount + 1;
    drawUsSum = drawUsSum + us;
    if (us > drawUsMax)
      drawUsMax = us;
    drawBusy = false;
    xSemaphoreGive(drawDone);
  }
}

static void pictureWait(void *) {  // PixHost.picture_wait, on the loop's task
  if (!drawBusy)
    return;
  const int64_t t = esp_timer_get_time();
  while (drawBusy)
    xSemaphoreTake(drawDone, pdMS_TO_TICKS(20));
  const uint32_t us = (uint32_t)(esp_timer_get_time() - t);
  drawWaits++;
  drawWaitUs += us;
  if (us > drawWaitMax)
    drawWaitMax = us;
}

static void startDrawTask() {
  drawDone = xSemaphoreCreateBinary();
  if (!drawDone || xTaskCreatePinnedToCore(drawMain, "pixdraw", 4096, NULL, 2, &drawTask, 0) != pdPASS) {
    drawTask = NULL;  // no memory: pictures are drawn on the loop's task, as before
    Serial.println("[pix] no drawing task: pictures are drawn between the toy's frames");
  }
}

// One frame of the toy while it is on: buttons in, picture and sound out. dueUs is this frame's due time.
static void runFrame() {
  pix_buttons(toyButtons());
  int64_t t = esp_timer_get_time();
  const int why = pix_frame();
  tFrame.add(usSince(t));
  if (checkStops(why))
    return;
  t = esp_timer_get_time();
  const int n = pix_audio(audio, AUDIO_CHUNK);
  const bool on = pix_power();
  if (on)
    soundPush(audio, n);  // never waits: a full ring drops (soundDropped)
  tAudio.add(usSince(t));
  if (on && drawTask && !drawBusy && pictureNow(dueUs + FRAME_US, true)) {
    t = esp_timer_get_time();
    xSemaphoreTake(drawDone, 0);  // left over from the last picture when nobody waited for it
    pix_picture_begin();
    const uint32_t cost = usSince(t);
    tPicture.add(cost);
    pictureCostUs = (pictureCostUs * 3 + cost) / 4;
    lastPictureUs = esp_timer_get_time();
    drawBusy = true;
    xTaskNotifyGive(drawTask);
  } else if (on && !drawTask && pictureNow(dueUs + FRAME_US, false)) {
    t = esp_timer_get_time();
    pix_picture565(picture);
    const uint32_t cost = usSince(t);
    tPicture.add(cost);
    pictureCostUs = (pictureCostUs * 3 + cost) / 4;  // follows the scene: a full-screen sprite costs more than an empty room
    lastPictureUs = esp_timer_get_time();
    t = lastPictureUs;
    screenPresent(picture);  // a copy under a lock the display task holds only while it copies
    tPresent.add(usSince(t));
  }
}

// ---- saving power while the toy is switched off ----------------------------------------------------------------------------------
// The toy switches itself off about 25 s after the last press and spends most of a day like that, the panel dark. Then, as the
// Tamagotchi and Smart apps do on this board:
//   * at once: the touch chip sleeps (screen.cpp; the keys wake the toy, the glass does not: the owner's choice, 15 November);
//   * once it has been off and quiet for 2 s: the chip's clock goes from 240 to 80 MHz, the speaker amplifier off and the sound
//     chip into its standby. They come back on the frame that wakes the toy, a key's or its own clock chip's (a pet that calls):
//     the sound chip at once, the amplifier 30 ms later, long before the toy's first sound (its wake-up takes half a second);
//   * on battery (a cell fitted and no USB power) the chip also light-sleeps, up to 250 ms at a time and never past the frame on
//     which the toy's clock chip wakes it. Key A and key C wake it at once; after each sleep the renderer task is asked to read the
//     keys (key B, the power key, is only read then: the power chip keeps a tap made meanwhile, TamaBoard's boardReadKeys). The
//     toy's own clock still moves: runOffFrames jumps it on after every sleep and stops short of the moment its clock chip wakes it.
// Never asleep on USB power (it drops the USB port until the next restart, as the Smart app found), within 10 s of start-up, within
// 3 s of a serial command, with the menu open, a key or the panel touched, or while pages of the toy's flash wait to be written.
// Serial Z allows the sleep on USB for 40 s, to try it. Anything the toy has to do (a press, its clock chip) first puts the clock
// back to 240 MHz: its wake-up is the heaviest thing it does.
constexpr uint32_t POWER_QUIET_MS = 2000, POWER_AFTER_BOOT_MS = 10000, POWER_AFTER_SERIAL_MS = 3000;
constexpr int64_t POWER_SLEEP_US = 250000, POWER_MIN_SLEEP_US = 5000;
constexpr uint32_t POWER_FORCED_MS = 40000, POWER_AMP_SETTLE_MS = 30;
constexpr int CODEC_REGISTERS = 0x46, CODEC_CHECKS = 5;  // the first few standbys after a start are checked: the sound chip must come back as it was
static bool powerSlow = false, powerOnBattery = false, ampDue = false;
static uint32_t ampDueMs = 0;
static uint8_t codecBefore[CODEC_REGISTERS];
static int codecBeforeCount = 0, codecChecks = 0;
static uint32_t toyOffSinceMs = 0, lastSerialMs = 0, powerForcedUntilMs = 0, powerSleeps = 0;
static bool surveyArmed = false;  // serial Y: the power survey (survey.h) starts as soon as the board is at rest
static uint64_t powerAsleepUs = 0, powerSlowUs = 0, powerSlowSinceUs = 0;
static BatteryStatus powerBattery = {};

static void powerFull() {  // before the toy does anything
  if (!powerSlow)
    return;
  setCpuFrequencyMhz(240);
  const bool ok = boardAudioResume();
  ampDue = true;  // the amplifier once the sound chip has settled: powerAmp()
  ampDueMs = millis() + POWER_AMP_SETTLE_MS;
  if (!ok)
    Serial.println("[pwr] the sound chip did not take its set-up after the standby");
  if (codecBeforeCount) {
    uint8_t now[CODEC_REGISTERS];
    const int n = boardAudioReadRegisters(now, CODEC_REGISTERS);
    int differ = n == codecBeforeCount ? 0 : 1;
    for (int i = 0; i < n && i < codecBeforeCount; i++) {
      if (now[i] != codecBefore[i]) {
        Serial.printf("[pwr] sound chip register %02x: %02x before the standby, %02x after\n", i, codecBefore[i], now[i]);
        differ++;
      }
    }
    Serial.printf("[pwr] sound chip back from standby: %d of %d registers read, %d differ\n", n, codecBeforeCount, differ);
    codecBeforeCount = 0;
  }
  powerSlow = false;
  powerSlowUs += esp_timer_get_time() - powerSlowSinceUs;
}

static void powerAmp() {  // every pass of loop()
  if (ampDue && (int32_t)(millis() - ampDueMs) >= 0) {
    digitalWrite(PA, HIGH);
    ampDue = false;
  }
}

// The toy is off and has no frame to run: rest. Returns after at most about 255 ms.
static void powerRest() {
  const uint32_t ms = millis();
  powerOnBattery = screenOnBattery();  // read by the renderer task, the only one that talks to the power chip
  const bool quiet = ms - toyOffSinceMs > POWER_QUIET_MS && ms > POWER_AFTER_BOOT_MS && ms - lastSerialMs > POWER_AFTER_SERIAL_MS &&
                     !inputMask() && !screenMenuOpen() && !drawBusy && !profilerBusy() && pix_flash_dirty(0) < 0 && !pixFlashFailed();
  if (!quiet) {
    delay(5);
    return;
  }
  if (!powerSlow) {
    ampDue = false;
    if (codecChecks < CODEC_CHECKS) {
      codecChecks++;
      codecBeforeCount = boardAudioReadRegisters(codecBefore, CODEC_REGISTERS);
    }
    const bool ok = boardAudioStandby();  // the amplifier off, then the sound chip down
    uint8_t power[0x0E];
    const int n = boardAudioReadRegisters(power, sizeof power);
    Serial.printf("[pwr] sound chip standby%s (its power register reads %02x, FC when down)\n", ok ? "" : ": a write FAILED",
                  n == (int)sizeof power ? power[0x0D] : 0);
    setCpuFrequencyMhz(80);
    powerSlow = true;
    powerSlowSinceUs = esp_timer_get_time();
  }
  if (surveyArmed) {  // at rest now (80 MHz, the sound chip down): the state the survey measures from
    surveyArmed = false;
    screenRunJob(SURVEY_RUN);  // minutes; the toy's clock is brought up to date afterwards like after any sleep
    if (surveyCardWasOut())
      pixFlashRestartCard("the power survey had the card taken out");
    surveySave();
    return;
  }
  const bool allowed = powerOnBattery || (int32_t)(powerForcedUntilMs - ms) > 0;
  if (!allowed || !digitalRead(PIN_BTN_A) || !digitalRead(PIN_BTN_C)) {
    delay(5);
    return;
  }
  // How long: not past the frame on which the toy's clock chip wakes it (frame k is due at dueUs + (k - 1) frames), so that a pet
  // that calls does so on time.
  int64_t sleepUs = POWER_SLEEP_US;
  const int64_t wake = pix_wake_frames();
  if (wake > 0)
    sleepUs = min(sleepUs, dueUs + (wake - 1) * FRAME_US - esp_timer_get_time());
  if (sleepUs < POWER_MIN_SLEEP_US) {
    delay(1);
    return;
  }
  const gpio_num_t keyA = (gpio_num_t)PIN_BTN_A, keyC = (gpio_num_t)PIN_BTN_C;
  esp_sleep_enable_timer_wakeup((uint64_t)sleepUs);
  gpio_wakeup_enable(keyA, GPIO_INTR_LOW_LEVEL);
  gpio_wakeup_enable(keyC, GPIO_INTR_LOW_LEVEL);
  esp_sleep_enable_gpio_wakeup();
  const int64_t before = esp_timer_get_time();
  esp_light_sleep_start();
  powerAsleepUs += esp_timer_get_time() - before;
  powerSleeps++;
  // Disarmed at once, and the pins' interrupt type cleared too: gpio_wakeup_disable leaves "low level" in it, and after the next
  // restart of the program a held key was then an interrupt without end and a watchdog restart (TamaBoard's boardKeysNoInterrupt
  // has the whole story). Nothing of this may be left for this app's next start or for another app.
  gpio_wakeup_disable(keyA);
  gpio_wakeup_disable(keyC);
  boardKeysNoInterrupt();
  // The renderer task reads the keys now (its own 10 ms turns stood still with the chip): inputMask() then shows a press.
  const uint32_t polled = inputPolls();
  screenPollNow();
  for (int i = 0; i < 100 && inputPolls() == polled; i++)
    delayMicroseconds(100);
}

// While the toy is switched off its frames cost almost nothing, and the stretches with nothing to happen are jumped: its clock moves on
// to just before its clock chip wakes it (pix_wake_frames), unless a key or touch wakes it first. The time that slipped while it was
// busy is paid back here too, so its clock keeps up with the real one.
static void runOffFrames(int64_t owed) {
  const unsigned buttons = toyButtons();
  if (!buttons && owed > 1) {
    const int64_t wake = pix_wake_frames();  // 1 = the next frame wakes it; -1 = nothing will
    int64_t jump = owed - 1;
    if (wake > 0 && jump > wake - 1)
      jump = wake - 1;
    if (jump > 0) {
      pix_set_clock(pix_clock() + jump * (int64_t)PIX_FRAME_TICKS);
      const int64_t fromBehind = min(jump, behindFrames);
      behindFrames -= fromBehind;
      dueUs += (jump - fromBehind) * FRAME_US;
    }
  }
  if (powerSlow && (buttons || pix_wake_frames() == 1))  // this frame wakes the toy: its heaviest work, at full speed
    powerFull();
  pix_buttons(buttons);
  const int why = pix_frame();
  pix_audio(audio, AUDIO_CHUNK);  // silence: not played
  if (behindFrames > 0)
    behindFrames--;
  else
    dueUs += FRAME_US;
  checkStops(why);
}

// ---- stats and the serial console ---------------------------------------------------------------------------------------------------

static void powerPrint() {
  static uint64_t lastAsleepUs = 0, lastSlowUs = 0, lastUs = 0;
  static uint32_t lastSleeps = 0;
  powerBattery = screenBattery();
  powerOnBattery = screenOnBattery();
  const uint64_t now = esp_timer_get_time(), slowUs = powerSlowUs + (powerSlow ? now - powerSlowSinceUs : 0);
  const double span = lastUs ? (double)(now - lastUs) : 1;
  Serial.printf("[pwr] clock %u MHz; since the last line: slow %.0f%% of the time, asleep %.0f%% in %u sleeps; %s, cell %s%d%% %u mV%s\n",
                (unsigned)getCpuFrequencyMhz(), 100.0 * (slowUs - lastSlowUs) / span, 100.0 * (powerAsleepUs - lastAsleepUs) / span,
                (unsigned)(powerSleeps - lastSleeps), powerOnBattery ? "on battery" : "on USB power",
                powerBattery.present ? "" : "not fitted ", (int)powerBattery.percent, (unsigned)powerBattery.millivolts,
                powerBattery.charging ? ", charging" : "");
  lastAsleepUs = powerAsleepUs;
  lastSlowUs = slowUs;
  lastSleeps = powerSleeps;
  lastUs = now;
}


// Cycles the core's native routines charged without interpreting (one per instruction the replaced code would have run), summed over
// all of them (arm_native_stats: out[2]). PIX_STAT_INSTRUCTIONS includes them; the interpreter's own rate is the rest.
constexpr int NATIVE_SLOTS = 64;  // more than the core's table will have: the loops stop at the first empty slot

// Serial n: every native routine's entry, calls, cycles charged and declines since the core started.
static void printNatives() {
  uint64_t out[7];
  Serial.setTxTimeoutMs(100);  // thirty lines at once: with no wait the USB buffer drops most of them
  for (int i = 0; i < NATIVE_SLOTS; i++) {
    memset(out, 0, sizeof out);
    arm_native_stats(i, out);
    if (!out[0])
      break;
    Serial.printf("[nat] %2d %08x calls %llu cycles %llu declined %llu\n", i, (unsigned)out[0], (unsigned long long)out[1],
                  (unsigned long long)out[2], (unsigned long long)out[3]);
  }
  Serial.printf("[nat] at %lld us, toy %s, instructions %llu\n", (long long)esp_timer_get_time(), pix_power() ? "on" : "off",
                (unsigned long long)pix_stat(PIX_STAT_INSTRUCTIONS));
  Serial.setTxTimeoutMs(0);
}

// The native routines that took the most of the board's own time since the last call (core_board.h ARM_NATIVE_HOST_TIME: CPU cycles,
// 240 a microsecond), with the calls and declines in that time. Said only when they took 5 ms or more together: a heavy frame's
// time is the interpreter's (the Minstr/s figure) plus this.
extern "C" uint32_t arm_native_host(int i);
static void printNativeTime() {
  static uint32_t lastHost[NATIVE_SLOTS];
  static uint64_t lastCalls[NATIVE_SLOTS];
  uint32_t took[NATIVE_SLOTS], pcs[NATIVE_SLOTS], calls[NATIVE_SLOTS];
  uint64_t out[7], sum = 0;
  int n = 0;
  for (; n < NATIVE_SLOTS; n++) {
    memset(out, 0, sizeof out);
    arm_native_stats(n, out);
    if (!out[0])
      break;
    const uint32_t host = arm_native_host(n);
    took[n] = host - lastHost[n];
    pcs[n] = (uint32_t)out[0];
    calls[n] = (uint32_t)(out[1] + out[3] - lastCalls[n]);
    lastHost[n] = host;
    lastCalls[n] = out[1] + out[3];
    sum += took[n];
  }
  if (sum < 5 * 240000ull)
    return;
  char line[200];
  int at = snprintf(line, sizeof line, "[pix] natives' own time %u ms:", (unsigned)(sum / 240000));
  for (int k = 0; k < 5; k++) {
    int best = -1;
    for (int i = 0; i < n; i++)
      if (took[i] && (best < 0 || took[i] > took[best]))
        best = i;
    if (best < 0 || took[best] < 240000 / 2)
      break;
    at += snprintf(line + at, sizeof line - at, " %x %.1f ms (%u calls)", (unsigned)pcs[best], took[best] / 240000.0, (unsigned)calls[best]);
    took[best] = 0;
  }
  Serial.println(line);
}

static uint64_t nativeCycles() {
  uint64_t sum = 0, out[7];
  for (int i = 0; i < NATIVE_SLOTS; i++) {  // (16 until 12 November: the natives after the sixteenth were counted as interpreted)
    out[0] = out[2] = 0;
    arm_native_stats(i, out);
    if (!out[0])
      break;  // no native in this slot: the table is filled from the start
    sum += out[2];
  }
  return sum;
}

static void printStats() {
  static uint64_t lastInstr = 0, lastNative = 0, lastCycles = 0, lastIdle = 0, lastOnFrames = 0, lastOnUs = 0;
  static uint32_t lastLoads = 0, lastLoadMs = 0, lastEvictions = 0;
  const uint64_t instr = pix_stat(PIX_STAT_INSTRUCTIONS), cycles = pix_stat(PIX_STAT_CYCLES), idle = pix_stat(PIX_STAT_IDLE_CYCLES);
  const uint64_t native = nativeCycles();
  const PixFlashStats f = pixFlashStats();
  const double onWall = (onUs - lastOnUs) / 1e6, frames = (double)(onFrames - lastOnFrames);
  const double busy = cycles > lastCycles ? 1.0 - (double)(idle - lastIdle) / (double)(cycles - lastCycles) : 0;
  const double nativeM = onWall > 0 ? (native - lastNative) / onWall / 1e6 : 0;
  const double interpretedM = onWall > 0 ? (double)((instr - lastInstr) - (native - lastNative)) / onWall / 1e6 : 0;
  Serial.printf("[pix] toy %s; on %.1f s: %.1f frames/s = %.2fx real time, %.2f Minstr/s interpreted + %.2f charged by native routines, "
                "CPU busy %.0f%%; behind %lld s\n",
                pix_power() ? "on" : "off", onWall, onWall > 0 ? frames / onWall : 0, onWall > 0 ? frames / onWall / PIX_FRAME_HZ : 0,
                interpretedM, nativeM, busy * 100, (long long)(behindFrames / PIX_FRAME_HZ));
  lastNative = native;
  Serial.printf("[pix] RAM pages %u of %d in PSRAM (all pages: peak %u, lost %u); flash %d of %d slots (main code %d/256), card reads +%u (%u ms), "
                "evictions +%u, saved %u, unchanged %u, card restarts %u\n",
                (unsigned)toyRamUsed(), toyRamPages(), (unsigned)pix_stat(PIX_STAT_RAM_PAGES_PEAK),
                (unsigned)pix_stat(PIX_STAT_RAM_PAGES_LOST), f.cached, f.slots, f.resident, (unsigned)(f.loads - lastLoads),
                (unsigned)(f.loadMs - lastLoadMs), (unsigned)(f.evictions - lastEvictions), (unsigned)f.writes, (unsigned)f.skipped,
                (unsigned)f.remounts);
  static uint32_t lastUnder[3] = {0, 0, 0}, lastSkipped = 0, lastForced = 0, lastSame = 0;
  uint32_t under[3];
  for (int i = 0; i < 3; i++) {
    under[i] = soundUnderruns((SoundSupply)i);
  }
  Serial.printf("[pix] sound underruns +%u while the toy was slower than real time, +%u at full speed (a fault), +%u while it was off or "
                "paused; dropped %u (core dropped %u); toy power-offs %u\n",
                (unsigned)(under[SOUND_SUPPLY_SLOW] - lastUnder[SOUND_SUPPLY_SLOW]),
                (unsigned)(under[SOUND_SUPPLY_FULL] - lastUnder[SOUND_SUPPLY_FULL]),
                (unsigned)(under[SOUND_SUPPLY_NONE] - lastUnder[SOUND_SUPPLY_NONE]), (unsigned)soundDropped(),
                (unsigned)pix_stat(PIX_STAT_AUDIO_DROPPED), (unsigned)pix_stat(PIX_STAT_POWER_OFFS));
  memcpy(lastUnder, under, sizeof under);
  static uint32_t lastLate = 0;
  const uint32_t lateNow = soundLateWindows();
  const int leastFill = soundTakeLeastFill();
  if (leastFill >= 0 || lateNow != lastLate || worstBehindUs > 30000)
    Serial.printf("[pix] sound buffer: least while a sound played %d ms; +%u windows (16 ms each) played while samples were late; the toy "
                  "was at most %d ms behind its clock\n",
                  leastFill < 0 ? -1 : leastFill * 1000 / PIX_SOUND_RATE, (unsigned)(lateNow - lastLate), (int)(worstBehindUs / 1000));
  lastLate = lateNow;
  worstBehindUs = 0;
  printNativeTime();
  // Where the loop task's time went (us, average/worst per call), and the pictures.
  const double secs = STATS_US / 1e6;
  const ScreenDrawStats d = screenTakeDrawStats();
  Serial.printf("[pix] us avg/worst: frame %u/%u, sound %u/%u, picture %u/%u, present %u/%u, write-back %u/%u (%u passes), loop gap "
                "worst %u; pictures made %.1f/s (%.1f/s skipped as identical, %u held back as late, %u forced), drawn %.1f/s at %u/%u us\n",
                tFrame.avg(), tFrame.max, tAudio.avg(), tAudio.max, tPicture.avg(), tPicture.max, tPresent.avg(), tPresent.max,
                tWrite.avg(), tWrite.max, tWrite.count, tGap.max, tPicture.count / secs, (picturesSame - lastSame) / secs,
                picturesSkippedLate - lastSkipped,
                picturesForced - lastForced, d.drawn / secs, d.drawn ? d.usSum / d.drawn : 0, d.usMax);
  {
    static uint32_t lastDraws = 0, lastWaits = 0, lastWaitUs = 0;
    const uint32_t draws = drawCount, sum = drawUsSum;
    Serial.printf("[pix] drawing on core 0: %u pictures, %u us each (worst %u); the toy waited for one %u times, %u us in all (worst %u); "
                  "the picture step above is only the first one; pages drawn without a note %u\n",
                  (unsigned)(draws - lastDraws), draws != lastDraws ? (unsigned)(sum / (draws - lastDraws)) : 0, (unsigned)drawUsMax,
                  (unsigned)(drawWaits - lastWaits), (unsigned)(drawWaitUs - lastWaitUs), (unsigned)drawWaitMax,
                  (unsigned)pix_stat(PIX_STAT_PICTURE_MISSES));
    lastDraws = draws;
    lastWaits = drawWaits;
    lastWaitUs = drawWaitUs;
    drawUsSum = drawUsSum - sum;  // the sum is of the pictures counted here
    drawUsMax = 0;
    drawWaitMax = 0;
  }
  // The core's counts of the ways out of its fast path (pix_count), per toy frame run in these 5 s.
  {
    static const struct {
      int id;
      const char *name;
    } COUNTS[] = {
        {ARM_COUNT_SLOW, "slow"},           {ARM_COUNT_SLOW_BUDGET, "budget"},   {ARM_COUNT_ATTN_IRQ, "irq"},
        {ARM_COUNT_ATTN_STOP, "stop"},      {ARM_COUNT_ATTN_HW, "hw-attn"},      {ARM_COUNT_ATTN_PAGE, "page-attn"},
        {ARM_COUNT_ATTN_START, "start"},    {ARM_COUNT_IPAGE, "ipage"},          {ARM_COUNT_IPAGE_HIT, "ipage-hit"},
        {ARM_COUNT_IPAGE_MISS, "ipage-miss"}, {ARM_COUNT_PAGE_OF, "page_of"},    {ARM_COUNT_EVICT, "evict"},
        {ARM_COUNT_HW_READ, "hw-rd"},       {ARM_COUNT_HW_WRITE, "hw-wr"},       {ARM_COUNT_EXC_IN, "exc-in"},
        {ARM_COUNT_EXC_OUT, "exc-out"},     {ARM_COUNT_SYSTICK, "systick"},      {ARM_COUNT_IDLE, "idle"},
        {ARM_COUNT_GUARD_VISIT, "guard"},   {ARM_COUNT_GUARD_SKIP, "guard-skip"}, {ARM_COUNT_GUARD_EPOCH, "guard-epoch"},
        {ARM_COUNT_GUARD_REGS, "guard-regs"}, {PIX_COUNT_LOOKUP, "lookup"},      {PIX_COUNT_FLASH_PAGE, "flash-cb"},
        {PIX_COUNT_RAM_PAGE, "ram-cb"},
    };
    constexpr int N = sizeof COUNTS / sizeof COUNTS[0];
    static uint64_t last[N] = {}, lastCountFrames = 0;
    const uint64_t framesNow = pix_stat(PIX_STAT_FRAMES), dFrames = framesNow - lastCountFrames;
    char text[600];
    int used = snprintf(text, sizeof text, "[pix] per frame (%u frames):", (unsigned)dFrames);
    for (int i = 0; i < N; i++) {
      const uint64_t v = pix_count(COUNTS[i].id);
      if (dFrames && used < (int)sizeof text - 32)
        used += snprintf(text + used, sizeof text - used, " %s %.1f", COUNTS[i].name, (double)(v - last[i]) / dFrames);
      last[i] = v;
    }
    lastCountFrames = framesNow;
    if (dFrames)
      Serial.println(text);
  }
  Serial.printf("[pix] CPU %u MHz; program RAM %s; toy fast RAM in internal RAM %d of %d pages; internal free %u (largest %u), "
                "PSRAM free %u\n",
                (unsigned)getCpuFrequencyMhz(), bootIsInternal ? "internal" : "PSRAM", toyRamInternalUsed(), toyRamInternalPages(), (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
  powerPrint();
  lastSkipped = picturesSkippedLate;
  lastForced = picturesForced;
  lastSame = picturesSame;
  tFrame = tAudio = tPicture = tPresent = tWrite = tGap = Timing();
  lastInstr = instr;
  lastCycles = cycles;
  lastIdle = idle;
  lastOnFrames = onFrames;
  lastOnUs = onUs;
  lastLoads = f.loads;
  lastLoadMs = f.loadMs;
  lastEvictions = f.evictions;
}

// ---- the benchmark (serial B / b) -------------------------------------------------------------------------------------------------
// Runs the toy flat out from where it is: pix_frame() back to back, exactly the calls normal running makes, only not paced to the wall
// clock and with no buttons held, so the toy goes on as it would have (its clock moves one frame per call, as always). Each frame
// counts as due, so afterwards the normal pacing rests until real time has caught up with a toy that ran ahead, or lets the time
// slip, as after any slow stretch, if it ran behind. Nothing else is touched: the pet comes out as from the same frames run normally.
// B: the core alone (no picture, sound thrown away) for 3 s at 240 MHz and 3 s at 160 MHz, then back to 240.
// b: 3 s as normal running does it (pictures at most 30 a second, sound to the codec), at 240 MHz.
static void benchRun(const char *what, uint32_t mhz, bool withPictureAndSound) {
  setCpuFrequencyMhz(mhz);
  const uint64_t i0 = pix_stat(PIX_STAT_INSTRUCTIONS), c0 = pix_stat(PIX_STAT_CYCLES), d0 = pix_stat(PIX_STAT_IDLE_CYCLES);
  const uint64_t n0 = nativeCycles();
  const int64_t t0 = esp_timer_get_time();
  uint32_t frames = 0, worst = 0;
  tPicture = Timing();
  while (esp_timer_get_time() - t0 < 3000000 && pix_power() && !stopped) {
    const int64_t f0 = esp_timer_get_time();
    if (withPictureAndSound) {
      runFrame();
    } else {
      pix_buttons(0);
      const int why = pix_frame();
      pix_audio(audio, AUDIO_CHUNK);  // taken and thrown away, as the core keeps no more than about a second anyway
      checkStops(why);
    }
    dueUs += FRAME_US;
    onFrames++;
    frames++;
    worst = max(worst, usSince(f0));
  }
  const double secs = (esp_timer_get_time() - t0) / 1e6;
  const uint64_t cycles = pix_stat(PIX_STAT_CYCLES) - c0, idle = pix_stat(PIX_STAT_IDLE_CYCLES) - d0;
  Serial.printf("[bench] %s at %u MHz (program RAM %s): %u frames in %.2f s = %.1f frames/s = %.2fx real time, %.3f Minstr/s interpreted + %.3f native, toy CPU "
                "busy %.0f%%, %u us a frame (worst %u)%s\n",
                what, (unsigned)getCpuFrequencyMhz(), bootIsInternal ? "internal" : "PSRAM", (unsigned)frames, secs, frames / secs,
                frames / secs / PIX_FRAME_HZ,
                ((pix_stat(PIX_STAT_INSTRUCTIONS) - i0) - (nativeCycles() - n0)) / secs / 1e6, (nativeCycles() - n0) / secs / 1e6,
                cycles ? 100.0 * (cycles - idle) / cycles : 0.0, frames ? (unsigned)(secs * 1e6 / frames) : 0, (unsigned)worst,
                withPictureAndSound ? "" : "; no picture, no sound");
  if (withPictureAndSound)
    Serial.printf("[bench] pictures %u, %u us each on average (worst %u)\n", (unsigned)tPicture.count, tPicture.avg(), tPicture.max);
}

// I: the core alone for 3 s with the firmware's waiting loops run instruction by instruction instead of skipped (pix_idle_skips(0); the
// FreeRTOS idle loop is still skipped), then the skips back on. The skips are exact (the skipped loop only waits for the next tick), so
// the toy's state comes out as with them on; on a waiting screen this is the interpreter's pure speed on a tight loop.
static void benchIdleSkipsOff() {
  if (!pix_power()) {
    Serial.println("[bench] the toy is switched off: wake it first (any key or touch)");
    return;
  }
  uint32_t points[8];
  const int n = pix_idle_points(points, 8);
  Serial.printf("[bench] the core alone with its %d waiting-loop skips off\n", n);
  soundSetSupply(SOUND_SUPPLY_NONE);
  pix_idle_skips(0);
  benchRun("core alone, idle skips off", 240, false);
  pix_idle_skips(1);
  tFrame = tAudio = tPicture = tPresent = tWrite = tGap = Timing();
}

// N: the core alone for 3 s with the native routines off (the firmware's own code runs instead; exact either way), then back on:
// against B it shows what the natives save on the chip.
static void benchNativesOff() {
  if (!pix_power()) {
    Serial.println("[bench] the toy is switched off: wake it first (any key or touch)");
    return;
  }
  soundSetSupply(SOUND_SUPPLY_NONE);
  pix_natives(0);
  benchRun("core alone, natives off", 240, false);
  pix_natives(1);
  benchRun("core alone, natives on", 240, false);
  tFrame = tAudio = tPicture = tPresent = tWrite = tGap = Timing();
}

static void bench(bool full) {
  if (!pix_power()) {
    Serial.println("[bench] the toy is switched off: wake it first (any key or touch)");
    return;
  }
  Serial.printf("[bench] the toy runs flat out from where it is (%s)\n", full ? "as normal running" : "the core alone");
  soundSetSupply(SOUND_SUPPLY_NONE);
  if (full) {
    benchRun("normal frames", 240, true);
  } else {
    benchRun("core alone", 240, false);
    benchRun("core alone", 160, false);
    setCpuFrequencyMhz(240);
  }
  tFrame = tAudio = tPicture = tPresent = tWrite = tGap = Timing();  // the bench's times are not the loop's
}

// "F/pix_camera/name.yuv,153600" + the bytes, one '.' back per 4 KB (tools/sdput.py, as in the other two apps): a camera picture onto
// the card, replacing one of the same name. Any other file ("F/folder/name,bytes") only if the card does not have it yet: the games'
// images are on the same card and nothing that may hold a game is written over from here. Only while the toy is switched off:
// nothing of the toy runs while the bytes come in.
static void receivePicture(const String &line) {
  const int comma = line.lastIndexOf(',');
  const uint32_t size = comma > 0 ? (uint32_t)strtoul(line.c_str() + comma + 1, 0, 10) : 0;
  const String path = line.substring(0, comma > 0 ? comma : line.length());
  const String folder = String(CAMERA_FOLDER) + "/";
  // (Until 16 November the only other file taken was the other game's image; the move to another card, tools/cardcopy.py, needs
  // them all.) A new file that broke off half-way is taken away again.
  const bool picture = size == CAMERA_BYTES && path.startsWith(folder) && path.indexOf("..") < 0 && path.indexOf('/', folder.length()) < 0 &&
                       path.endsWith(".yuv") && path.length() < 60;
  const bool otherGame = !picture;
  if (!pixFlashCardThere()) {
    Serial.println("[sdput] FAILED: the card was never started");
    return;
  }
  if (otherGame) {
    // ("F/folder/,0" makes only the folder.)
    if (comma <= 0 || !path.startsWith("/") || path.length() < 2 || (path.endsWith("/") && size) || path.indexOf("..") >= 0 ||
        path.indexOf("//") >= 0 || path.length() >= 200) {
      Serial.println("[sdput] FAILED: F/folder/name,bytes");
      return;
    }
    pixFlashLock();
    const bool there = SD.exists(path.c_str());
    pixFlashUnlock();
    if (there) {
      Serial.printf("[sdput] FAILED: %s is on the card already (it may hold a game): not written over\n", path.c_str());
      return;
    }
  }
  if (running && pix_power()) {
    Serial.println("[sdput] FAILED: the toy is on; wait until it has switched itself off");
    return;
  }
  uint8_t *buffer = (uint8_t *)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
  if (!buffer) {
    Serial.println("[sdput] FAILED: no memory");
    return;
  }
  pixFlashLock();
  for (int slash = path.indexOf('/', 1); slash > 0; slash = path.indexOf('/', slash + 1))  // its folders
    if (!SD.exists(path.substring(0, slash).c_str()))
      SD.mkdir(path.substring(0, slash).c_str());
  if (path.endsWith("/")) {  // only the folder
    const bool made = SD.exists(path.substring(0, path.length() - 1).c_str());
    pixFlashUnlock();
    free(buffer);
    Serial.println("[sdput] ready");
    Serial.printf("[sdput] %s %s: 0 of 0 bytes, crc 00000000, 0 ms\n", made ? "done" : "FAILED", path.c_str());
    return;
  }
  if (picture)
    SD.remove(path.c_str());
  File f = SD.open(path.c_str(), FILE_WRITE);
  uint32_t left = f ? size : 0, crc = 0;
  bool ok = (bool)f;
  const uint32_t t0 = millis();
  Serial.setTxTimeoutMs(100);
  Serial.println(ok ? "[sdput] ready" : "[sdput] can't create the file");
  Serial.setTimeout(5000);
  while (left) {
    const size_t chunk = min<size_t>(left, 4096);
    if (Serial.readBytes(buffer, chunk) != chunk || f.write(buffer, chunk) != chunk) {
      ok = false;
      break;
    }
    crc = esp_rom_crc32_le(crc, buffer, chunk);
    left -= (uint32_t)chunk;
    Serial.write('.');
  }
  Serial.setTimeout(1000);
  if (!ok) {  // whatever of the file is still on its way must not be read as commands
    const uint32_t until = millis() + 1500;
    while ((int32_t)(until - millis()) > 0) {
      while (Serial.available())
        Serial.read();
      delay(5);
    }
  }
  if (f)
    f.close();
  if (!ok && otherGame)
    SD.remove(path.c_str());  // part of an image is no image (and would stand in the way of the next try)
  pixFlashUnlock();
  free(buffer);
  Serial.printf("[sdput] %s %s: %u of %u bytes, crc %08x, %u ms\n", ok ? "done" : "FAILED", path.c_str(), (unsigned)(size - left),
                (unsigned)size, (unsigned)crc, (unsigned)(millis() - t0));
  Serial.setTxTimeoutMs(0);
  lastSerialMs = millis();
}

// Serial: S stats now, W write the toy's changed pages and the clocks now, C restart the card (as a failure does), B / b the benchmark,
// F a camera picture (or the other game's flash image, if the card has none) onto the card, R the camera picture "random", h this list.
// Serial M (the toy off): how fast this board's memory moves bytes, since the toy's RAM pages and its flash image are all in PSRAM
// and a screen load is mostly copying between them. Blocks larger than the 32 KB data cache, at the full CPU clock.
static void memoryBench() {
  constexpr size_t BYTES = 256 * 1024, INNER = 8 * 1024;
  uint8_t *a = (uint8_t *)heap_caps_malloc(BYTES, MALLOC_CAP_SPIRAM), *b = (uint8_t *)heap_caps_malloc(BYTES, MALLOC_CAP_SPIRAM);
  uint8_t *in = (uint8_t *)heap_caps_malloc(INNER, MALLOC_CAP_INTERNAL), *in2 = (uint8_t *)heap_caps_malloc(INNER, MALLOC_CAP_INTERNAL);
  if (!a || !b || !in || !in2) {
    Serial.println("[mem] no memory for the test");
  } else {
    powerFull();
    Serial.setTxTimeoutMs(100);
    auto rate = [](int64_t us, size_t bytes) { return us > 0 ? (double)bytes / (double)us : 0.0; };  // MB/s (bytes per microsecond)
    int64_t t = esp_timer_get_time();
    memset(a, 0x5a, BYTES);
    const int64_t fill = esp_timer_get_time() - t;
    t = esp_timer_get_time();
    memcpy(b, a, BYTES);
    const int64_t copy = esp_timer_get_time() - t;
    t = esp_timer_get_time();
    for (size_t i = 0; i < BYTES; i += 4096)  // a page at a time, as the core copies
      memcpy(b + i, a + (BYTES - 4096 - i), 4096);
    const int64_t pages = esp_timer_get_time() - t;
    t = esp_timer_get_time();
    uint32_t sum = 0;
    for (size_t i = 0; i < BYTES; i += 4)
      sum += *(const uint32_t *)(a + i);
    const int64_t read = esp_timer_get_time() - t;
    t = esp_timer_get_time();
    for (size_t i = 0; i < BYTES; i += INNER)
      memcpy(in, a + i, INNER);
    const int64_t toInner = esp_timer_get_time() - t;
    t = esp_timer_get_time();
    for (size_t i = 0; i < BYTES; i += INNER)
      memcpy(b + i, in, INNER);
    const int64_t fromInner = esp_timer_get_time() - t;
    t = esp_timer_get_time();
    for (size_t i = 0; i < BYTES; i += INNER)
      memcpy(in2, in, INNER);
    const int64_t inner = esp_timer_get_time() - t;
    Serial.printf("[mem] 256 KB, MB/s: PSRAM fill %.1f, PSRAM to PSRAM %.1f (a page at a time %.1f), PSRAM read %.1f, PSRAM to internal %.1f, "
                  "internal to PSRAM %.1f, internal to internal %.1f (sum %08x; CPU %u MHz)\n",
                  rate(fill, BYTES), rate(copy, BYTES), rate(pages, BYTES), rate(read, BYTES), rate(toInner, BYTES), rate(fromInner, BYTES),
                  rate(inner, BYTES), (unsigned)sum, (unsigned)getCpuFrequencyMhz());
    Serial.setTxTimeoutMs(0);
  }
  free(a);
  free(b);
  free(in);
  free(in2);
}

// The whole card to the PC and onto another card (tools/cardcopy.py). H holds the toy: it stands still, nothing reads or writes
// the card but the commands here, so every file is of one moment and the card can be changed (E, then m) with the board running.
// The time the toy stood still is paid back afterwards as any time off is. The hold ends by H or 15 minutes without a serial byte.
static bool cardHold = false;
constexpr uint32_t CARD_HOLD_MS = 15 * 60 * 1000;

static void cardCommand(int c) {
  const String path = c == 'O' || c == 'o' || c == 'D' ? Serial.readStringUntil('\n') : String();
  if (!pixFlashCardThere()) {
    Serial.println("[card] FAILED: the card was never started");
    return;
  }
  if (running && pix_power()) {
    Serial.printf("[%s] FAILED: the toy is on; wait until it has switched itself off\n", c == 'O' ? "sdget" : c == 'o' ? "sdcrc" : "card");
    return;
  }
  Serial.setTxTimeoutMs(200);
  if (c == 'H') {
    if (!running || stopped) {
      Serial.println("[card] no hold: the toy is not running");
    } else if (cardHold) {
      cardHold = false;
      Serial.printf("[card] hold ended: the toy goes on (the card %s)\n", pixFlashFailed() ? "does NOT answer" : "answers");
    } else {
      const int left = pixFlashWriteBack(-1);
      clocksSave();
      cardHold = left == 0;
      if (cardHold)
        Serial.println("[card] hold: the toy stands still, everything it changed is on the card");
      else
        Serial.printf("[card] NO hold: %d pages could not be written back\n", left);
    }
  } else if (c == 'E' || c == 'm') {
    if (running && !stopped && !cardHold)
      Serial.println("[card] FAILED: hold the toy first (H)");
    else if (c == 'E')
      pixFlashCardEject();
    else
      pixFlashCardMount();
  } else if (c == 'l') {
    pixFlashCardList();
  } else if (c == 'D') {
    // Only the board's own logs and the copy tool's test file: a card that is to get another card's files has a battery log of
    // its own within minutes, and F writes over nothing. Never anything that can hold a game.
    static const char *const MAY_GO[] = {"/pix_battery.csv", "/pix_battery_old.csv", "/pix_power.txt", "/cardcopy_test.bin"};
    bool may = false;
    for (const char *name : MAY_GO)
      may = may || path == name;
    may = may || (path.startsWith("/cardcopy_") && path.indexOf("..") < 0);  // (and what the tool's own tests made)
    pixFlashLock();
    const bool gone = may && (SD.remove(path.c_str()) || SD.rmdir(path.c_str()));
    pixFlashUnlock();
    Serial.printf("[card] %s %s\n", gone ? "removed" : may ? "could NOT remove" : "FAILED: D only removes the board's own logs, not", path.c_str());
  } else {
    if (running && !stopped && !cardHold)
      pixFlashWriteBack(-1);  // the game's image as it is now
    pixFlashCardSend(path.c_str(), c == 'o');
  }
  Serial.setTxTimeoutMs(0);
  lastSerialMs = millis();
}

static void console() {
  while (Serial.available()) {
    const int c = Serial.read();
    lastSerialMs = millis();
    if (c == 'H' || c == 'E' || c == 'm' || c == 'l' || c == 'O' || c == 'o' || c == 'D') {
      cardCommand(c);
      continue;
    }
    if (c == 'F' && !running) {  // a card without the game's image: the files can be put on it
      receivePicture(Serial.readStringUntil('\n'));
      continue;
    }
    if (c == '~' && running) {  // holds C long enough to open the menu, as '~' does in every app (TamaBoard's board_menu.h)
      menuSerialInject(MENU_KEY_C, MENU_SERIAL_OPEN_MS);
      Serial.println("[inject] C held 3.5 s (opens the menu)");
      continue;
    }
    if (c == 'Q' && (!running || stopped)) {
      Serial.println("[pix] restart asked for");
      delay(100);
      ESP.restart();
    }
    if (c == 'P' && running && !stopped) {
      profilerStart(xTaskGetCurrentTaskHandle());
    } else if (c == 'I' && running && !stopped) {
      benchIdleSkipsOff();
    } else if (c == 'N' && running && !stopped) {
      benchNativesOff();
    } else if (c == 'B' && running && !stopped) {
      bench(false);
    } else if (c == 'b' && running && !stopped) {
      bench(true);
    } else if (c == 'S' && running) {
      Serial.setTxTimeoutMs(50);  // asked for: every line of it, even if the USB buffer is full for a moment
      printStats();
      Serial.setTxTimeoutMs(0);
    } else if (c == 'n' && running) {
      printNatives();
    } else if (c == 'M' && running) {
      if (pix_power())
        Serial.println("[mem] the toy is on; M works once it has switched itself off");
      else
        memoryBench();
    } else if (c == 'Z' && running) {
      powerForcedUntilMs = millis() + POWER_FORCED_MS;
      lastSerialMs = millis() - POWER_AFTER_SERIAL_MS;  // this command itself does not hold the sleep off
      Serial.println("[pwr] light sleep allowed for 40 s even on USB power, once the toy has been off for 2 s (the USB port may drop)");
    } else if (c == 'W' && running) {
      const int left = pixFlashWriteBack(-1);
      clocksSave();
      Serial.printf("[pix] written back; %d pages could not be\n", left);
    } else if (c == 'R' && running) {
      if (pix_power())
        Serial.println("[pix] camera: the toy is on; R works once it has switched itself off");
      else
        cameraChooseRandom();  // prints the picture it starts with
    } else if (c == 'F' && running) {
      receivePicture(Serial.readStringUntil('\n'));
    } else if (c == 'L' && running) {
      delay(20);  // L1 / L0 switch the battery log; L alone prints it
      const int next = Serial.peek();
      if (next == '1' || next == '0')
        batlogSet(Serial.read() == '1');
      else
        batlogPrint();
    } else if (c == 'G' && running) {
      menuPrintGames();
    } else if (c == 'i' && running) {
      Serial.setTxTimeoutMs(200);
      screenRunJob(SURVEY_DUMP);
      Serial.setTxTimeoutMs(0);
    } else if (c == 'r' && running) {
      if (pix_power()) {
        Serial.println("[survey] the toy is on; r works once it has switched itself off");
      } else {
        Serial.setTxTimeoutMs(200);
        Serial.println("[survey] the charger off and on for about 45 s (key A or C stops it)...");
        screenRunJob(SURVEY_CHARGE);
        surveySave();
        Serial.setTxTimeoutMs(0);
      }
    } else if (c == 'c' && running) {
      if (pix_power()) {
        Serial.println("[card] the toy is on; c works once it has switched itself off");
      } else {
        Serial.setTxTimeoutMs(200);
        pixFlashCardReport();
        Serial.setTxTimeoutMs(0);
      }
    } else if (c == 'u' && running) {
      if (pix_power() || !powerSlow) {
        Serial.println("[survey] u works once the toy has been off for a few seconds");
      } else {
        Serial.setTxTimeoutMs(200);
        Serial.println("[survey] tests on USB power, about 90 s (key A or C stops them)...");
        screenRunJob(SURVEY_USB);
        surveySave();
        Serial.setTxTimeoutMs(0);
      }
    } else if (c == 'Y' && running) {
      surveyArmed = !surveyArmed;
      Serial.println(surveyArmed ? "[survey] armed: it starts once the toy is off and at rest, switches the charger off and waits for the USB "
                                   "cable to be pulled (best after two minutes or more; key A or C stops it). The panel says when to plug in again; then send y"
                                 : "[survey] disarmed");
    } else if (c == 'y' && running) {
      surveyPrint();
    } else if (c == 'v' || c == 'V') {
      // v: the key pins' interrupt settings (all 0 is right). V: arms and disarms them as a light sleep does, without sleeping,
      // and shows the settings after each step: the check that nothing is left behind.
      int ta, ea, tc, ec;
      if (c == 'V') {
        const gpio_num_t keyA = (gpio_num_t)PIN_BTN_A, keyC = (gpio_num_t)PIN_BTN_C;
        gpio_wakeup_enable(keyA, GPIO_INTR_LOW_LEVEL);
        gpio_wakeup_enable(keyC, GPIO_INTR_LOW_LEVEL);
        boardKeyPinState(&ta, &ea, &tc, &ec);
        Serial.printf("[pwr] key pins armed for a sleep: A type %d enable %d, C type %d enable %d\n", ta, ea, tc, ec);
        gpio_wakeup_disable(keyA);
        gpio_wakeup_disable(keyC);
        boardKeyPinState(&ta, &ea, &tc, &ec);
        Serial.printf("[pwr] key pins after the wake-up is disarmed: A type %d enable %d, C type %d enable %d\n", ta, ea, tc, ec);
        boardKeysNoInterrupt();
      }
      boardKeyPinState(&ta, &ea, &tc, &ec);
      Serial.printf("[pwr] key pins now: A type %d enable %d, C type %d enable %d (all 0 is right)\n", ta, ea, tc, ec);
    } else if (c == 'C') {
      pixFlashRestartCard("asked over serial");
    } else if (c == 'h') {
      Serial.println("[pix] S stats, W write changed pages and clocks now, C restart the card, L the battery log, G the games Game selection lists, B benchmark of the core alone (240 and "
                     "160 MHz), b benchmark as normal running, I the core alone with the idle skips off, N the same with the natives off then on, P profile core 1 for 3 s, n every native routine's counts, Z allow the light sleep on USB power for 40 s, v the key pins' interrupt settings (V: after arming and disarming them as a sleep does), l every file on the card, O/path a file to the PC, o/path its size and checksum, F/path,bytes a new file onto the card, H hold the toy still (H again: it goes on), E let go of the card, m start the card in the slot, D/path remove one of the board's own logs, Q restart (only when stopped), i the chips' settings, r the charger off and on (the cell's resistance), Y the power survey (charger off, then pull the cable when asked), y its results, "
                     "h help");
    }
  }
}

// What the sound task is told about the samples it gets: the toy's speed over the last second.
static void updateSupply(bool on) {
  static int64_t windowUs = 0;
  static uint64_t windowFrames = 0;
  static SoundSupply now = SOUND_SUPPLY_NONE;
  const int64_t t = esp_timer_get_time();
  if (!on) {
    now = SOUND_SUPPLY_NONE;
    windowUs = t;
    windowFrames = onFrames;
  } else if (t - windowUs >= 1000000) {
    const double speed = (double)(onFrames - windowFrames) * FRAME_US / (double)(t - windowUs);
    now = speed >= 0.95 ? SOUND_SUPPLY_FULL : SOUND_SUPPLY_SLOW;
    windowUs = t;
    windowFrames = onFrames;
  } else if (now == SOUND_SUPPLY_NONE) {
    now = SOUND_SUPPLY_SLOW;  // just woke or back from the menu: not known yet, and starting up is slow
  }
  soundSetSupply(now);
}

void loop() {
  static int64_t lastLoopUs = 0;
  const int64_t entered = esp_timer_get_time();
  if (lastLoopUs)
    tGap.add((uint32_t)(entered - lastLoopUs));
  lastLoopUs = entered;
  console();
  cameraPoll();
  const int colourTap = inputTakeColourTap();
  if (colourTap >= 0)
    cameraTapColour(colourTap);
  screenSetColourDots(running && cameraOn() && pix_power() && !downloadReaderOn());  // (a code-reading screen has the download list instead)
  profilerPoll();
  if (!running || stopped || cardHold) {
    static uint32_t saidMs = 0;
    if (stopped)
      stoppedCheckLeave();
    if (cardHold && millis() - lastSerialMs > CARD_HOLD_MS) {
      cardHold = false;
      Serial.println("[card] hold ended: nothing came over serial for 15 minutes");
      return;
    }
    if (millis() - saidMs > 5000) {  // which app this is, for a listener (the stats lines do not come now)
      saidMs = millis();
      Serial.println(cardHold ? "[pix] card hold" : "[pix] stopped");
    }
    delay(cardHold ? 5 : 20);
    return;
  }
  checkMenuHold();
  powerAmp();
  batlogPoll(pix_power() != 0, powerAsleepUs, powerSlowUs + (powerSlow ? esp_timer_get_time() - powerSlowSinceUs : 0));
  if (downloadPoll())  // the download list was shown: the toy stood still, and goes on from now
    dueUs = esp_timer_get_time();
  const int64_t t0 = esp_timer_get_time();
  updateSupply(pix_power());
  if (powerSlow && (pix_power() || inputMask() || screenMenuOpen()))
    powerFull();
  if (pix_power()) {
    if (!toyWasOn) {
      toyWasOn = true;
      screenSetToyOff(false);
    }
    if (t0 < dueUs) {
      delay(1);  // ahead of real time (the toy is idle most of the time): rest
    } else {
      if (t0 - dueUs > LET_TIME_SLIP_US) {  // too far behind: the toy's time slips, input stays live
        behindFrames += (t0 - dueUs) / FRAME_US;
        dueUs = t0;
      }
      runFrame();
      dueUs += FRAME_US;
      onFrames++;
      const int64_t behind = esp_timer_get_time() - dueUs;  // how late this frame's samples are: what the sound buffer has to cover
      if (behind > worstBehindUs)
        worstBehindUs = behind;
    }
    onUs += esp_timer_get_time() - t0;
  } else {
    if (toyWasOn) {
      toyWasOn = false;
      toyOffSinceMs = millis();
      screenSetToyOff(true);
      clocksSave();  // it has just saved itself too
      pixFlashRemember();
    }
    const int64_t owed = (t0 - dueUs) / FRAME_US + behindFrames;
    if (owed > 0)
      runOffFrames(owed);
    else
      powerRest();
  }
  if (!stopped && pixFlashWriteDue(WRITE_QUIET_MS)) {
    const int64_t t = esp_timer_get_time();
    pixFlashWriteBack(WRITE_PAGES_PER_PASS);
    tWrite.add(usSince(t));
  }
  checkStops(0);
  static uint32_t clockSavedMs = 0;
  if (millis() - clockSavedMs > CLOCK_SAVE_MS) {
    clockSavedMs = millis();
    clocksSave();
  }
  static uint64_t statsUs = 0;
  if (esp_timer_get_time() - statsUs > STATS_US) {
    statsUs = esp_timer_get_time();
    printStats();
  }
}
