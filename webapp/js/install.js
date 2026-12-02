// The Install button: writes the firmware of the latest release to the board (esptool-js, through flasher.js). It uses the port the page has open, or
// asks for one. The running game is saved first when the board can do that and confirms it. Settings and saves in the chip are never erased.
// A device that already has this release's version is left alone unless the owner says otherwise, and only the parts of the chip that differ from
// the release are written (each part's checksum read from the chip first): reinstalling the same thing restarted it and rewrote it all (26 November).
import { page, latestRelease, openOn, releasePort, pickPort, showConnection } from "./files.js";
import { fetchImage, offsetOf } from "./updates.js";
import { compareVersions } from "./board.js";
import { md5 } from "./checksums.js";

const $ = (id) => document.getElementById(id);
const IMAGES = [["bootloader", 0x0], ["partitions", 0x8000], ["tama", 0x10000], ["meets", 0x610000], ["pix", 0xB10000]];

// Games whose "S" saves and answers. Not the Meets / On: there S is a test that blanks a page of the save (and the game saves itself as it goes).
const SAVED_BY_S = /^(ps|idl|idl-15|idl-spacey|id|id-melody|4u|4u-plain|plus-color|plus-color-hexa|tamago|friends|e0c6)$/;
const SAVED = /^\[(state|tamago|e0c6)\] saved /;

function say(text, kind = "") {
  $("install-status").textContent = text;
  $("install-status").className = kind;
}

function progress(fraction) {
  $("install-progress").hidden = fraction === null;
  if (fraction !== null) $("install-progress").value = Math.round(100 * fraction);
}

// Saves the running game. Returns what could not be made sure of, or null when all is well.
async function saveGame() {
  const { board, link } = page;
  if (!board) return "The device did not answer, so its game could not be saved first. That is normal for a new device.";
  if (board.waitingForRom) return null;
  const listing = await board.list();
  const playing = (listing.nowPlayingPath && listing.files.find((f) => f.path.toLowerCase() === listing.nowPlayingPath.toLowerCase())) || null;
  if (!playing || !playing.device) return "The device did not say which game it is playing, so the game could not be saved first.";
  if (playing.device === "meets") return null;
  if (!SAVED_BY_S.test(playing.device)) return "The page does not know how to save this game first.";
  const saved = await link.exclusive(async () => {
    link.discardInput();
    await link.write("S");
    return link.waitForLine(SAVED, 10000);
  });
  return saved ? null : "The device did not confirm that the game was saved.";
}

// The board this firmware is for: the Waveshare ESP32-S3-Touch-AMOLED-2.16, an ESP32-S3R8 (8 MB of PSRAM in the chip: the games' files and the
// emulators' state live there) with 16 MB of flash (the partition table reaches the end of it). Checked in the chip's loader, before the firmware
// is downloaded (29 November: it was downloaded first and only the chip's name was checked). The loader cannot see the screen, so this is the
// board's chip, PSRAM and flash: anything else stops here. Returns what it found, as text; throws when it is not that board.
const SUPPORTED_BOARD = "Tamacube runs on the Waveshare ESP32-S3-Touch-AMOLED-2.16.";
async function checkDevice(session) {
  const stop = (found) => new Error(`${SUPPORTED_BOARD} This device ${found}. Nothing was downloaded or written.`);
  const chip = String(session.chip || "unknown");
  if (!/ESP32-S3/.test(chip)) throw stop(`is an ${chip}, not an ESP32-S3`);
  let features = [];
  try { features = (await session.loader.chip.getChipFeatures(session.loader)) || []; } catch (error) { /* not read: taken as none */ }
  const psram = features.find((f) => /PSRAM/.test(f)) || "";
  if (!/8MB/.test(psram)) throw stop(psram ? `has ${psram.replace(/^Embedded PSRAM /, "").replace(/ .*/, "")} of PSRAM in its chip, not 8MB` : "has no PSRAM in its chip");
  let flash = "";
  try { flash = (await session.loader.detectFlashSize()) || ""; } catch (error) { /* not read */ }
  const flashMb = parseInt(flash, 10) * (/KB/.test(flash) ? 1 / 1024 : 1);
  if (!flash) throw stop("did not say how much flash it has");
  if (flashMb < 16) throw stop(`has ${flash} of flash, not 16MB`);
  return `ESP32-S3, ${psram}, ${flash} flash`;
}

