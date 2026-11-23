#include "console.h"
#include <Preferences.h>
extern Preferences prefs;  // smart.ino
extern char *powerLastRun, *powerLastHang, *powerLastChipRestart;  // smart.ino, in PSRAM

#include <SD.h>
#include <esp_cpu.h>
#include <esp_rom_crc.h>

#include "../core/smart_if.h"
#include "cardslot.h"
#include "input.h"
#include "menu.h"
#include "power.h"
#include "profiler.h"
#include "romcache.h"
#include "screen.h"
#include "sound.h"

static volatile bool busy = false;
static uint32_t traceUntil;

void consoleTracePoll() {
  static uint32_t lastMs;
  const uint32_t ms = millis();
  if (!traceUntil || ms - lastMs < 100)
    return;
  lastMs = ms;
  if ((int32_t)(ms - traceUntil) > 0) {
    traceUntil = 0;
    Serial.println("[trace] end");
    return;
  }
  uint64_t r[6];
  sm_rate_stats(r);
  Serial.printf("[trace] %u ms emu %llu ms steps %llu waited %llu touch %llu instr %llu pc %06x state %04x halted %d input %02x\n", ms,
                (uint64_t)(sm_cycles() / (sm_cpu_hz() / 1000)), r[0], r[1], r[5], sm_instr(), (unsigned)sm_pc(), (unsigned)(sm_peek(0x494) & 0xffff), sm_halted(),
                inputMask());
}
bool consoleBusy() {
  return busy;
}

// "F/path,bytes" + raw bytes, one '.' acknowledgement per 4 KB (tools/sdput.py)
static void receiveFileNow(const String &line) {
  const int comma = line.lastIndexOf(',');
  const uint32_t size = comma > 0 ? (uint32_t)strtoul(line.c_str() + comma + 1, 0, 10) : 0;
  const String path = line.substring(1, comma > 0 ? comma : line.length());
  if (!size || path.length() < 2 || path[0] != '/') {
    Serial.println("[sdput] usage: F/path,bytes");
    return;
  }
  romCacheLock();
  SD.remove(path.c_str());
  File f = SD.open(path.c_str(), FILE_WRITE, true);  // with its folders: the TamaSma Cards go into /dlc_smart
  if (!f) {
    Serial.println("[sdput] can't create the file");
    romCacheUnlock();
    return;
  }
  constexpr size_t BUFFER_BYTES = 4096;
  uint8_t *buffer = (uint8_t *)heap_caps_malloc(BUFFER_BYTES, MALLOC_CAP_SPIRAM);
  if (!buffer) {
    Serial.println("[sdput] no memory");
    f.close();
    romCacheUnlock();
    return;
  }
  uint32_t left = size, crc = 0;
  const uint32_t t0 = millis();
  bool ok = true;
  Serial.println("[sdput] ready");
  Serial.setTimeout(5000);
  while (left) {
    const size_t chunk = min<size_t>(left, BUFFER_BYTES);
    const size_t got = Serial.readBytes(buffer, chunk);
    if (got != chunk) {
      ok = false;
      Serial.printf("[sdput] rx stopped: %u of %u\n", (unsigned)got, (unsigned)chunk);
      break;
    }
    if (f.write(buffer, chunk) != chunk) {
      ok = false;
      Serial.printf("[sdput] SD write failed, card free %llu MB\n", (SD.totalBytes() - SD.usedBytes()) >> 20);
      break;
    }
    crc = esp_rom_crc32_le(crc, buffer, chunk);
    left -= (uint32_t)chunk;
    Serial.write('.');
  }
  Serial.setTimeout(1000);
  free(buffer);
  f.close();
  romCacheUnlock();
  Serial.printf("[sdput] %s %s: %u of %u bytes, crc %08x, %u ms\n", ok ? "done" : "FAILED", path.c_str(),
                (unsigned)(size - left), (unsigned)size, (unsigned)crc, (unsigned)(millis() - t0));
  if (ok && path.equalsIgnoreCase("/smart.bin"))
    Serial.println("[smart] reset the board to run it");
}

static void formatCard() {
  busy = true;
  const uint32_t t0 = millis();
  Serial.println("[card] formatting if it has no readable file system ...");
  const bool ok = romCacheFormatCard();
  Serial.printf("[card] %s after %u ms; type %d, card %llu MB, free %llu MB\n", ok ? "ready" : "FAILED", (unsigned)(millis() - t0), ok ? (int)SD.cardType() : -1,
                ok ? SD.cardSize() >> 20 : 0, ok ? (SD.totalBytes() - SD.usedBytes()) >> 20 : 0);
  busy = false;
}

