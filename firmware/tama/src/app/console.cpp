#include "console.h"

#include "usbdrive.h"

#include <SD.h>
#include <esp_rom_crc.h>
#include <esp_heap_caps.h>
#include <soc/gpio_reg.h>
#include <soc/io_mux_reg.h>

#include "app.h"
#include "audio.h"
#include "battery_meter.h"
#include "buttons.h"
#include "core_exports.h"
#include "dlc.h"
#include "display.h"
#include "emulation.h"
#include "game.h"
#include "lifecycle.h"
#include "link.h"
#include "meets.h"
#include "meets_ble.h"
#include "petting.h"
#include "power.h"
#include "preview.h"
#include "romcard.h"
#include "snapshot.h"
#include "e0c6.h"
#include "tamago.h"
#include "boardtime.h"
#include "../e0c6/e0c6_glue.h"
#include "spinwait.h"
#include "shake.h"
#include "cardlabel.h"
#include <TamaBoard.h>
#include <board_games.h>
#include "version.h"

constexpr uint8_t BRIDGE_FRAME_START = 0xA5;  // a link record from the PC bridge: A5 5A + 16 bytes
constexpr uint32_t BRIDGE_QUIET_MS = 3000;    // while bridge frames flow, only harmless commands are accepted

static uint32_t lastInputMs = 0;
constexpr uint32_t WEB_SESSION_MS = 8000;  // the web page repeats "@1" every 2 s; without it the notice goes away
static uint32_t webSessionUntilMs = 0;
static uint32_t lastBridgeFrameMs = 0;
static bool wipeArmed = false;
static char bootLog[600];

uint32_t consoleLastInputMs() {
  return lastInputMs;
}

void consoleBootMark(const char *what) {
  const size_t n = strlen(bootLog);
  snprintf(bootLog + n, sizeof bootLog - n, "%s=%lu ", what, (unsigned long)millis());
}

void consolePrintBootLog() {
  if (!bootLog[0])
    return;
  Serial.print("[boot] ");
  Serial.println(bootLog);
  bootLog[0] = 0;
}

// ---- helpers ----------------------------------------------------------------------------------------------------------------

// Sends `size` bytes without overrunning the USB buffer.
static void writeBinary(const uint8_t *data, size_t size) {
  for (size_t o = 0; o < size; o += 64) {
    const size_t chunk = min<size_t>(64, size - o);
    while ((size_t)Serial.availableForWrite() < chunk)
      delay(1);
    Serial.write(data + o, chunk);
  }
}

static void sendImage(const char *tag, const uint16_t *pixels, int w, int h) {
  char header[40];
  const int n = snprintf(header, sizeof header, "[%s] %d %d#", tag, w, h);
  Serial.write((const uint8_t *)header, n);
  writeBinary((const uint8_t *)pixels, (size_t)w * h * 2);
}

// ---- commands valid in every game -------------------------------------------------------------------------------------------

