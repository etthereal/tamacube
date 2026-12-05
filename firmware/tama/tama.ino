// Tamagotchi emulator for the Waveshare ESP32-S3-Touch-AMOLED-2.16.
//
// Plays ROM dumps of Tamagotchi handhelds that sit on the microSD card: Plus Color, iD L, iD, 4U, P's and Meets. The
// emulator cores come from tamaemu by maragotchi (GPL-3.0, src/core) and a Meets core of our own (src/meets); everything
// else is in src/app. This file only starts things in order and runs the main loop.
#include "hal/usb_serial_jtag_ll.h"
#include <Arduino.h>
#include <TamaBoard.h>

#include "src/app/app.h"
#include "src/app/audio.h"
#include "src/app/buttons.h"
#include "src/app/console.h"
#include "src/app/core_exports.h"
#include "src/app/display.h"
#include "src/app/e0c6.h"
#include "src/app/emulation.h"
#include "src/app/game.h"
#include "src/app/link.h"
#include "src/app/meets.h"
#include "src/app/menus.h"
#include "src/app/petting.h"
#include "src/app/power.h"
#include "src/app/preview.h"
#include "src/app/romcard.h"
#include "src/app/setup_wizard.h"
#include "src/app/tutorial.h"
#include "src/app/snapshot.h"
#include "src/app/tamago.h"
#include "src/app/version.h"

SET_LOOP_TASK_STACK_SIZE(16 * 1024);

// ---- choosing and loading the ROM -------------------------------------------------------------------------------------------

// The ROM to run: the last one played, else one from the card (Plus Color first on a new board). Waits for a card
// with ROMs, answering file uploads from the PC meanwhile. Returns the ROM's profile.
static int loadRom() {
  for (;;) {
    char path[sizeof game.path];
    strlcpy(path, prefs.getString("sdpath", "").c_str(), sizeof path);
    if (!path[0]) {
      const bool cardReadable = cardScan();
      int pick = -1;
      const bool filesComing = consoleUsedLately();  // the PC is still putting files on the card: the game waits until it is done
      for (int i = 0; i < cardRomCount && pick < 0 && !filesComing; i++) {
        if (!strcmp(ROM_PROFILES[cardRoms[i].profile].device, "plus-color"))
          pick = i;
      }
      if (pick < 0 && cardRomCount > 0 && !filesComing)
        pick = 0;
      if (pick < 0) {
        gameSelect("");  // no game: the menus work without one
        game.profile = -1;
        SwitchRequest request;
        if (menuRunNoGame(&request, cardReadable))
          lifecycleBootPick(request);
        continue;
      }
      strlcpy(path, cardRoms[pick].path, sizeof path);
      prefs.putString("sdpath", path);
    } else if (cardFindMoved(path, sizeof path)) {  // the owner moved it into a folder of /roms
      prefs.putString("sdpath", path);
    }
    gameSelect(path);
    menuScreenWake();  // the "no game" screen may have gone dark (board_menu.h): the game starts lit
    Serial.printf("[launcher] starting %s\n", path);
    int profile;
    if (romLoad(path, &profile)) {
      // Only the Epson games keep snapshots. The Meets / On, Tama-Go / Friends and first-generation games save to the card, so they take
      // no place, and give back one they hold: until 28 November they each took one, and going through the nine classics pushed the
      // P's, iD L and Plus Color snapshots out.
      const char *device = ROM_PROFILES[profile].device;
      if (strcmp(device, "meets") && strcmp(device, "tamago") && strcmp(device, "friends") && strcmp(device, "e0c6")) {
        if (romIsOpen() && strcmp(path, FLASH_ROM_PATH))
          cardFollowMovedSnapshot(path);
        snapshotSelectGame(game.hash);
      } else {
        snapshotForgetGame(game.hash);
      }
      return profile;
    }
    prefs.putString("sdpath", "");  // missing or not a ROM: look again
  }
}

