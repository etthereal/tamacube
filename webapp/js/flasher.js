// Flashing the board from the browser with esptool-js (the same work as install.py, which uses Python's esptool).
import { ESPLoader, Transport } from "../vendor/esptool-js.js";
import { md5 } from "./checksums.js";

const OTADATA = { address: 0x300000, size: 0x2000 }; // blanked on a fresh install so the board starts the Tamagotchi app first

// Puts the chip into its ROM loader and talks to it. `port` must not be open.
export async function connectLoader(port, log) {
  const transport = new Transport(port, false);
  const terminal = { clean() {}, writeLine: (text) => log(text), write: (text) => log(text) };
  const loader = new ESPLoader({ transport, baudrate: 921600, romBaudrate: 115200, terminal });
  try {
    const chip = await loader.main();
    return { loader, transport, chip };
  } catch (error) {
    try { await transport.disconnect(); } catch (e) { /* nothing to close */ }
    throw error;
  }
}

// images: [{name, address, data: Uint8Array}] written in order. progress(fraction, text).
export async function writeImages(loader, images, progress) {
  const total = images.reduce((sum, image) => sum + image.data.length, 0);
  const before = images.map((_, i) => images.slice(0, i).reduce((sum, image) => sum + image.data.length, 0));
  await loader.writeFlash({
    fileArray: images.map((image) => ({ data: image.data, address: image.address })),
    flashSize: "keep",
    flashMode: "keep",
    flashFreq: "keep",
    eraseAll: false, // never: the saved games' snapshots (state) and the settings (nvs) live in this flash
    compress: true,
    reportProgress: (index, written, size) => {
      const part = images[index];
      progress((before[index] + part.data.length * (written / size)) / total, `Writing ${part.name}`);
    },
    calculateMD5Hash: (data) => md5(data),
  });
}

export function blankOtadata() {
  return { name: "boot selector", address: OTADATA.address, data: new Uint8Array(OTADATA.size).fill(0xff) };
}

// The ESP32-S3's restart from its loader, as Python esptool does it (esp32s3.py hard_reset / watchdog_reset): esptool-js's "hard_reset" only
// lowers RTS, which is low already on the board's own USB port, so the chip stayed in its loader with the screen black (found on the real
// board 29 November: after a check that stopped, or "Nothing was written", the device did not come back until it was reset from a PC).
const S3 = {
  OPTION1: 0x6000812c, FORCE_DOWNLOAD_BOOT: 0x1,   // download mode forced over USB: cleared, or the restart lands in the loader again
  WDT_CONFIG0: 0x60008098, WDT_CONFIG1: 0x6000809c, WDT_PROTECT: 0x600080b0, WDT_KEY: 0x50d83aa1,
};
// The watchdog runs out about 2.5 s after it is armed (RTC slow clock ~136 kHz), and the page closes the port before that: a chip restarting
// under an open port drops its USB connection while the browser still holds it, and that can crash Chrome on macOS (4 December).
// Before, the timeout was 2000 ticks (~15 ms): the port was still open when it ran out.
const WDT_TICKS = 340000, RESTART_AFTER_MS = 2500;
async function armRestartS3(loader) {
  try { await loader.writeReg(S3.OPTION1, 0, S3.FORCE_DOWNLOAD_BOOT); } catch (e) { /* carried on: the watchdog still restarts it */ }
  await loader.writeReg(S3.WDT_PROTECT, S3.WDT_KEY);   // unlock
  await loader.writeReg(S3.WDT_CONFIG1, WDT_TICKS);
  await loader.writeReg(S3.WDT_CONFIG0, ((1 << 31) | (5 << 28) | (1 << 8) | 2) >>> 0);   // on: a whole-system reset when it runs out
  await loader.writeReg(S3.WDT_PROTECT, 0);            // lock
}

// Restarts the chip into the firmware and lets go of the port. Returns once the chip has restarted.
export async function finish(loader, transport) {
  let armedAt = 0;
  try {
    if (/ESP32-S3/.test(String(loader.chip && loader.chip.CHIP_NAME))) {
      await armRestartS3(loader);
      armedAt = Date.now();
    } else {
      await loader.after("hard_reset");
    }
  } catch (e) { /* the port may vanish as the chip restarts */ }
  try { await transport.disconnect(); } catch (e) { /* ditto */ }
  if (armedAt) {
    const left = armedAt + RESTART_AFTER_MS + 300 - Date.now();
    if (left > 0) await new Promise((resolve) => setTimeout(resolve, left));
  }
}