static void cmdInjectKey(int key) {
  buttonsInject(key == 'a' ? KEY_A : key == 'b' ? KEY_B : KEY_C, 150);
  Serial.printf("[inject] button %c\n", key);
}
static void cmdInjectHoldC(int) {
  buttonsInject(KEY_C, MENU_SERIAL_OPEN_MS);
  Serial.println("[inject] C held 3.5 s (opens the menu)");
}
static void cmdToneLog(int) {
  audioToneLogging = !audioToneLogging;
  Serial.println(audioToneLogging ? "[tone] logging on" : "[tone] logging off");
}
// "@1": the web page is connected (the board wakes its screen and shows a notice); "@0": it let go. The page repeats "@1" while idle.
static void cmdWebSession(int) {
  Serial.setTimeout(100);
  uint8_t state = 0;
  const bool got = Serial.readBytes(&state, 1) == 1;
  Serial.setTimeout(1000);
  if (!got || (state != '0' && state != '1'))
    return;
  if (state == '1') {
    webSessionUntilMs = millis() + WEB_SESSION_MS;
    if (!displayWebSession()) {
      powerWakePanel();
      displayShowWebSession(true);
      Serial.println("[web] connected: notice on screen");
    }
  } else if (displayWebSession()) {
    webSessionUntilMs = 0;
    displayShowWebSession(false);
    Serial.println("[web] disconnected");
  }
}
static void keepWebSession() {  // a long transfer keeps the board from reading the page's "@1"
  if (displayWebSession())
    webSessionUntilMs = millis() + WEB_SESSION_MS;
}
static void cmdUpload(int) {
  cardReceiveFile();
  keepWebSession();
}
static void cmdDownload(int) {
  cardSendFile();
  keepWebSession();
}
static void cmdSwitchRom(int) {  // r/path: save the running game and start another ROM from the card
  String path = Serial.readStringUntil('\n');
  path.trim();
  if (!path.startsWith("/") || path.length() >= sizeof(SwitchRequest::path) || !SD.exists(path.c_str())) {
    Serial.printf("[swap] not on the card: %s\n", path.c_str());
    return;
  }
  SwitchRequest request = {SWITCH_ROM, {0}};
  strlcpy(request.path, path.c_str(), sizeof request.path);
  lifecycleSwitch(request);
}
static void cmdForgetLanguage(int) {  // A/path: that game asks English or Japanese again on its next start (e0c6.cpp)
  String path = Serial.readStringUntil('\n');
  path.trim();
  if (path.isEmpty())
    path = game.path;  // "A" alone: the running game
  else if (path[0] != '/')
    path = "/" + path;  // the card's paths start at its root, as the game list keeps them ("roms/x.bin" is "/roms/x.bin")
  char key[24];
  snprintf(key, sizeof key, "eng%08x", (unsigned)romPathHash(path.c_str()));  // the key gameSaveSetting("eng") uses for that ROM
  const bool had = prefs.isKey(key);
  prefs.remove(key);
  Serial.printf("[settings] language answer for %s (%s): %s\n", path.c_str(), key,
                had ? "forgotten, it asks again" : "none was kept (the path must be as [roms] playing file prints it)");
}
static void cmdDelete(int) {
  cardDeleteFile();
  keepWebSession();
}
static void cmdCardList(int) {
  cardListAll();
  keepWebSession();
}
static void cmdCardMove(int) {
  cardMoveFile();
  keepWebSession();
}
// A line of a list, sent only once the USB buffer has room for it. The port never waits (tama.ino: TX timeout 0, so a game is not held
// up with no monitor attached) and drops what does not fit: the game list's lines, printed in one burst, lost three to five in ten on
// the way to the web page, which then showed only some of the card's games (30 November). Nobody reading: given up after 0.2 s.
static void listLine(const char *format, ...) {
  char line[200];
  va_list args;
  va_start(args, format);
  const int n = vsnprintf(line, sizeof line, format, args);
  va_end(args);
  const size_t size = n < 0 ? 0 : min<size_t>((size_t)n, sizeof line - 1);
  for (size_t o = 0; o < size; o += 64) {
    const size_t chunk = min<size_t>(64, size - o);
    const uint32_t since = millis();
    while ((size_t)Serial.availableForWrite() < chunk && millis() - since < 200)
      delay(1);
    Serial.write((const uint8_t *)line + o, chunk);
  }
}

// The folder of /roms a game belongs in (TamaBoard's ROM_FOLDERS: one for each family, and for the Tama-Go and the Friends), or null.
static const char *familyFolderOf(const CardRom &r) {
  if (r.group != BOARD_GROUP_NONE)
    return boardGroupName(r.group);
  const char *title = ROM_PROFILES[r.profile].title;
  return !strcmp(title, "Tama-Go") || !strcmp(title, "Friends") ? title : nullptr;
}

static void cmdRomList(int) {
  Serial.printf("[roms] now playing %s\n", gameName());
  Serial.printf("[roms] playing file %s\n", game.path);  // the name above is cut at 23 characters: tools match the file by this
  cardScan();
  Serial.printf("[roms] microSD: %d .bin file(s)\n", cardRomCount);
  for (int i = 0; i < cardRomCount; i++) {
    // the title is for people; "[device]" says what the ROM is (the emulator profile its content matched), for tools: the web page decides
    // by it which pretend Tamagotchi can link (a title like "iD L E" was turned away as not an iD L, 23 November)
    if (cardRoms[i].profile >= 0)
      listLine("[roms]   %s -> %s [%s]\n", cardRoms[i].path, ROM_PROFILES[cardRoms[i].profile].title, ROM_PROFILES[cardRoms[i].profile].device);
    else
      listLine("[roms]   %s -> not a ROM I know\n", cardRoms[i].path);
  }
  // Which folder of /roms each belongs in (the web page files a new game there; a Meets and an On are told apart here, not by title).
  // Lines of their own, after the list: a page from before 30 November reads the list as it always did.
  for (int i = 0; i < cardRomCount; i++) {
    const char *folder = cardRoms[i].profile >= 0 ? familyFolderOf(cardRoms[i]) : nullptr;
    if (folder)
      listLine("[family] %s = %s\n", cardRoms[i].path, folder);
  }
  cardPrintFiles();
}
static void cmdVersion(int) {
  Serial.printf("[mem] internal RAM free %u, lowest since start %u%c", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL), 10);
#ifndef TAMA_APP_MEETS
  usbDriveBootReport();  // after a "Load files via USB" session: what the drive took
  if (prefs.isKey("usbend")) {  // how the last session ended ("running": it never did on its own)
    Serial.printf("[usb] last drive session ended: %s%c", prefs.getString("usbend", "").c_str(), 10);
    prefs.remove("usbend");
  }