// "O/path": the file on the card to the PC (the saved game is inside /smart.bin): "[sdget] <bytes>", the bytes, then "[sdget] crc <crc>".
// Changed pages are saved first. Sent with flow control: nothing is dropped, however slow the PC reads.
static void sendFile(const String &line) {
  busy = true;
  romCacheSaveAll();
  romCacheLock();
  const String path = line.substring(1);
  File f = SD.open(path.c_str(), FILE_READ);
  uint8_t *buffer = (uint8_t *)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
  if (!f || !buffer) {
    Serial.println(f ? "[sdget] no memory" : "[sdget] no such file");
  } else {
    const uint32_t size = f.size();
    uint32_t crc = 0, left = size;
    Serial.printf("[sdget] %u\n", (unsigned)size);
    while (left) {
      const size_t chunk = f.read(buffer, min<uint32_t>(left, 4096));
      if (!chunk)
        break;
      crc = esp_rom_crc32_le(crc, buffer, chunk);
      for (size_t sent = 0; sent < chunk;) {
        const size_t room = min<size_t>(chunk - sent, (size_t)Serial.availableForWrite());
        const size_t k = room ? Serial.write(buffer + sent, room) : 0;
        sent += k;
        if (!k)
          delay(1);
      }
      left -= chunk;
    }
    Serial.printf("\n[sdget] crc %08x, %u bytes left\n", (unsigned)crc, (unsigned)left);
  }
  if (f)
    f.close();
  free(buffer);
  romCacheUnlock();
  busy = false;
}

static void receiveFile(const String &line) {
  busy = true;
  receiveFileNow(line);
  busy = false;
}

void consolePrintPower() {
  const BatteryStatus b = pmuReadBattery();
  uint8_t on = 0, off = 0;
  pmuReadPowerReasons(&on, &off);
  Serial.printf("[power] battery %d%% %u mV, usb %d, charging %d; last on reason %02x, off reason %02x; before this run: %s\n[power] last hang: %s\n[power] last chip restart by the game: %s\n", b.percent, b.millivolts, b.vbus, b.charging, on, off, powerLastRun ? powerLastRun : "?", powerLastHang ? powerLastHang : "?", powerLastChipRestart ? powerLastChipRestart : "?");
}

