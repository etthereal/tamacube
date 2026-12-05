#include "lifecycle.h"

#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_sleep.h>

#include "app.h"
#include "audio.h"
#include "battery_meter.h"
#include "bezel.h"
#include "buttons.h"
#include "display.h"
#include "emulation.h"
#include "game.h"
#include "meets.h"
#include "preview.h"
#include "romcard.h"
#include "snapshot.h"
#include "e0c6.h"
#include "tamago.h"
#include "ui.h"
#include "usbdrive.h"

constexpr uint32_t SAVE_TIMEOUT_MS = 6000;
constexpr uint8_t ESP_IMAGE_MAGIC = 0xE9;  // first byte of an app image

// The Smart app's slot, only if an app image is really in it.
static const esp_partition_t *smartPartition() {
  const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, NULL);
  uint8_t first = 0;
  return p && esp_partition_read(p, 0, &first, 1) == ESP_OK && first == ESP_IMAGE_MAGIC ? p : NULL;
}

// The Pix app's slot (app2), only if an app image is really in it. app2 is the old end of app0 (the table changed on 2026-11-11), so
// it may still hold the tail of an older, larger Tamagotchi app: the image's description block must be there too, not only its first byte.
static const esp_partition_t *pixPartition() {
  const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_2, NULL);
  uint8_t first = 0;
  esp_app_desc_t description;
  return p && esp_partition_read(p, 0, &first, 1) == ESP_OK && first == ESP_IMAGE_MAGIC &&
                 esp_ota_get_partition_description(p, &description) == ESP_OK
             ? p
             : NULL;
}

bool smartAppInstalled() {
  return smartPartition() != NULL;
}

bool lifecyclePlaysHere(bool meetsRom) {
#if defined(TAMA_BOARD_DEVKIT)
  (void)meetsRom;
  return true;  // the test unit has one program with every core
#elif defined(TAMA_APP_MEETS)
  return meetsRom;
#else
  return !meetsRom;
#endif
}