#endif
  Serial.printf("[mem] PSRAM free %u, largest block %u\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
  Serial.printf("[tama] Tama-emu32 %s, built %s %s, game %s (%s)\n", TAMA_EMU32_VERSION, __DATE__, __TIME__, gameName(),
                ROM_PROFILES[game.profile].title);
  Serial.printf("[keys] A pin %d, C pin %d (1 = up), held %u, io_mux %08x %08x, pin cfg %08x %08x (wake-up armed if not 0), gpio in %08x, "
                "enable %08x\n",
                digitalRead(PIN_BTN_A), digitalRead(PIN_BTN_C), (unsigned)buttonsHeld(), (unsigned)REG_READ(IO_MUX_GPIO0_REG),
                (unsigned)REG_READ(IO_MUX_GPIO18_REG), (unsigned)REG_READ(GPIO_PIN0_REG), (unsigned)REG_READ(GPIO_PIN18_REG),
                (unsigned)REG_READ(GPIO_IN_REG), (unsigned)REG_READ(GPIO_ENABLE_REG));
}
static void cmdTouchCalibration(int) {
  touchPrintCalibration();
}

// The picture as the handheld drew it, 128x128 RGB565 (plus the petting hearts for Plus Color).
static void cmdScreenshot(int) {
  static uint16_t *image = nullptr;
  // In PSRAM: it is kept for the next capture, and 42 KB of internal memory taken for good left the Meets' Bluetooth radio too little
  // to start (COM6, 30 November: 69 KB free after a few captures, the radio refused)
  if (!image)
    image = (uint16_t *)heap_caps_malloc(GRAM_W * GRAM_H * 2, MALLOC_CAP_SPIRAM);
  if (!image)
    image = (uint16_t *)heap_caps_malloc(GRAM_W * GRAM_H * 2, MALLOC_CAP_8BIT);
  int w = 0, h = 0;
  if (!image || !gameCopyPicture(image, &w, &h)) {
    Serial.println("[lcd] no memory for a capture");
    return;
  }
  sendImage("lcd", image, w, h);
}

// ---- commands for the Epson-core games ------------------------------------------------------------------------------------

static void cmdInjectShortB(int) {
  buttonsInject(KEY_B, 40);
  Serial.println("[inject] short B");
}
static void cmdInjectHoldB(int) {
  buttonsInject(KEY_B, 2500);
  Serial.println("[inject] B held 2.5 s");
}
static void cmdInjectBC(int) {
  buttonsInject(KEY_B | KEY_C, 600);
  Serial.println("[inject] B+C together");
}
static void cmdWipeArm(int) {
  wipeArmed = true;
  Serial.println("[state] send W! to wipe");
}
static void cmdLinkMode(int) {
  linkSetMode(linkMode() == LINK_ESPNOW ? LINK_USB_BRIDGE : LINK_ESPNOW);
  Serial.println(linkMode() == LINK_ESPNOW ? "[link] mode ESP-NOW" : "[link] mode USB serial");
}
static void cmdSnapshot(int) {
  snapshotBegin();
}
static void cmdLinkTolerance(int) {  // y<slack us> <lead us>
  const int slack = Serial.parseInt(), lead = Serial.parseInt();
  if (slack >= 1000 && lead > slack) {
    link_slack_us = (uint32_t)slack;
    link_lead_us = (uint32_t)lead;
  }
  Serial.printf("[link] slack %u us, lead %u us\n", (unsigned)link_slack_us, (unsigned)link_lead_us);
}
static void cmdBoardTime(int) {  // t: show the board clock; t<year> <month> <day> <hour> <minute> <second>: set it
  Serial.setTimeout(150);
  const int year = Serial.parseInt();
  if (year >= 2000) {
    BoardTime t;
    t.year = (uint16_t)year;
    t.month = (uint8_t)Serial.parseInt();
    t.day = (uint8_t)Serial.parseInt();
    t.hour = (uint8_t)Serial.parseInt();
    t.minute = (uint8_t)Serial.parseInt();
    t.second = (uint8_t)Serial.parseInt();
    const bool ok = boardRtcWrite(t);
    boardTimeResyncRequest();
    Serial.printf("[time] set %04d-%02d-%02d %02d:%02d:%02d: %s\n", t.year, t.month, t.day, t.hour, t.minute, t.second, ok ? "ok" : "refused");
  }
  Serial.setTimeout(1000);
  boardRtcDump();
  Serial.printf("[time] program clock time() %ld%c", (long)time(nullptr), 10);
  BoardTime now;
  if (boardRtcRead(&now))
    Serial.printf("[time] %04d-%02d-%02d %02d:%02d:%02d  valid %d  epoch %u  follow %d\n", now.year, now.month, now.day, now.hour, now.minute, now.second,
                  (int)boardRtcValid(), (unsigned)boardTimeEpoch(), (int)gameSettings.followTime);
}
static void cmdSpinToggle(int) {
  spinwaitToggle();
  emulationPsSpinToggle();
}
static void cmdHleToggle(int) {
  E->hle = E->hle ? 0 : (game.isIdlFamily ? 1 : 2);
  Serial.print("[hle] ");
  Serial.println(E->hle);
}
static void cmdRedrawCost(int) {  // %<percent>
  const int percent = Serial.parseInt();
  if (percent >= 50 && percent <= 600 && !game.isIdlFamily)
    E->hle_pct = percent;
  Serial.print("[timing] native redraw cost ");
  Serial.print(E->hle_pct);
  Serial.println("%");
}