static void printStatus() {
  const RomCacheStats cache = romCacheStats();
  const ScreenStats screen = screenStats();
  Serial.printf(
      "[smart] state %04x  asleep %d (halted %d, %u s, napping %u s)  emu %.2f s  instr %llu  pages %d (loads %u, evicts %u)  frames %u, drawn %u, picture %u us, "
      "render %u us, frame copy %d (last wait %u us, missed %u)\n",
      sm_peek(0x494) & 0xffff, sm_sleeping(), sm_halted(), (unsigned)powerAsleepSeconds(), (unsigned)powerNapSeconds(), sm_cycles() / sm_cpu_hz(), (unsigned long long)sm_instr(), cache.pages, (unsigned)cache.loads,
      (unsigned)cache.evicts, (unsigned)screen.frames, (unsigned)screen.drawn, (unsigned)screen.pictureUs,
      (unsigned)screen.renderUs, (int)screenFrameSnapshot(), (unsigned)screen.snapWaitUs, (unsigned)screen.snapMisses);
  consolePrintPower();
  Serial.printf("[smart] stack never used: loop %u, screen %u; internal free %u\n", (unsigned)uxTaskGetStackHighWaterMark(NULL),
                (unsigned)uxTaskGetStackHighWaterMark(screenTask()), (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}

static void screenshot() {
  constexpr size_t BYTES = 128 * 128 * 2;
  static uint16_t *image = nullptr;  // in PSRAM: internal RAM is full
  if (!image)
    image = (uint16_t *)heap_caps_malloc(BYTES, MALLOC_CAP_SPIRAM);
  if (!image)
    return;
  const uint32_t t0 = millis();
  screenCapturePicture(image);
  Serial.printf("[lcd] 128 128 %u ms#", (unsigned)(millis() - t0));
  const uint8_t *bytes = (const uint8_t *)image;
  for (size_t o = 0; o < BYTES; o += 64) {
    while (Serial.availableForWrite() < 64)
      delay(1);
    Serial.write(bytes + o, 64);
  }
  Serial.println();
}

static void benchmark() {
  for (int i = 0; i < 1000; i++)
    sm_poke(0x1000 + i, 0xf165);
  uint32_t t0 = esp_cpu_get_cycle_count();
  volatile uint32_t sink = sm_bench_rd(20000);
  uint32_t t1 = esp_cpu_get_cycle_count();
  Serial.printf("[bench] rd() alone: %.1f board cycles per call\n", (t1 - t0) / 20000.0);
  t0 = esp_cpu_get_cycle_count();
  for (int r = 0; r < 20; r++)
    sink = sm_bench_run(1000);
  t1 = esp_cpu_get_cycle_count();
  Serial.printf("[bench] unsp_run NOPs: %.1f board cycles per instruction\n", (t1 - t0) / 20000.0);
  (void)sink;
}

void consoleHandleLine(bool romReady) {
  String line = Serial.readStringUntil('\n');
  line.trim();
  if (!line.length())
    return;
  switch (line[0]) {  // these work without a ROM
    case 'P':
      profilerStart();
      return;
    case 'X': {
      extern bool smartGameRunning();  // smart.ino
      switchToTamagotchiApp(smartGameRunning());  // (on a stop screen nothing is saved: there is no game, and its clocks were never loaded)
      return;  // the same as Switch Tamagotchi in the menu
    }
    case '~':  // holds C long enough to open the menu, as '~' does in every app (TamaBoard's board_menu.h)
      menuSerialInject(MENU_KEY_C, MENU_SERIAL_OPEN_MS);
      Serial.println("[inject] C held 3.5 s (opens the menu)");
      return;
    case 'Z': {  // Z<rounds>,<pages a round>: card stress test (pages re-saved unchanged)
      int rounds = 0, perRound = 0;
      if (sscanf(line.c_str() + 1, "%d,%d", &rounds, &perRound) == 2) {
        busy = true;
        romCacheStress(rounds, perRound);
        busy = false;
      }
      return;
    }
    case 'H': {  // internal RAM: the heap's totals, and for each task how much of its stack was never used (diagnostics, changes nothing)
      Serial.printf("[heap] internal: total %u, free %u, largest block %u\n",
                    (unsigned)heap_caps_get_total_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
      Serial.printf("[heap] DMA-capable: free %u, largest %u; PSRAM: free %u of %u\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                    (unsigned)heap_caps_get_total_size(MALLOC_CAP_SPIRAM));
      return;
    }
    case 'O':
      sendFile(line);
      return;
    case 'F':
      receiveFile(line);
      return;
  }
  if (!romReady)
    return;
  switch (line[0]) {
    case 'Y':
      if (line == "YFORMAT")
        formatCard();
      break;
    case 'S':
      printStatus();
      break;
    case 'V':  // the TamaSma Card slot and the cards in /dlc_smart; V/name puts a card in, V- takes it out
      cardSlotConsole(line);
      break;
    case 'C':  // restart the card now, as a failed read or save does (diagnostics: prints a [card] line)
      romCacheRestartCard();
      break;
    case 'L':
      screenshot();
      break;
    case 'I': {
      unsigned mask = 0;
      unsigned long ms = 0;
      if (sscanf(line.c_str() + 1, "%u,%lu", &mask, &ms) == 2) {
        inputInject(mask, ms);
        Serial.printf("[smart] input %u for %lu ms\n", mask, ms);
      }
      break;
    }
    case 'K': {
      unsigned keys = 0;
      unsigned long ms = 0;
      if (sscanf(line.c_str() + 1, "%u,%lu", &keys, &ms) == 2)
        inputSimulateKeys(keys, ms);
      break;
    }
    case 'T': {
      int x = 0, y = 0;
      unsigned long ms = 0;
      if (sscanf(line.c_str() + 1, "%d,%d,%lu", &x, &y, &ms) == 3)
        inputSimulateTouch(x, y, ms);
      break;
    }
    case 'W': {
      int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
      unsigned long ms = 0;
      if (sscanf(line.c_str() + 1, "%d,%d,%d,%d,%lu", &x0, &y0, &x1, &y1, &ms) == 5 && ms)
        inputSimulateSwipe(x0, y0, x1, y1, ms);
      break;
    }
    case 'D': {
      unsigned frameMs = 0, skip = 0;
      if (sscanf(line.c_str() + 1, "%u,%u", &frameMs, &skip) == 2) {
        screenSetPace(frameMs, skip != 0);
        Serial.printf("[smart] a picture every %u ms, skip unchanged %u\n", frameMs, skip);
      }
      break;
    }
    case 'J':  // J0 / J1: draw the picture from live memory (as before) / from the copy taken at a frame interrupt (the default; not saved)
      screenSetFrameSnapshot(line.length() > 1 && line[1] != '0');
      Serial.printf("[smart] frame copy %d\n", (int)screenFrameSnapshot());
      break;
    case 'A':
      soundCaptureStart((uint32_t)line.substring(1).toInt());
      break;
    case 'N':  // diagnostics: log the game's flash-chip commands and DMA transfers from now on ...
      Serial.println(sm_iolog_start(4000) ? "[io] logging flash commands and DMA" : "[io] no memory for the log");
      break;
    case 'n': {  // ... and print what was logged
      char kind;
      unsigned b;
      uint32_t x, y, z, pc;
      int shown = 0;
      while (sm_iolog_take(&kind, &b, &x, &y, &z, &pc)) {
        if (kind == 'V')
          Serial.printf("[io] V %04x = %04x pc %06x\n", 0x7000 + b, (unsigned)x, (unsigned)pc);
        else if (kind == 'N')
          Serial.printf("[io] N cmd %02x addr %08x len %04x src %04x pc %06x\n", b, (unsigned)x, (unsigned)y, (unsigned)z, (unsigned)pc);
        else
          Serial.printf("[io] D ctl %02x src %06x dst %06x len %06x pc %06x\n", b, (unsigned)x, (unsigned)y, (unsigned)z, (unsigned)pc);
        if (++shown % 8 == 0)
          delay(25);  // the USB link keeps up (at 32 lines per 20 ms more than half were lost)
      }
      Serial.printf("[io] %d entries\n", shown);
      break;
    }
    case 'M':
      soundMute(!soundMuted());
      Serial.println(soundMuted() ? "[smart] muted" : "[smart] sound on");
      break;
    case 'E':
      benchmark();
      break;
    case 'R':  // the clock / timer / timebase registers as the game set them: what the emulator's fixed timer rates are checked against
      for (int base : {0x7800, 0x7810, 0x7860, 0x78a0, 0x78b0, 0x7a00, 0x7a10}) {
        Serial.printf("[smart] %04x:", base);
        for (int k = 0; k < 16; k++)
          Serial.printf(" %04x", sm_io(base + k));
        Serial.println();
      }
      break;
    case 'q':  // 30 s of trace lines, ten a second
      traceUntil = millis() + 30000;
      break;
    case 'G': {  // G<address>,<words> (hex): memory as the picture chip sees it, 8 words a line
      unsigned addr = 0, count = 0;
      if (sscanf(line.c_str() + 1, "%x,%x", &addr, &count) == 2) {
        for (unsigned i = 0; i < count && i < 0x2000; i += 8) {
          Serial.printf("[mem] %06x:", addr + i);
          for (unsigned k = 0; k < 8 && i + k < count; k++)
            Serial.printf(" %04x", sm_mem(addr + i + k));
          Serial.print("\n");
          if ((i / 8) % 16 == 15)
            delay(10);
        }
      }
      break;
    }
    case 'Q': {  // the counts behind the game's pace (frame interrupts, frames waited for, sound beats) and the picture registers; two of these give the rates
      uint64_t r[6];
      sm_rate_stats(r);
      Serial.printf("[smart] at %llu us: frame irqs %llu, frames waited %llu, frame count %u, timer count %u, beats %llu, touch reads %llu; beat base %u, beat %04x\n",
                    esp_timer_get_time(), r[0], r[1], (unsigned)(sm_peek(0x61e) & 0xffff), (unsigned)(sm_peek(0x0f23) & 0xffff), r[2], r[5],
                    (unsigned)r[3], (unsigned)r[4]);
      for (int base = 0x7000; base < 0x7100; base += 16) {
        Serial.printf("[smart] %04x:", base);
        for (int k = 0; k < 16; k++)
          Serial.printf(" %04x", sm_peek(base + k) & 0xffff);
        Serial.println();
      }
      break;
    }
  }
}