void lifecycleHandOver(bool meetsRom, const char *title) {
#if defined(TAMA_BOARD_DEVKIT)
  (void)meetsRom;
  (void)title;
#else
  const esp_partition_t *p =
    esp_partition_find_first(ESP_PARTITION_TYPE_APP, meetsRom ? ESP_PARTITION_SUBTYPE_APP_OTA_3 : ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
  uint8_t first = 0;
  esp_app_desc_t description;
  // an app image must really be there (the area was part of others and may hold what they left), and it must not be this one:
  // the wrong build written into the other area would hand the game back and forth for ever
  if (!p || p == esp_ota_get_running_partition() || esp_partition_read(p, 0, &first, 1) != ESP_OK || first != ESP_IMAGE_MAGIC ||
      esp_ota_get_partition_description(p, &description) != ESP_OK)
    return;
  Serial.printf("[launcher] %s is played by the %s app: restarting into it\n", title, meetsRom ? "Meets / On" : "Tamagotchi");
  prefs.putString("ldname", title);  // its loading screen, as after a switch
  Serial.flush();
  esp_ota_set_boot_partition(p);
  esp_restart();
#endif
}

bool pixAppInstalled() {
  return pixPartition() != NULL;
}

static const esp_partition_t *otherApp(SwitchKind kind) {
  return kind == SWITCH_SMART ? smartPartition() : kind == SWITCH_PIX ? pixPartition() : NULL;
}

static const char *otherAppName(SwitchKind kind) {
  return kind == SWITCH_PIX ? "Pix" : "Smart";
}

static bool isOtherApp(SwitchKind kind) {
  return kind == SWITCH_SMART || kind == SWITCH_PIX;
}

static void showText(const char *text, int x, int y, int size = 3) {
  gfx->setTextColor(RGB565_WHITE);
  gfx->setTextSize(size);
  gfx->setCursor(x, y);
  gfx->print(text);
}

// The Smart or Pix game was picked and its app is not on the chip.
static void showNotInstalled(SwitchKind kind) {
  if (!uiNotice("Not installed", kind == SWITCH_PIX ? "The Pix app" : "The Smart app")) {
    gfx->fillScreen(RGB565_BLACK);
    showText(kind == SWITCH_PIX ? "Pix app not installed" : "Smart app not installed", 60, 220);
  }
}

// The part of a save that goes to the card: the state file of the Tama-Go and of the first-generation handhelds, and every
// changed ROM page.
static void saveToCard(bool withSnapshot) {
  if (withSnapshot && game.isTamago)
    tamagoSave();  // the Tama-Go keeps its state next to the ROM on the card
  else if (withSnapshot && game.isE0c6)
    e0c6Save();    // so do the first-generation handhelds
  while (emulationPersistStep()) {}
}

// The game has something the card did not take (romcard.cpp: the card was pulled out, or hangs). Restarting now brings the game
// back as it was at the last save that arrived, which until 4 December is what happened, without a word. This says so and waits
// for the card, looking at the slot every second. B goes on without the save, and so do CARD_WAIT_MS with nobody there (a switch
// asked for over serial): nobody is held here. Plain text like "Saving...": a menu screen needs a canvas, and there may be no
// memory for one while a big game is loaded.
// Since 5 December it is a notice in the menus' look (ui.h: uiNotice, drawn in strips when memory is short); the plain text is what
// is left for when there is no memory even for a strip.
constexpr uint32_t CARD_WAIT_MS = 120000;

// A save waits and the card is not there to take it.
static bool saveStuck() {
  return cardSavePending() && !cardSaveWaits();
}

static void waitForCard(bool withSnapshot) {
  Serial.println("[save] the card does not answer and the game is not saved: waiting for the card (B, or 2 minutes: on without it)");
  boardLoadingForget();  // (a switch's loading screen: its task must not draw over this)
  gfx->fillScreen(RGB565_BLACK);
  if (!uiNotice("Can't save", nullptr, "The microSD card is not answering.", "Put it back in to save your game.", "go on without saving")) {
    showText("Can't save", 150, 150);
    showText("The microSD card is not answering.", 36, 204, 2);
    showText("Put it back in to save your game.", 42, 230, 2);
    showText("B: go on without saving", 102, 300, 2);
  }
  const uint32_t start = millis();
  uint32_t lookedMs = start;
  int looks = 0;
  bool released = false;  // B chose what led here: it counts once it has been let go
  for (;;) {
    if (!(buttonsNow() & KEY_B)) {
      released = true;
    } else if (released) {
      Serial.println("[save] B: going on without the save");
      break;
    }
    if (millis() - start > CARD_WAIT_MS) {
      Serial.println("[save] nobody there: going on without the save");
      break;
    }
    if (millis() - lookedMs >= 1000) {
      lookedMs = millis();
      if (cardLook(true, ++looks % 10 == 0)) {  // (every tenth with the card library's own start, in case the quick look misses a card)
        saveToCard(withSnapshot);
        if (!saveStuck()) {  // (a write that failed again has let the card go again)
          Serial.println("[save] the card is back: saved");
          break;
        }
      }
    }
    delay(20);
  }
  gfx->fillScreen(RGB565_BLACK);
}

// Saves the running game: the state snapshot (not for the Meets, which has none) and every changed ROM page. `ask`: when the
// card did not take it, the owner is told and the card waited for (waitForCard); true when that screen was shown.
static bool saveGame(bool withSnapshot, bool ask = true) {
  if (!romIsOpen())  // no game (no card): a snapshot now would be of nothing, over a real one
    return false;
  cardLook(true);  // a card that had stopped answering: looked for now, not when its next look is due
  previewSave();   // its picture in the game list: as it was left
  if (withSnapshot && !game.isTamago && !game.isE0c6 && !game.isMeets)
    snapshotSaveBlocking(SAVE_TIMEOUT_MS);
  if (game.isMeets)
    meetsSaveClock();  // its clock chip goes on counting while it is away
  saveToCard(withSnapshot);
  if (!saveStuck())
    return false;
  if (!ask) {
    Serial.println("[save] the card does not answer: going on without the save");
    return false;
  }
  waitForCard(withSnapshot);
  return true;
}

// What a switch goes to, for the loading screen: the title the card scan gave the file, else its file name.
static void targetName(const SwitchRequest &request, char *out, size_t bytes) {
  if (isOtherApp(request.kind)) {
    strlcpy(out, otherAppName(request.kind), bytes);
    return;
  }
  if (request.kind == SWITCH_RELOAD) {
    strlcpy(out, gameName(), bytes);
    return;
  }
  for (int i = 0; i < cardRomCount; i++) {
    if (!strcmp(cardRoms[i].path, request.path)) {
      strlcpy(out, ROM_PROFILES[cardRoms[i].profile].title, bytes);
      return;
    }
  }
  const char *slash = strrchr(request.path, '/');
  strlcpy(out, slash ? slash + 1 : request.path, bytes);
  char *dot = strrchr(out, '.');
  if (dot)
    *dot = 0;
}

// The loading screen from the moment a game is picked; its name is kept for the app that starts next ("ldname").
static void showSwitching(const SwitchRequest &request) {
  char name[32];
  targetName(request, name, sizeof name);
  prefs.putString("ldname", isOtherApp(request.kind) ? "" : name);  // the Smart and Pix apps name themselves
  boardLoadingForget();
  boardLoadingShow(gfx, name);
  boardLoadingProgress(gfx, 5);
}

void lifecycleSwitch(const SwitchRequest &request) {
  const bool app = isOtherApp(request.kind);  // the Smart or the Pix: another program on the chip
  const bool reload = request.kind == SWITCH_RELOAD;
  Serial.printf("[swap] saving %s, switching to %s%s\n", gameName(), app ? "Tamagotchi " : "",
                app ? otherAppName(request.kind) : request.path);
  if (!app)
    prefs.putString("sdpath", request.path);
  // The other game starts with a reset-button press (see setup()), and so does this one when the owner comes back to it from the Smart
  // or Pix app: every game is left and found again the same way (the owner, 5 December).
  prefs.putBool("rst", true);
  showSwitching(request);
  if (saveGame(!reload))     // a reload drops the snapshot: the game starts from its reset
    showSwitching(request);  // (the card notice was on the panel: the loading screen again)
  boardLoadingProgress(gfx, 15);
  if (reload) {
    snapshotWipe();
    if (game.isTamago)
      tamagoWipeSave();
    if (game.isE0c6)
      e0c6WipeSave();
  }
  romClose();  // the card file is complete before the restart
  if (app) {
    const esp_partition_t *partition = otherApp(request.kind);
    if (!partition || esp_ota_set_boot_partition(partition) != ESP_OK) {
      Serial.printf("[swap] could not select the %s app\n", otherAppName(request.kind));
      boardLoadingForget();
      showNotInstalled(request.kind);
      prefs.putBool("rst", false);  // nothing was left: the same game goes on as it was
      delay(2500);
    }
  }
  boardLoadingProgress(gfx, 20);
  boardAudioOff();  // the speaker amplifier off before the restart: no pop
  delay(100);
  boardLoadingBeforeRestart();  // the loading screen stays on the panel through the restart
  ESP.restart();
  for (;;)
    delay(1000);
}

#ifndef TAMA_APP_MEETS  // (the Meets / On app has no USB drive: it hands over to this one, below)
// The app the drive runs for: none (this app's own menu, its game is saved here), or the Meets / On, Smart or Pix app, which saved its
// own game before it restarted into this one (TamaBoard's board_games.h); no game is loaded here then.
static uint8_t driveFor = BOARD_USB_FROM_NONE;

bool lifecycleDriveFor(uint8_t from) {
  // From here on the app that asked is what the chip starts, whatever ends the session: C, the PC's eject, a crash, the power cut.
  if (!boardUsbHandBack(from))
    return false;
  driveFor = from;
  return true;
}

bool lifecycleDriveBegin() {
  if (!usbDriveCardPresent())
    return false;
  if (driveFor == BOARD_USB_FROM_NONE) {
    audioSilence();
    saveGame(true);  // the snapshot and every changed ROM page, as for a switch
    romClose();      // the card file is complete: the PC gets the card as it is
  }
  prefs.putString("usbend", "running");  // still this at the next start: the session never ended on its own (a crash, the power cut)
  return usbDriveStart();
}

void lifecycleDriveEnd(const char *why) {
  Serial.println("[usb] leaving: the board restarts");
  prefs.putString("usbend", why);  // (the serial port is the drive's: the next start says it)
  if (driveFor == BOARD_USB_FROM_NONE) {
    prefs.putString("sdpath", game.path);  // the same game, resumed as it was (no reset-button press)
    prefs.putBool("rst", false);
  }
  boardAudioOff();
  usbDriveStop();  // before the restart: the port's owner survives it (usbdrive.h)
  delay(300);
  ESP.restart();
  for (;;)
    delay(1000);
}
#else
// The Meets / On app: the Tamagotchi app runs the drive (it is told who asked) and restarts into this app afterwards, which loads
// the same game again (the NVS key "sdpath" still names it).
void lifecycleDriveHandOver() {
  if (!boardUsbHandOver(prefs, BOARD_USB_FROM_MEETS))
    return;  // the Tamagotchi app is not on the chip: nothing changed
  Serial.println("[usb] Load files via USB: saving, then the Tamagotchi app runs the drive");
  audioSilence();
  saveGame(true);
  romClose();  // the card file is complete before the restart
  boardAudioOff();
  delay(100);
  ESP.restart();
  for (;;)
    delay(1000);
}
#endif

void lifecycleBootPick(const SwitchRequest &request) {
  if (isOtherApp(request.kind)) {
    Serial.printf("[swap] back to the %s app\n", otherAppName(request.kind));
    showSwitching(request);
    const esp_partition_t *app = otherApp(request.kind);
    if (app && esp_ota_set_boot_partition(app) == ESP_OK) {
      boardAudioOff();
      delay(100);
      boardLoadingBeforeRestart();
      ESP.restart();
    }
    Serial.printf("[swap] could not select the %s app\n", otherAppName(request.kind));
    boardLoadingForget();
    showNotInstalled(request.kind);
    delay(2500);
  } else if (request.kind == SWITCH_ROM) {
    showSwitching(request);
    prefs.putString("sdpath", request.path);
    prefs.putBool("rst", true);  // like any switch: the game starts with a reset-button press
  }
}

void lifecycleResume() {
  buttonsClear();
  // The game comes back at once; a key still held from closing the menu counts again once let go. C closes it by its hold, B by the
  // menu's Back row or by picking the running game in the list (24 November: only C was held back, and that B pressed B in the game).
  buttonsSwallowUntilReleased(KEY_A | KEY_B | KEY_C);
  displayResumeOutOfSight();  // classic games and the Tama-Go: shown when whole, not drawn before the eyes
  gfx->fillScreen(RGB565_BLACK);
  bezelDirty = true;
  emuReanchorClock();
  renderLcd(true);
  batteryMeterInvalidate();
}

void lifecycleRestart() {
  Serial.println("[launcher] saving and restarting");
  gfx->fillScreen(RGB565_BLACK);
  saveGame(true, false);  // asked for over serial (the web app's install): never held up by a missing card
  boardAudioOff();
  delay(100);
  ESP.restart();
  for (;;)
    delay(1000);
}

void lifecyclePowerOff() {
  Serial.println("[power] switching off");
  audioSilence();
  boardAudioOff();
  if (!uiNotice("Saving...")) {
    gfx->fillScreen(RGB565_BLACK);
    showText("Saving...", 150, 220);
  }
  saveGame(true);
  romClose();
  // Switched on again, a colour game starts with a reset-button press like after a game switch (setup()): its own WAIT, then LOAD / RESET.
  // The Meets and the On have always come back that way (CONTINUE). The classics, the Tama-Go and the Friends go on from their saved state.
  prefs.putBool("rst", true);
  delay(300);
  gfx->fillScreen(RGB565_BLACK);
  gfx->setBrightness(0);
  delay(100);
  pmuSoftOff();  // on battery everything goes dark; B wakes it
  delay(2000);
  Serial.println("[power] still powered (USB): deep sleep, A or C wakes it");
  esp_sleep_enable_ext1_wakeup((1ULL << PIN_BTN_A) | (1ULL << PIN_BTN_C), ESP_EXT1_WAKEUP_ANY_LOW);
  esp_deep_sleep_start();
}