// "p AAAAAA=VV" pokes a byte (RAM or I/O, e.g. the RTC); "k FFFFFF:AA" calls a ROM function with r6=AA once the CPU is idle.
static void cmdPokeOrCall(int key) {
  String line = Serial.readStringUntil(10);
  line.trim();
  const int separator = line.indexOf(key == 'p' ? '=' : ':');
  bool wellFormed =
      separator >= 1 && separator <= 8 && (int)line.length() > separator + 1 && (int)line.length() <= separator + 9;
  for (int q = 0; wellFormed && q < (int)line.length(); q++) {
    if (q != separator && !isxdigit((unsigned char)line[q]))
      wellFormed = false;
  }
  if (!wellFormed) {
    Serial.println("[cmd] bad p/k line ignored");
    return;
  }
  const uint32_t address = strtoul(line.substring(0, separator).c_str(), 0, 16);
  const uint32_t value = strtoul(line.substring(separator + 1).c_str(), 0, 16);
  if (key == 'p') {
    mem_write8(E, address, (uint8_t)value);
    Serial.print("[poke] ");
    Serial.print(address, HEX);
    Serial.print("=");
    Serial.println(value, HEX);
  } else {
    emulationQueueCall(address, value);
    Serial.print("[call] queued ");
    Serial.println(address, HEX);
  }
}

static void cmdRtc(int) {
  if (game.isE0c6 || game.isTamago) {
    BoardTime now;
    const bool have = boardRtcRead(&now);
    int h = 0, m = 0, sec = 0, window = 0;
    const int exact = game.isE0c6 ? e0c6g_clock_get(&h, &m, &sec) : 0;
    Serial.printf("[rtc] game clock: %s %02d:%02d:%02d  (pulse nibble %d)  board %02d:%02d:%02d  follow %d\n",
                  !game.isE0c6 || !e0c6g_clock_known() ? "not followed" : exact == 1 ? "exact" : exact == 2 ? "tens" : "unreadable", h, m, sec,
                  game.isE0c6 ? e0c6g_clock_pulse(&window) : -1, have ? now.hour : 0, have ? now.minute : 0, have ? now.second : 0, (int)gameSettings.followTime);
    return;
  }
  auto reg = [&](uint32_t a) { return (unsigned)E->ioram[a - E->dev.io_base]; };
  Serial.printf("[rtc] %02x:%02x:%02x  20%02x-%02x-%02x   emu=%.3f wall=%.3f  lcd_on=%d halted=%d\n", reg(0x301918),
                reg(0x301914), reg(0x301910), reg(0x301924), reg(0x301920), reg(0x30191C), E->emu_secs,
                esp_timer_get_time() / 1e6, (int)(E->lcd.sleep_out && E->lcd.disp_on), (int)E->halted);
}

static void cmdLcdRegisters(int) {
  const Lcd &l = E->lcd;
  Serial.printf(
      "[lcdreg] c0=%02x %02x (n=%d) c2=%02x c5=%02x (n=%d) c6=%02x (n=%d) gamma+ n=%d gamma- n=%d madctl=%02x inv=%d\n",
      l.pwr_c0[0], l.pwr_c0[1], l.c0_n, l.pwr_c2[0], l.vcom_c5[0], l.c5_n, l.vcom_c6[0], l.c6_n, l.gp_n, l.gn_n,
      l.madctl, (int)l.inverted);
}

static void cmdDisassembleHelpers(int) {  // the IR driver's RAM helpers (link speed work)
  static const uint32_t ranges[][2] = {{0x0, 0xa0}, {0x3a80, 0x3b40}};
  for (const auto &r : ranges) {
    for (uint32_t a = r[0]; a < r[1];) {
      char text[96];
      const int n = disasm_one(E, a, text, sizeof text);
      Serial.printf("[ram] %05x %02x%02x  %s\n", (unsigned)a, E->a0ram[a + 1], E->a0ram[a], text);
      a += n > 0 ? n : 2;
    }
  }
}

