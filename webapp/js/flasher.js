// Flashing the board from the browser with esptool-js (the same work as install.py, which uses Python's esptool).
import { ESPLoader, Transport } from "../vendor/esptool-js.js";
import { md5 } from "./checksums.js";

export const DEFAULT_OFFSETS = { bootloader: 0x0, partitions: 0x8000, tama: 0x10000, smart: 0x310000 };
const OTADATA = { address: 0x300000, size: 0x2000 }; // blanked on a fresh install so the board starts the Tamagotchi app first
const PARTITION_TABLE = { address: 0x8000, size: 0xc00 };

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

// MD5 of the partition table the board has now, or null when it could not be read.
export async function partitionTableMd5(loader) {
  try {
    const bytes = await loader.readFlash(PARTITION_TABLE.address, PARTITION_TABLE.size);
    return md5(bytes);
  } catch (error) {
    return null;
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

// Restarts the chip into the firmware and lets go of the port.
export async function finish(loader, transport) {
  try { await loader.after("hard_reset"); } catch (e) { /* the port may vanish as the chip restarts */ }
  try { await transport.disconnect(); } catch (e) { /* ditto */ }
}