// Brings the emulated handheld up: from the saved game if there is one, else from its reset.
static void startEmulator(const DeviceProfile *device) {
  E->dev = *device;
  E->cmu.osc3_hz = device->osc3_hz;
  E->auto_touch = true;
  E->rom = NULL;  // every ROM granule is in E->ovl
  E->auto_link = true;
  gameApplyRomPatches();  // before the saved game is restored: the restore keeps the overlay pointers

  const bool pressResetAfterSwitch = prefs.getBool("rst", false);
  prefs.putBool("rst", false);
  if (game.isMeets) {
    meetsStart();
  } else if (game.isTamago) {
    tamagoStart(pressResetAfterSwitch);
  } else if (game.isE0c6) {
    e0c6Start();
  } else if (snapshotLoad()) {
    E->dev = *device;  // the saved copy's name pointers are from the firmware that saved it
    Serial.printf("[emu] resumed, pc=%08x cycles=%llu\n", (unsigned)E->pc, (unsigned long long)E->cycles);
    if (pressResetAfterSwitch) {  // just switched ROMs: press the reset button on the restored game (RAM is kept)
      E->pending_irq = 0;
      E->pending_level = 0;
      E->wake_req = false;
      cpu_reset(E);
      memset(E->lcd.gram, 0,
             sizeof E->lcd.gram);  // the restored picture would show while the firmware draws its own "WAIT"
      Serial.printf("[emu] reset button pressed after the switch, pc=%08x\n", (unsigned)E->pc);
    }
  } else {
    E->dev = *device;
    E->cmu.osc3_hz = device->osc3_hz;
    E->auto_touch = true;
    E->rom = NULL;
    cpu_reset(E);
    Serial.printf("[emu] cold start, reset vector -> %08x\n", (unsigned)E->pc);
  }
}

// ---- Arduino entry points ---------------------------------------------------------------------------------------------------

void setup() {
  consoleBootMark("begin");
  // The chip's one USB PHY belongs to the serial / JTAG port again before anything else. "Load files via USB" hands it to the USB drive,
  // and which controller owns it survives a restart of the program: a restart that did not come through the drive's own way out (a crash)
  // left the board gone from the PC until its power was cut (27 November). Harmless when it is already there.
  usb_serial_jtag_ll_phy_enable_external(false);
  Serial.setRxBufferSize(
      8192);  // link frames from the PC bridge arrive at ~20 KB/s; overflow would misalign them into commands
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);  // never block the emulator when no serial monitor is attached
  delay(300);
  Serial.printf("\n[tama] Tama-emu32 %s boot\n", TAMA_EMU32_VERSION);
#ifdef TAMA_APP_MEETS
  Serial.println("[tama] this is the Meets / On app (app3)");  // src/flavor.h