async function install() {
  if (page.busy || page.linking) return;
  if (!page.link && !("serial" in navigator)) { say("This browser cannot talk to the device. Use Chrome or Edge on a computer.", "error"); return; }
  if (page.fake) { say("This is the pretend device: there is nothing to install on."); return; }
  let port = null;
  if (!page.link) {   // asked for first: the browser only shows its chooser right after a click
    try {
      port = await pickPort();
    } catch (error) {
      if (error && error.name === "NotFoundError") { say("No port chosen."); return; }
      say(error.message, "error");
      return;
    }
  }
  page.setBusy(true);
  let flashed = false;
  try {
    say("Looking up the latest release...");
    const { source, manifest } = await latestRelease();   // (its list only: the firmware itself is downloaded once the board has been checked)
    const { connectLoader, writeImages, blankOtadata, finish } = await import("./flasher.js");

    if (!page.link) {   // a board that is running answers here, and its game can be saved; a new one does not
      say("Looking at the device...");
      try { await openOn(port, { seconds: 5 }); } catch (error) { /* a new device: nothing to save */ }
    }
    if (page.board && compareVersions(page.board.version, manifest.version) >= 0) {
      const same = compareVersions(page.board.version, manifest.version) === 0;
      const question = same
        ? `Your device already has version ${manifest.version}.\n\nInstall it again anyway? Only parts that are different get written.`
        : `Your device has version ${page.board.version}, newer than this release (${manifest.version}).\n\nInstall the older one anyway?`;
      if (!confirm(question)) { say(`Your device already has version ${page.board.version}. Nothing was installed.`); return; }
    }
    say("Saving the game...");
    const unsure = await saveGame();
    if (unsure && !confirm(`${unsure}\n\nInstall anyway?`)) { say("Nothing was installed."); return; }

    port = (await releasePort()) || port;
    say("Starting the device's loader...");
    let session;
    try {
      session = await connectLoader(port, () => {});
    } catch (error) {
      throw new Error(`Could not reach the device's loader (${error.message}). Unplug it, hold A (BOOT) while you plug it back in, then press Install again.`);
    }
    try {
      say("Checking the device...");
      const found = await checkDevice(session);
      say(`Device: ${found}. Getting the firmware...`);
      const images = [];
      for (const [name, fallback] of IMAGES) {
        images.push({ name, address: offsetOf(manifest, name, fallback), data: await fetchImage(source, manifest, name + ".bin") });
      }
      // The Smart app goes in only where the release has it: it is built from code made from a Smart dump, so the copy on GitHub leaves it out.
      if (manifest.files && manifest.files["smart.bin"]) {
        try {
          images.push({ name: "smart", address: offsetOf(manifest, "smart", 0x310000), data: await fetchImage(source, manifest, "smart.bin") });
        } catch (error) { /* not next to this page: installed without it */ }
      }
      say("Checking what is on the device...");
      const changed = [];
      for (const image of images) {
        let have = "";
        try { have = String(await session.loader.flashMd5sum(image.address, image.data.length)).toLowerCase(); } catch (error) { /* unknown: written */ }
        if (have !== md5(image.data).toLowerCase()) changed.push(image);
      }
      if (!changed.length) {
        say(`Your device already has everything in version ${manifest.version}. Nothing was written.`);
        return;   // (finally: the loader lets go and the device starts again as it was)
      }
      changed.push(blankOtadata());   // the board starts the Tamagotchi app, whichever app it was in
      await writeImages(session.loader, changed, (fraction) => { progress(fraction); say(`Writing to your device: ${Math.round(fraction * 100)}%. Do not unplug your device.`); });
      flashed = true;
    } finally {
      await finish(session.loader, session.transport);
    }
    progress(null);
    say(`Installed version ${manifest.version}. The device is restarting...`);
    await new Promise((resolve) => setTimeout(resolve, 3000));
    try {
      await openOn(port, { plain: true, seconds: 25 });
      say(`Installed version ${manifest.version}.`);
    } catch (error) {
      say(`Installed version ${manifest.version}. Press Connect device to carry on. If the screen stays off, press the power button.`);
    }
  } catch (error) {
    say((flashed ? "The firmware was written, but: " : "") + (error && error.message ? error.message : String(error)), "error");
  } finally {
    progress(null);
    if (!page.link) showConnection("Not connected.");
    page.setBusy(false);
  }
}

$("install-button").addEventListener("click", install);
window.addEventListener("beforeunload", (event) => { if (page.busy) { event.preventDefault(); event.returnValue = ""; } });