static void cmdCpuDump(int) {
  Serial.print("[dump] pc=");
  Serial.print(E->pc, HEX);
  Serial.print(" halted=");
  Serial.print(E->halted);
  Serial.print(" hard=");
  Serial.print(E->halt_hard);
  Serial.print(" ie=");
  Serial.print(E->f_ie);
  Serial.print(" il=");
  Serial.print(E->il);
  Serial.print(" pend=");
  Serial.print(E->pending_irq);
  Serial.print(" lvl=");
  Serial.print(E->pending_level);
  Serial.print(" wake_req=");
  Serial.print(E->wake_req);
  Serial.print(" mask=");
  Serial.print(buttonsHeld());
  Serial.print(" sp=");
  Serial.print(E->sp, HEX);
  Serial.print(" cycles=");
  Serial.println((unsigned long)E->cycles);
  for (int i = 0; i < 16; i++) {
    Serial.print(" r");
    Serial.print(i);
    Serial.print("=");
    Serial.print(E->r[i], HEX);
  }
  Serial.println();
  Serial.print("  [r5]=");
  Serial.print(mem_read8(E, E->r[5]));
  Serial.print(" ioram 0x300270..8f:");
  for (int i = 0x270; i < 0x290; i++) {
    Serial.print(" ");
    Serial.print(E->ioram[0x300000 + i - E->dev.io_base], HEX);
  }
  Serial.println();
  Serial.printf("  lcd sleep_out=%d disp_on=%d inv=%d madctl=%x lcd_writes=%lu\n", E->lcd.sleep_out, E->lcd.disp_on,
                E->lcd.inverted, E->lcd.madctl, (unsigned long)E->lcd_writes);
  Serial.printf("  mclk=%u emu_secs=%f\n", (unsigned)E->cmu.mclk_hz, E->emu_secs);
  for (int i = 0; i < 80; i += 8) {
    Serial.printf("  irq_taken[%d]:", i);
    for (int k = 0; k < 8; k++)
      Serial.printf(" %lu", (unsigned long)E->irq_taken[i + k]);
    Serial.println();
  }
}

static void cmdBatteryPretend(int) {
  batteryMeterPretend(Serial.parseInt());
}

// iD L downloads (DLC): 'd' sends the download stores (0x590000..0x7C0000 of the iD L flash) as raw bytes; 'g<hexoffset>,<length>'
// plus that many raw bytes writes one page back. tools/dlc_board.py drives them; the pages are saved through the ROM overlay.
constexpr uint32_t DLC_BASE = 0x590000u, DLC_END = 0x7C0000u;

static void cmdDlcDump(int) {
  if (!gameIsIdl()) {
    Serial.println("[dlc] iD L only: switch to an iD L ROM first");
    return;
  }
  Serial.printf("[dlc] dump %06x %06x\n", (unsigned)DLC_BASE, (unsigned)(DLC_END - DLC_BASE));
  for (uint32_t o = 0; o < DLC_END - DLC_BASE; o += 4096)
    writeBinary(rom_ptr(E, DLC_BASE + o), 4096);
  Serial.println();
  Serial.println("[dlc] end");
}

static void cmdDlcWrite(int) {
  String line = Serial.readStringUntil('\n');
  line.trim();
  const int comma = line.indexOf(',');
  const uint32_t offset = strtoul(line.c_str(), 0, 16);
  const uint32_t length = comma > 0 ? (uint32_t)atoi(line.c_str() + comma + 1) : 0;
  uint8_t *page = (uint8_t *)malloc(4096);  // only while the command runs: internal RAM is short when the radio starts
  if (!page) {
    Serial.println("[dlc] no memory");
  } else if (!gameIsIdl()) {
    Serial.println("[dlc] iD L only: switch to an iD L ROM first");
  } else if (comma <= 0 || length == 0 || length > 4096 || offset < DLC_BASE || offset + length > DLC_END ||
             (offset >> 12) != ((offset + length - 1) >> 12)) {
    Serial.println("[dlc] bad range");
  } else {
    Serial.setTimeout(4000);
    const size_t got = Serial.readBytes(page, length);
    Serial.setTimeout(1000);
    uint8_t *target = got == length ? rom_wptr(E, offset) : NULL;
    if (target) {
      memcpy(target, page, length);
      Serial.printf("[dlc] wrote %06x %u\n", (unsigned)offset, (unsigned)length);
    } else {
      Serial.printf("[dlc] write failed (got %u of %u bytes)\n", (unsigned)got, (unsigned)length);
    }
  }
  free(page);
}

static void cmdDlcInstall(int) {
  String path = Serial.readStringUntil('\n');
  path.trim();
  dlcInstallFile(path.c_str());
}