#endif

  consoleBootMark("gfx");
  displayBegin();
  consoleBootMark("wire");
  boardBegin();
  boardSetSystemClock();  // the card's files get the real date when the board writes them
  consoleBootMark("pmu");
  if (!snapshotInit())
    fatalScreen("partition table missing");
  prefs.begin("tama", false);
  menuLoadLook();  // the Menu colour, before the setup screens draw
  buttonsReloadRotation();
  displayAllocBand();  // the setup screens use the display's band buffer
  touchBegin();
  const bool firstSetup = boardNeedsFirstRunSetup();
  setupWizardRunIfNeeded();  // first boot: screen direction, menu colour, then touch calibration
  // The short tour, once per TUTORIAL_VERSION: after the first setup, and once more on a board updated from a build with an older one.
  // 2 (the owner, 2 December): the reworded pages, the Shake page and the eight colours: every board sees it again. ("tutdone" was 1.)
  constexpr uint8_t TUTORIAL_VERSION = 2;
  if (prefs.getUChar("tutver", 0) < TUTORIAL_VERSION) {
    tutorialRun(nullptr, !firstSetup);  // its Menu colour page only where the setup has not just asked
    prefs.putUChar("tutver", TUTORIAL_VERSION);
    prefs.remove("tutdone");
  }
  // A switch named the game: the loading screen again as soon as the panel is up (the restart blanked it), until the game runs. Once:
  // a later power-on names none.
  const String switchedTo = prefs.getString("ldname", "");
  if (switchedTo.length()) {
    prefs.putString("ldname", "");
    boardLoadingShow(gfx, switchedTo.c_str());
    boardLoadingProgress(gfx, 20);
  }

  // The emulator state is large and must be one block: take it before anything else fragments memory.
  Serial.printf("[mem] boot: internal free %u, largest block %u\n",
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
  E = (Emu *)heap_caps_calloc(1, sizeof(Emu), MALLOC_CAP_SPIRAM);
  if (!E)
    fatalScreen("no memory for emulator");
  displayAllocBand();  // the display's band buffer needs internal DMA RAM
  if (!boardLoadingUp())  // (the loading screen stays up)
    gfx->fillScreen(RGB565_BLACK);

#ifndef TAMA_APP_MEETS
  // "Load files via USB" in the Meets / On, Smart or Pix app's menu: this app has the USB drive. It runs it now, before any game is
  // loaded, and restarts into the app that asked (menus.cpp). Once: the note is taken off first.
  const uint8_t usbFrom = prefs.getUChar(BOARD_USB_FROM_KEY, BOARD_USB_FROM_NONE);
  if (usbFrom != BOARD_USB_FROM_NONE) {
    prefs.remove(BOARD_USB_FROM_KEY);
    gameSelect("");  // no game: the menu's screens work without one
    game.profile = -1;
    boardLoadingForget();
    menuRunUsbFor(usbFrom);  // returns only when that app is gone from the chip
  }
#endif

  if (prefs.getBool("pickgame", false)) {  // "Game selection" in the Smart or Pix app: the list first, before any game is loaded
    prefs.putBool("pickgame", false);
    const bool fromSmart = prefs.getBool("fromsmart", false);  // the Smart app opened it: the Smart is marked as being played
    prefs.putBool("fromsmart", false);
    const bool fromPix = !fromSmart && prefs.getBool("frompix", false);  // the same for the Pix app
    prefs.putBool("frompix", false);
    strlcpy(game.path, prefs.getString("sdpath", "").c_str(), sizeof game.path);  // the last game played resumes if picked
    SwitchRequest request;
    boardLoadingForget();  // the list takes the panel
    if (!menuRunGameList(&request, fromSmart, fromPix))
      request.kind = fromPix ? SWITCH_PIX : SWITCH_SMART;  // C goes back to where the list was opened from, like every other menu
    lifecycleBootPick(request);  // a game from the card: it puts up the loading screen
    if (!boardLoadingUp())
      gfx->fillScreen(RGB565_BLACK);
  }
  const int profile = loadRom();
  gameSetProfile(profile);
  Serial.printf("[emu] sizeof(Emu)=%u in PSRAM\n", (unsigned)sizeof(Emu));
  Serial.printf("[mem] internal free %u, largest block %u\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

  consoleBootMark("alloc");
  if (!displayAllocBand() || !displayAllocFrameCopy())
    fatalScreen("no memory for framebuffer");

  rtc_wall_us = []() -> uint64_t { return (uint64_t)esp_timer_get_time(); };  // the game's calendar follows real time
  // The Meets, the Tama-Go and the first-generation handhelds are not S1C33 chips: any device profile does, its core is not used.
  const DeviceProfile *device = device_find((game.isMeets || game.isTamago || game.isE0c6) ? "ps" : ROM_PROFILES[profile].device);
  startEmulator(device);
  Serial.printf("[cpu] host %u MHz\n", (unsigned)getCpuFrequencyMhz());

  consoleBootMark("pre-audio");
  audioBegin();
  boardMicOff();  // nothing here listens
  pettingBegin();
  consoleBootMark("audio-done");

  emulationBegin();
  consoleBootMark("end-setup");
  boardLoadingForget();  // the game takes the panel
  gfx->fillScreen(RGB565_BLACK);
  renderLcd(true);
  // The game's clock starts now, after the panel work: started before it, the game began a few hundred ms behind, ran ahead to catch
  // up, and the sound sped up to follow (the P's start-up tune played fast, 20 November).
  emuReanchorClock();
}

void loop() {
  powerTestLogTick();
  powerTestAutoTick();
  previewTick();  // the game's picture for the game list
  if (game.isMeets) {
    meetsLoop();
    consolePoll();
    return;
  }
  if (game.isTamago) {
    tamagoLoop();
    consolePoll();
    return;
  }
  if (game.isE0c6) {
    e0c6Loop();
    consolePoll();
    return;
  }
  emulationLoop();
  consolePoll();
  powerSaveTick();
}
