#include "usbdrive.h"

#ifndef TAMA_APP_MEETS  // the Meets / On app has no USB drive (menus.cpp): its USB library would take about 30 KB of internal RAM

#include <SD.h>
#include <TamaBoard.h>
#include <USB.h>
#include <USBMSC.h>

#include <esp_heap_caps.h>

#include "hal/usb_serial_jtag_ll.h"

constexpr uint32_t SECTOR = 512;

static USBMSC msc;
static volatile bool hostSeen = false, ejected = false;
static uint8_t sectorBuffer[SECTOR];

// The memory the drive takes, measured while it runs. The serial port is the drive's then, so the numbers are kept in memory that a restart
// leaves alone and printed by usbDriveBootReport() once the board is back.
constexpr uint32_t REPORT_MAGIC = 0x55534252u;  // "USBR"
RTC_NOINIT_ATTR static uint32_t reportMagic, reportBefore, reportStarted, reportLowest, reportAtEnd;  // only the TinyUSB task uses it: it is the only one touching the card while the drive is on

// What the PC asks for: `bufsize` bytes at `offset` into sector `lba`. The card does whole sectors, so a part of one goes through a buffer.
static int32_t onRead(uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize) {
  uint8_t *out = (uint8_t *)buffer;
  uint32_t done = 0;
  hostSeen = true;
  while (done < bufsize) {
    const uint32_t at = offset + done, sector = lba + at / SECTOR, inside = at % SECTOR, n = min(SECTOR - inside, bufsize - done);
    if (inside == 0 && n == SECTOR) {
      if (!SD.readRAW(out + done, sector))
        return -1;
    } else {
      if (!SD.readRAW(sectorBuffer, sector))
        return -1;
      memcpy(out + done, sectorBuffer + inside, n);
    }
    done += n;
  }
  return (int32_t)bufsize;
}

static int32_t onWrite(uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t bufsize) {
  uint32_t done = 0;
  hostSeen = true;
  while (done < bufsize) {
    const uint32_t at = offset + done, sector = lba + at / SECTOR, inside = at % SECTOR, n = min(SECTOR - inside, bufsize - done);
    if (inside == 0 && n == SECTOR) {
      if (!SD.writeRAW(buffer + done, sector))
        return -1;
    } else {
      if (!SD.readRAW(sectorBuffer, sector))
        return -1;
      memcpy(sectorBuffer + inside, buffer + done, n);
      if (!SD.writeRAW(sectorBuffer, sector))
        return -1;
    }
    done += n;
  }
  return (int32_t)bufsize;
}

// The PC's "eject": start = false with load_eject = true.
static bool onStartStop(uint8_t powerCondition, bool start, bool loadEject) {
  if (loadEject && !start)
    ejected = true;
  return true;
}

bool usbDriveCardPresent() {
  return SD.numSectors() > 0 && SD.sectorSize() == SECTOR;
}

bool usbDriveStart() {
  if (!usbDriveCardPresent())
    return false;
  const uint32_t sectors = (uint32_t)SD.numSectors();
  const size_t internalBefore = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  hostSeen = ejected = false;
  msc.vendorID("Tamacube");
  msc.productID("SD card");
  msc.productRevision("1.0");
  msc.onRead(onRead);
  msc.onWrite(onWrite);
  msc.onStartStop(onStartStop);
  msc.mediaPresent(true);
  msc.begin(sectors, SECTOR);
  USB.begin();
  reportBefore = internalBefore;
  reportStarted = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  reportMagic = REPORT_MAGIC;
  Serial.printf("[usb] drive on: %u sectors (%u MB), internal RAM free %u -> %u bytes\n", (unsigned)sectors, (unsigned)(sectors / 2048),
                (unsigned)internalBefore, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  return true;
}

bool usbDriveCablePlugged() {
  return pmuReadBattery().vbus;
}

bool usbDriveHostSeen() {
  return hostSeen;
}

bool usbDriveEjected() {
  return ejected;
}

void usbDriveStop() {
  // The chip's one USB PHY goes back to the serial / JTAG controller (the register survives a restart of the program).
  if (reportMagic == REPORT_MAGIC) {
    reportAtEnd = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    reportLowest = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
  }
  usb_serial_jtag_ll_phy_enable_external(false);
  Serial.println("[usb] port back on serial");
}

void usbDriveBootReport() {
  if (reportMagic != REPORT_MAGIC)
    return;
  reportMagic = 0;
  Serial.printf("[usb] last drive session: internal RAM free %u before, %u once the drive ran (%d bytes taken), %u at the end, lowest %u\n",
                (unsigned)reportBefore, (unsigned)reportStarted, (int)(reportBefore - reportStarted), (unsigned)reportAtEnd, (unsigned)reportLowest);
}

#endif  // TAMA_APP_MEETS