// "</path": sends a file from the card: "[sdget] <bytes> <crc>#" + the bytes. A way to back up what has no other way off the card.
static void cmdCardSend(int) {
  String path = Serial.readStringUntil('\n');
  path.trim();
  File f = SD.open(path.c_str(), FILE_READ);
  constexpr size_t BUFFER_BYTES = 4096;
  uint8_t *buffer = f ? (uint8_t *)malloc(BUFFER_BYTES) : nullptr;  // only while the command runs
  if (!buffer) {
    Serial.printf("[sdget] can't open %s\n", path.c_str());
    f.close();
    return;
  }
  uint32_t crc = 0;
  for (size_t got; (got = f.read(buffer, BUFFER_BYTES)) > 0;)
    crc = esp_rom_crc32_le(crc, buffer, got);
  f.seek(0);
  Serial.printf("[sdget] %u %08x#", (unsigned)f.size(), (unsigned)crc);
  for (size_t got; (got = f.read(buffer, BUFFER_BYTES)) > 0;)
    writeBinary(buffer, got);
  f.close();
  free(buffer);
  Serial.println();
}

static void cmdCardDeleteJpeg(int) {
  String path = Serial.readStringUntil('\n');
  path.trim();
  const bool ok = (path.endsWith(".jpg") || (path.startsWith("/dlc") && path.endsWith(".bin"))) && SD.remove(path.c_str());
  Serial.printf("[dlc] delete %s: %s\n", path.c_str(), ok ? "ok" : "not done");
}

// ---- the table ---------------------------------------------------------------------------------------------------------------

// Which games a command is for. The Tama-Go and classic games also take the EPSON ones (as before); a MONO entry listed first wins.
enum : uint8_t { EPSON = 1, MEETS = 2, MONO = 4, ANY = 7 };

static void cmdHelp(int);

static const struct Command {
  char key;
  uint8_t games;
  void (*run)(int key);
  const char *help;
} COMMANDS[] = {
    {'h', ANY, cmdHelp, "this list"},
    {'v', ANY, cmdVersion, "version, build time and the running game"},
    {'e', ANY, [](int) { shakeTest(); }, "motion sensor: its id and one reading (shake for a screenshot)"},
    {'i', ANY, [](int) { cardLabelCheck(false); }, "the card's name for a PC, and where it is kept (reads only)"},
    {'o', ANY, [](int) { shakeShootNow(); }, "screenshot to the card now, as if shaken (/screenshots)"},  // (not n: f's 'next piece')
    {'a', ANY, cmdInjectKey, "press key A (also b, c)"},
    {'b', ANY, cmdInjectKey, ""},
    {'c', ANY, cmdInjectKey, ""},
    {'Z', ANY, cmdInjectHoldC, "hold C for 3.5 s: opens the menu"},
    {'~', ANY, cmdInjectHoldC, "the same: opens the menu (the same key in every app)"},
    {'L', ANY, cmdScreenshot, "screenshot of the handheld's picture (128x128 RGB565 after a '[lcd] w h#' line)"},
    {'$', ANY, [](int) { pettingCapturePanel(); }, "screenshot of the panel's picture area, 384x384 (shows the pixel grid)"},
    {'J', ANY, cmdRomList, "list the ROMs on the card"},
    {'F', ANY, cmdUpload, "F/path,bytes + raw bytes: store a file on the card (tools/sdput.py)"},
    {'@', EPSON, cmdWebSession, "@1 / @0: the web manager is connected / gone (a notice on the screen)"},
    {'f', ANY, cmdDownload, "f/path: send a file from the card (web page: web/)"},
    {'r', ANY, cmdSwitchRom, "r/path: switch to another ROM on the card"},
    {'A', ANY, cmdForgetLanguage, "A/path: forget a Japanese game's English or Japanese answer, it asks again (A alone: the running game)"},
    {'E', ANY, cmdDelete, "E/path: delete a file or an empty folder from the card (not the running ROM)"},
    {'l', ANY, cmdCardList, "l: every file and folder on the card: [ls] <bytes> <path>, [ls] dir <path>, [ls] end: ..."},
    {'m', ANY, cmdCardMove, "m/from,/to: rename or move a file or folder on the card"},
    {'T', ANY, cmdToneLog, "log every tone event"},
    {'K', ANY, cmdTouchCalibration, "print the touch calibration"},
    {'V', EPSON, [](int) { batteryMeterPrintStatus(); }, "battery and power chip status"},
    {'U', EPSON, cmdBatteryPretend, "U<n>: pretend battery for 10 min (0-100 discharging, 101-201 charging)"},
    {'u', EPSON, [](int) { powerPrintLog(); }, "totals kept while on battery"},
    {'j', EPSON, [](int) { powerAllowSleepOnUsb(); }, "allow light sleep for 40 s even on USB"},
    {'=', ANY, [](int) {
       const String arg = Serial.readStringUntil('\n');
       if (arg.startsWith("L"))
         powerTestLogSet(arg.startsWith("L1"));
       else
         powerTestArm(arg.startsWith("1"));
     }, "=1 / =0: arm / cancel the automatic power test (unplug to start); =L1 / =L0: the /power.csv log on battery on / off"},
    {'t', ANY, cmdBoardTime, "t: the board clock (RTC); t<Y> <M> <D> <h> <m> <s> sets it"},
    {'S', MONO, [](int) { game.isTamago ? tamagoSave() : e0c6Save(); }, "Tama-Go / classic: save the game to its .sav now"},
    {'q', MONO, [](int) {
       if (!game.isTamago)
         return;
       tamagoInTestMode() ? tamagoLeaveTestMode() : tamagoEnterTestMode();
     }, "Tama-Go / Friends: factory test mode on / off (for debugging figures; the game is saved first)"},
    {'S', EPSON, cmdSnapshot, "save a snapshot now"},
    {'W', EPSON, cmdWipeArm, "W! wipes the saved game and restarts"},
    {'^', EPSON, [](int) { lifecycleRestart(); }, "save and restart"},
    {'B', EPSON, cmdInjectShortB, "short press of B"},
    {'z', EPSON, cmdInjectHoldB, "hold B for 2.5 s"},
    {'x', EPSON, cmdInjectBC, "B and C together"},
    {':', EPSON, [](int) { pettingTestTap(); }, "pretend tap (Plus Color petting)"},
    {'|', EPSON, [](int) { pettingTestLongPress(); }, "pretend long press"},
    {';', EPSON, [](int) { pettingTestRub(6000); }, "pretend left-right rub for 6 s"},
    {'O', EPSON, [](int) { pettingDumpObjects(); }, "the picture objects Plus Color is drawing"},
    {'Y', EPSON, cmdLinkMode, "board link: ESP-NOW <-> USB bridge"},
    {'Q', EPSON, [](int) { emulationPrintLinkReport(); }, "link / audio / render health"},
    {'y', EPSON, cmdLinkTolerance, "y<slack> <lead>: link tolerance in microseconds"},
    {'I', EPSON, [](int) { emulationPrintIrByteLog(); }, "UART IR byte timeline"},
    {'R', EPSON, [](int) { emulationPrintIrPulseLog(); }, "IR pulse log"},
    {'G', EPSON, [](int) { emulationCycleIrShortcuts(); }, "cycle the IR fast paths"},
    {'+', EPSON, [](int) { emulationToggleLinkTrace(); }, "link timeline every 250 ms"},
    {'P', EPSON, [](int) { eventLogPrint(); }, "tone and key event log"},
    {'X', EPSON, cmdSpinToggle, "polling-loop skipping on / off"},
    {'>', EPSON, [](int) { audioToggleSoundWaits(); emulationToggleKeyLead(); }, "4U: the chime changes of 4 December (sound waits for the game, game ahead after a key) off / on"},
    {'H', EPSON, cmdHleToggle, "native renderer on / off"},
    {'E', EPSON, [](int) { emulationCycleRecordSearch(); }, "P's / 4U: record search native / verify / off"},
    {'@', EPSON, [](int) { emulationCycleFlashWrites(); }, "iD / iD L / P's / 4U: flash writes native / verify / off"},
    {'%', EPSON, cmdRedrawCost, "%<percent>: native redraw cost"},
    {'p', EPSON, cmdPokeOrCall, "p AAAAAA=VV: poke a byte"},
    {'k', EPSON, cmdPokeOrCall, "k FFFFFF:AA: call a ROM function when the CPU is idle"},
    {'N', EPSON, cmdRtc, "the game's clock"},
    {'w', EPSON, cmdLcdRegisters, "LCD controller registers"},
    {'M', EPSON, cmdDisassembleHelpers, "disassemble the IR driver's RAM helpers"},
    {'D', EPSON, cmdCpuDump, "CPU and interrupt state"},
    {'d', EPSON, cmdDlcDump, "iD L: dump the download stores"},
    {'<', EPSON, cmdCardSend, "</path: send a file from the card"},
    {'-', EPSON, cmdCardDeleteJpeg, "-/path: delete a picture, or a download's .bin under /dlc*, from the card (never a ROM)"},
    {'&', EPSON, cmdDlcInstall, "P's, iD L, iD, 4U: &/path installs the download in that file on the card"},
    {'=', EPSON, [](int) { dlcPrintStores(); }, "P's, iD L, iD, 4U: the download stores, how full they are and what is in them"},
    {'g', EPSON, cmdDlcWrite, "iD L: g<hexoffset>,<length> + bytes writes a page of the download stores"},
    {'M', MEETS, [](int) { meetsConsole('M'); }, "Meets: interpreter speed test"},
    {'S', MEETS, [](int) { meetsConsole('S'); }, "Meets: mark a save page changed (test)"},
    {'N', MEETS, [](int) { meetsConsole('N'); }, "Meets: native functions on / verify / off"},
    {'E', MEETS, [](int) { meetsConsole('E'); }, "Meets: native saving on / verify / off"},
    {'G', MEETS, [](int) { meetsConsole('G'); }, "Meets: dump the save area"},
    {'D', MEETS, [](int) { meetsConsole('D'); }, "Meets: registers and SRAM F8001000-F8003000 in hex"},
    {'R', MEETS, [](int) { meetsBleSelfTest(20); }, "Meets / On app: Bluetooth radio on and off 20 times, memory each time"},
};

static void cmdHelp(int) {
  Serial.println("--- serial commands (a '*' marks Epson-core games only, '#' the Meets only, '+' the Tama-Go and classic games) ---");
  for (const Command &c : COMMANDS) {
    if (!c.help[0])
      continue;
    Serial.printf("  %c %c  %s\n", c.key, c.games == ANY ? ' ' : c.games == EPSON ? '*' : c.games == MONO ? '+' : '#', c.help);
  }
  Serial.println("--- end ---");
}

static void dispatch(int key) {
  if (game.isTamago && key == 'M') {
    tamagoBenchmark();
    return;
  }
  if (game.isTamago && (key == 'Y' || key == 'Z')) {  // the packet link for the link page: Y1 / Y0, and Z<64 hex>
    String line = Serial.readStringUntil('\n');
    line.trim();
    if (key == 'Y')
      tamagoLinkSet(line == "1");
    else
      tamagoLinkGive(line.c_str());
    return;
  }
  const uint8_t mine = game.isMeets ? MEETS : (game.isTamago || game.isE0c6) ? (MONO | EPSON) : EPSON;
  for (const Command &c : COMMANDS) {
    if (c.key == key && (c.games & mine)) {
      c.run(key);
      return;
    }
  }
}

// ---- polling ----------------------------------------------------------------------------------------------------------------

// A link record from the PC bridge: the 0xA5 marker, then 0x5A and 16 bytes.
static void readBridgeFrame() {
  Serial.setTimeout(20);
  uint8_t frame[17];
  if (Serial.readBytes(frame, 17) == 17 && frame[0] == 0x5A) {
    linkAcceptBridgeRecord(frame + 1);
    lastBridgeFrameMs = millis();
  }
  Serial.setTimeout(1000);
}

void consolePoll() {
  if (webSessionUntilMs && (int32_t)(millis() - webSessionUntilMs) > 0) {  // the page went away without saying so
    webSessionUntilMs = 0;
    displayShowWebSession(false);
    Serial.println("[web] page gone: notice removed");
  }
  while (Serial.available()) {
    const int key = Serial.read();
    lastInputMs = millis();
    if (key == BRIDGE_FRAME_START) {
      readBridgeFrame();
      continue;
    }
    // While bridge frames flow, a dropped byte can turn record bytes into commands: only harmless ones are accepted.
    if (millis() - lastBridgeFrameMs < BRIDGE_QUIET_MS && !strchr("QLYabc", key))
      continue;
    if (wipeArmed) {
      wipeArmed = false;
      if (key == '!') {
        snapshotWipe();
        Serial.println("[state] wiped, restarting");
        delay(100);
        ESP.restart();
      }
    }
    dispatch(key);
  }
}

// A menu is open (it reads the keys itself): the web app's commands are answered all the same, so connecting, the games and the borders
// work with a menu on the screen (they went unanswered: the owner, 26 November). Not S or anything that touches the running game.
bool consoleServeFromMenu(int key) {
  switch (key) {
    case 'F':
      cardReceiveFile();
      break;
    case 'f':
      cardSendFile();
      break;
    case 'E':
      cardDeleteFile();
      break;
    case 'l':
      cardListAll();
      break;
    case 'm':
      cardMoveFile();
      break;
    case 'J':
      cmdRomList(0);
      break;
    case 'v':
      if (game.profile < 0)  // no game (no card, or no ROM on it)
        Serial.printf("[tama] Tama-emu32 %s, built %s %s, waiting for a ROM\n", TAMA_EMU32_VERSION, __DATE__, __TIME__);
      else
        cmdVersion(0);
      break;
    default:
      return false;
  }
  lastInputMs = millis();
  return true;
}

bool consoleUsedLately() {
  return lastInputMs && millis() - lastInputMs < 10000;
}

void consolePollWhileWaitingForRom() {
  while (Serial.available()) {
    const int key = Serial.read();
    lastInputMs = millis();
    if (key == 'F') {
      cardReceiveFile();
      lastInputMs = millis();  // a long file: from its end
    } else if (key == 'l')
      cardListAll();
    else if (key == 'm')
      cardMoveFile();
    else if (key == 'a' || key == 'b' || key == 'c')
      cmdInjectKey(key);
    else if (key == 'f')
      cardSendFile();
    else if (key == 'E')
      cardDeleteFile();
    else if (key == 'v')
      Serial.printf("[tama] Tama-emu32 %s, built %s %s, waiting for a ROM\n", TAMA_EMU32_VERSION, __DATE__, __TIME__);
    else if (key == 'J')
      cmdRomList(0);
    else if (key == 'h')
      Serial.println(
          "[tama] waiting for a ROM on the card: send one with tools/sdput.py (command F), or J to list the card");
  }
}
