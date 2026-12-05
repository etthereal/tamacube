// "Add your games": connects to the board over USB (Web Serial) and shows every game file on its card: each .bin in the card's top folder,
// in /roms and in the folders of /roms, with what the board says it is. A new game goes into its family's folder of /roms. The board's side
// is serial J, l, m, E, F and f (docs/SERIAL.md).
import { SerialLink } from "./serial-link.js";
import { Board, compareVersions } from "./board.js";
import { loadConfig, loadSource, fetchManifest } from "./updates.js";
import { serial as usbSerial } from "../vendor/web-serial-polyfill.js";

const $ = (id) => document.getElementById(id);
const params = new URLSearchParams(location.search);
const state = { meetsKind: new Map(), link: null, board: null, entries: [], roms: [], nowPath: "", nowName: "", busy: false, linking: false, showGames: true };

// What a game goes with: its saved game beside it (the Tama-Go, the Friends and the classics keep it in .sav and .sav2, and the board keeps
// older ones as .old) and its picture.
const COMPANION_ENDINGS = [".sav", ".sav2", ".sav.old", ".sav2.old", ".sav.old2", ".sav2.old2", ".prv"];

// The multiplayer (multiplayer.js) is told about the connection through events, and says when a link is running.
const tell = (name, detail) => window.dispatchEvent(new CustomEvent("tamacube:" + name, { detail }));
window.addEventListener("tamacube:linkstate", (event) => { state.linking = !!event.detail; render(); });
const locked = () => state.busy || state.linking || noSerial;

// A browser without Web Serial (Safari, a Firefox before 151, most phones) cannot reach the device at all: the page says so at once, in a banner at its
// top, and nothing in its parts can be pressed: the buttons are grey (the owner, 2 December). The tabs still turn, so the page can be
// read. ?noserial shows the page as such a browser sees it.
// Chrome on Android has Web Serial (since 148) but finds Bluetooth ports only, no USB ones, so its connect window is always empty (the owner
// tried a phone, 3 December). There the page reaches the device through WebUSB instead: Google's web-serial-polyfill opens the chip's own USB
// port (a plain USB serial device, CDC-ACM) and hands back an object that works like a Web Serial port. An Android browser without WebUSB
// (Firefox) cannot connect at all.
export const NO_SERIAL = "This browser cannot connect to the device. Use Chrome or Edge on a computer, or Chrome on Android.";
// Chrome's "Desktop site" (the default on Android tablets) calls itself Linux instead: a Linux browser, not a Chromebook, whose only pointer
// is a touch screen is taken for Android too.
const ua = navigator.userAgent;
const android = /Android/i.test(ua) || navigator.userAgentData?.platform === "Android"
  || (/Linux/.test(ua) && !/CrOS/.test(ua) && navigator.maxTouchPoints > 0 && matchMedia("(pointer: coarse)").matches);
export const viaUsb = android && "usb" in navigator;
const serialApi = viaUsb ? usbSerial : !android && "serial" in navigator ? navigator.serial : null;
export const noSerial = params.has("noserial") || (!serialApi && !params.has("fake"));
$("browser-banner").textContent = NO_SERIAL;
$("browser-banner").hidden = !noSerial;
// (Not `inert`: that also takes the page's words away from a screen reader. The buttons and fields are off, which greys them; the words stay.)
if (noSerial) {
  const main = document.querySelector("main");
  main.classList.add("no-serial");
  main.querySelectorAll("button, input").forEach((control) => { control.disabled = true; });
  main.querySelectorAll("summary").forEach((summary) => {
    summary.setAttribute("aria-disabled", "true");
    summary.tabIndex = -1;
    summary.addEventListener("click", (event) => event.preventDefault());
  });
}

// For install.js.
export const page = {
  get link() { return state.link; },
  get board() { return state.board; },
  get busy() { return state.busy; },
  get linking() { return state.linking; },
  get fake() { return params.has("fake"); },
  setBusy(on) { state.busy = on; render(); },
};
// For borders.js: what is on the card, read it again, and a job that keeps the other buttons off meanwhile.
export const cardEntries = () => state.entries;
export const refreshCard = () => refresh();
export const runJob = (text, job, where = "games") => work(text, job, where);
export const connectBoard = (where = "dialog") => connect(false, where);
export const disconnectBoard = () => disconnect();   // the browser's port chooser: call it straight from a click

// The connect row (Connect, Disconnect, how it stands) is on both tabs: one connection, shown in both places.
const each = (selector, job) => document.querySelectorAll(selector).forEach(job);
export function showConnection(text) {
  each(".connection-status", (span) => { span.textContent = text; });
}

// ---- where the page tells what it is doing: the section the action was started from ------------------------------------------------------
// "games" (step 2), "borders" (step 3's list), "dialog" (the border window), "multi" (the multiplayer tab). Each has a plain bar ("Working...
// 42 %") and a message line; nothing shows anywhere else. The bar only moves forward: steps that know how far they are set it, and between
// them it creeps on towards 90 %, so it never stands still while the device works.
const MESSAGE_IDS = { games: "file-message", borders: "border-list-status", dialog: "border-status", gallery: "gallery-status", multi: "multi-message", dlc: "dlc-message" };
let place = "games";
let barCeiling = 90;
// The connection's own steps use this much of the bar: all of it, or the first part when the multiplayer tab copies the game afterwards.
let connectSpan = 1;
function stepBar(fraction, upTo) {
  setProgress("", fraction === undefined ? undefined : fraction * connectSpan, upTo * connectSpan);
}
// What the multiplayer tab does once a connection made there has read the card (multiplayer.js: the game is copied, inside the same bar).
let afterConnect = null;
export function setAfterConnect(job) { afterConnect = job; }   // the creep stops below this: the step running now ends there (the next step moves it on)
let barValue = 0, creep = null, hideTimer = null, barRunning = false, barPlace = "games", barLabel = "Working";
// What the bar shows glides towards barValue (where the work is) at an even pace, every screen frame: a step that finishes never makes it
// jump (the owner: "nice and smooth", 26 November).
let shown = 0, frame = 0, ending = false, lastFrameMs = 0, atFull = null;   // atFull: resolves the promise endProgress gave
function drawBar(nowMs) {
  frame = 0;
  const bar = $("work-" + barPlace);
  if (!bar) return;
  const seconds = lastFrameMs ? Math.min(0.1, (nowMs - lastFrameMs) / 1000) : 0.016;
  lastFrameMs = nowMs;
  const gap = barValue - shown;
  if (gap > 0) shown += Math.min(gap, Math.max(1.5 * seconds, gap * 4 * seconds), (ending ? 70 : 30) * seconds);   // at most 30 % a second (70 at the end), on any screen
  bar.querySelector(".work-text").textContent = `${barLabel}... ${Math.floor(shown)}%`;
  bar.querySelector("progress").value = shown;
  if (ending && shown >= 99.9) {   // full: what was loaded shows now (atFull), the bar a moment later goes away
    ending = false;
    shown = 100;
    bar.querySelector(".work-text").textContent = `${barLabel}... 100%`;
    bar.querySelector("progress").value = 100;
    if (atFull) { atFull(); atFull = null; }
    hideTimer = setTimeout(() => { bar.hidden = true; }, 350);
    return;
  }
  if (barRunning || ending) frame = requestAnimationFrame(drawBar);
  else lastFrameMs = 0;
}
function showBar() {
  const bar = $("work-" + barPlace);
  if (!bar) return;
  bar.hidden = false;
  if (!frame) frame = requestAnimationFrame(drawBar);
}
// label: what the bar says it is doing ("Uploading"), from the job's own text without its dots.
function startProgress(where = place, label = "Working") {
  clearTimeout(hideTimer);
  document.querySelectorAll(".work").forEach((bar) => { bar.hidden = true; });
  barPlace = where;
  barRunning = true;
  barValue = 2;
  shown = 0;
  ending = false;
  lastFrameMs = 0;
  barCeiling = 90;
  clearInterval(creep);
  creep = null;
  barLabel = label.replace(/[.\s]+$/, "") || "Working";
  showBar();
  progressStep(barLabel);
}
// The page works on its own again (or does the next thing): the bar says so and creeps on.
// fraction: where the bar is now; upTo: how far it may creep while this step runs (both 0..1).
function progressStep(label, fraction, upTo) {
  if (!barRunning) return;
  barLabel = label;
  setProgress(label, fraction, upTo);
  if (!creep) creep = setInterval(() => { if (barValue < barCeiling) barValue += (barCeiling - barValue) * 0.012; showBar(); }, 50);
}
export function setProgress(text, fraction, upTo) {
  if (!barRunning) return;   // (the installer has its own bar)
  if (fraction !== undefined && fraction !== null) barValue = Math.max(barValue, Math.min(99, fraction * 100));
  if (upTo !== undefined) barCeiling = Math.max(barValue, upTo * 100);
  showBar();
}
// done: false when the job did not get there (not connected, an error): the bar stops and goes at once, the red message says why.
// Returns a promise that resolves when the bar has reached 100 % (at once when it stops): what was loaded is shown then.
function endProgress(done = true) {
  clearInterval(creep);
  creep = null;
  barRunning = false;
  if (!done) {
    cancelAnimationFrame(frame);
    frame = 0;
    ending = false;
    const bar = $("work-" + barPlace);
    if (bar) bar.hidden = true;
    return Promise.resolve();
  }
  barValue = 100;
  ending = true;   // it glides to 100 %, then goes (drawBar)
  const full = new Promise((resolve) => { atFull = resolve; });
  // A tab in the background gets no animation frames: the bar would never reach 100 % and the job would never end. Two seconds is plenty
  // for the glide on a visible page; after that it is over regardless (27 November).
  const waitingFor = atFull;
  setTimeout(() => {
    if (atFull !== waitingFor) return;
    ending = false;
    const bar = $("work-" + barPlace);
    if (bar) bar.hidden = true;
    atFull = null;
    waitingFor();
  }, 2000);
  showBar();
  if (!$("work-" + barPlace)) { atFull(); atFull = null; }   // (no bar to watch)
  return full;
}

// ---- small helpers ----------------------------------------------------------------------------------------------------------------

function say(text, kind = "") {
  const box = $(MESSAGE_IDS[place] || "file-message");
  box.textContent = text;
  box.className = kind;
}

function baseName(path) {
  return path.split("/").pop();
}

function parentOf(path) {
  const cut = path.lastIndexOf("/");
  return cut <= 0 ? "/" : path.slice(0, cut);
}

function join(folder, name) {
  return folder === "/" ? "/" + name : folder + "/" + name;
}

// A game file ends in ".bin", or in ".bin.sav": a tamaemu save, which is the game's whole flash with the saved game in it. The board
// runs it like a .bin and saves into it (TamaBoard board_games.h), and names it "<name>.sav" so it does not read like the .bin beside it.
const ROM_ENDING = /\.bin(\.sav)?$/i;
function romEnding(path) {
  const found = ROM_ENDING.exec(path);
  return found ? found[0] : "";
}
function withoutBin(path) {
  return path.replace(ROM_ENDING, (all, sav) => (sav ? ".sav" : ""));
}

function megabytes(bytes) {
  if (bytes < 1024) return bytes + " B";
  if (bytes < 1048576) return Math.max(1, Math.round(bytes / 1024)) + " KB";
  return (bytes / 1048576).toFixed(bytes >= 10485760 ? 0 : 1) + " MB";
}

function saveBlob(name, data) {
  const url = URL.createObjectURL(new Blob([data], { type: "application/octet-stream" }));
  const a = document.createElement("a");
  a.href = url;
  a.download = name;
  document.body.appendChild(a);
  a.click();
  a.remove();
  setTimeout(() => URL.revokeObjectURL(url), 60000);
}

// One job at a time: the board's serial line does one thing at once.
async function work(startText, job, where = "games") {
  if (locked()) return;
  place = where;
  state.busy = true;
  render();
  say("");
  startProgress(where, startText);
  let done = true;   // a job that gives up returns false
  try {
    done = (await job()) !== false;
  } catch (error) {
    done = false;
    const text = error && error.message ? error.message : String(error);
    say(text, "error");
    if (!state.board) showConnection(text);
  } finally {
    await endProgress(done);   // the bar reaches 100 % first; then the games, the borders and the rest show (the owner, 26 November)
    state.busy = false;
    place = "games";
    render();
    if (state.pendingListing) {
      const listing = state.pendingListing;
      state.pendingListing = null;
      tell("listing", listing);
    }
  }
}

// The games of the other apps on the chip, by the names they load (firmware/smart romcache.cpp, TamaBoard board_games.cpp).
const APP_GAMES = [["/smart.bin", "Smart", "smart"], ["/pix_party.bin", "Pix Party", "pix"], ["/pix_v3.bin", "Pix", "pix"]];
// The order of the list (the owner, 26 November): Classic, Tama-Go, Plus Color, iD L, P's, then Meets / On, Smart, Pix; each family by name.
const FAMILIES = [/^e0c6$/, /^tamago$/, /^friends$/, /^plus-color/, /^(idl|id)/, /^ps$/, /^4u/, /^meets$/, /^smart$/, /^pix$/];
function familyOrder(rom) {
  if (!rom.game) return FAMILIES.length + 1;   // a file the board does not know as a game: after the games
  const i = FAMILIES.findIndex((re) => re.test(rom.device || ""));
  return i < 0 ? FAMILIES.length : i;
}

// Where the board looks for games: the card's top folder, /roms and the folders in it. (The Tama-Go's figures are .bin files too.)
function isGameFile(path) {
  const p = path.toLowerCase();
  if (!ROM_ENDING.test(p)) return false;
  return parentOf(p) === "/" || (p.startsWith("/roms/") && !p.startsWith("/roms/figures/"));
}

// The folders the board makes in /roms on a new card, one for each family (TamaBoard board_games.cpp ROM_FOLDERS), by the name the
// board gives a game. Its game list shows a game in /roms/iD L under "iD L", as it shows a loose iD L game.
const FOLDER_OF = { "iD L": "iD L", "iD L E": "iD L", "iD L 15th": "iD L", "Spacey": "iD L", "iD": "iD", "iD Melody": "iD", "4U": "4U", "4U+": "4U",
  "Plus Color": "Plus Color", "Hexagontchi": "Plus Color", "P's": "P's", "Classic": "Classic", "Tama-Go": "Tama-Go", "Friends": "Friends" };
// A Meets and an On are one kind of game to the board; which it is, is the word at 0x368 of the file (board_games.cpp MEETS_BUILDS).
const ON_BUILDS = new Set([0x001e41c4, 0x001e277c, 0x001df164]);
const MEETS_BUILD_OFFSET = 0x368;
function familyFolder(rom) {
  if (!rom.game) return null;
  if (rom.family) return rom.family;   // the board's own word (firmware of 30 November on); below: what an older one leaves to the page
  if (rom.game === "Meets") return rom.on === undefined ? null : rom.on ? "ON" : "Meets";
  return FOLDER_OF[rom.game] || null;
}
// The folder of /roms a loose game belongs in, as the card spells it; null when it is in a folder already, is being played, is another
// app's game, or the card has no such folder (the owner's own folders are left as they are: nothing is made here).
function folderFor(rom) {
  const family = familyFolder(rom);
  const at = parentOf(rom.path).toLowerCase();
  if (!family || rom.app || isPlaying(rom) || (at !== "/" && at !== "/roms")) return null;
  const folder = state.entries.find((e) => e.type === "dir" && e.path.toLowerCase() === ("/roms/" + family).toLowerCase());
  return folder ? folder.path : null;
}

// ---- the card ---------------------------------------------------------------------------------------------------------------------

async function refresh() {
  let noCard = false;
  try {
    stepBar(undefined, 0.75);
    state.entries = await state.board.listAll();
  } catch (error) {
    if (!state.board.waitingForRom) throw error;
    state.entries = [];   // a board with no game yet: without a card it has nothing to list
    noCard = /no microSD card/.test(error.message);
  }
  stepBar(0.75, 0.95);
  const listing = await state.board.list();
  // The device did not send its game list (the card's files came, the list did not): the page says so, and does not call its games
  // "Not recognised" or the card empty (3 December).
  state.listUnanswered = listing.answered === false;
  if (state.busy) state.pendingListing = listing;   // told once the bar is full (work)
  else tell("listing", listing);
  state.nowPath = listing.nowPlayingPath || "";
  state.nowName = listing.nowPlaying || "";
  // Every game file on the card is a row (the owner, 30 November: the list showed only the files the board's answer named, and that answer
  // lost lines on the way). What a file is, is the board's reading of its content, not its name; a file it does not know says so.
  const known = new Map(listing.files.filter((f) => f.game).map((f) => [f.path.toLowerCase(), f]));
  const sizeOf = (f) => (f.size != null ? f.size : (state.entries.find((e) => e.path === f.path) || {}).size || 0);
  const onCard = state.entries.length ? state.entries.filter((e) => e.type === "file") : listing.files;   // (no card listing: the board's own)
  state.roms = [];
  for (const file of onCard) {
    if (!isGameFile(file.path)) continue;
    const key = file.path.toLowerCase();
    const is = known.get(key);
    // The Smart and Pix apps' games: the main app does not list them (it cannot play them); they are found by the names those apps load.
    const app = APP_GAMES.find(([path]) => path === key);
    if (is) state.roms.push({ path: file.path, game: is.game, device: is.device, family: is.family, size: sizeOf(file) });
    else if (app) state.roms.push({ path: file.path, game: app[1], device: app[2], size: sizeOf(file), app: true });
    else state.roms.push({ path: file.path, game: null, device: null, size: sizeOf(file) });
    known.delete(key);
  }
  for (const f of known.values()) state.roms.push({ path: f.path, game: f.game, device: f.device, size: sizeOf(f) });   // (the game in the chip itself)
  for (const rom of state.roms) {   // a Meets or an On: kept from the upload, where the file's own bytes said which
    const on = state.meetsKind.get(rom.path.toLowerCase());
    if (on !== undefined) rom.on = on;
  }
  state.roms.sort((a, b) => familyOrder(a) - familyOrder(b) || baseName(a.path).localeCompare(baseName(b.path), undefined, { sensitivity: "base" }));
  if (noCard) { say("A microSD card is required. Put one in, then press Refresh."); return; }
  if (state.listUnanswered && place !== "borders" && place !== "dialog") {   // (the borders do not come from the game list)
    say(`The device did not send its game list. ${place === "games" ? "Press Refresh." : "Press Disconnect, then connect again."}`, "error");
    return;
  }
  if (place !== "games") return;   // (read again after a border was put on: the games' own line stays as it was)
  say(state.roms.length ? "" : "No ROMs found on the microSD card. Upload one to add it.");
}

// Is this the game the board is playing? By its path when the board gives it (firmware of 24 November on), else by its name, which the board
// cuts at 23 characters.
function isPlaying(rom) {
  if (state.nowPath) return rom.path.toLowerCase() === state.nowPath.toLowerCase();
  const running = state.nowName.toLowerCase(), name = baseName(withoutBin(rom.path)).toLowerCase();
  return !!running && (name === running || (running.length >= 23 && name.startsWith(running)));
}

function companionsOf(romPath) {
  const base = withoutBin(romPath).toLowerCase();
  const name = baseName(withoutBin(romPath)).toLowerCase();
  const wanted = new Set(COMPANION_ENDINGS.map((ending) => base + ending).concat("/previews/" + name + ".prv"));
  if (base === "/pix_party") wanted.add("/pix.sav");   // the Pix Party keeps its save under the older name
  return state.entries.filter((e) => e.type === "file" && wanted.has(e.path.toLowerCase())).map((e) => e.path);
}

// ---- is there a newer firmware --------------------------------------------------------------------------------------------------

// The latest release: from the GitHub folder config.json names (webapp/firmware in the repo, read at raw.githubusercontent.com: that works
// when the repository is public). While it is private, or offline, the copy next to the page (firmware/manifest.json) is used instead.
export async function latestRelease() {
  const source = loadSource(await loadConfig());
  try {
    return { source, manifest: await fetchManifest(source) };
  } catch (error) {
    if (source.mode !== "github") throw error;
    const bundled = { ...source, mode: "bundled" };
    return { source: bundled, manifest: await fetchManifest(bundled) };
  }
}

// Compares the version the board runs with the latest release. The Install button is the coloured one while there may be something to
// install (no board read yet, a new version, or the check failed) and a plain one once the board is known to be up to date. With a new
// version for a board that runs an older one it says "Update Tamacube".
async function showUpdateStatus(boardVersion) {
  const line = $("update-line");
  const needsInstall = (yes, update = false) => {
    $("install-button").classList.toggle("main", yes);
    $("install-button").textContent = update ? "Update Tamacube" : "Install Tamacube";
  };
  if (!boardVersion) {
    line.textContent = "Connect your device to check for updates.";
    needsInstall(true);
    return;
  }
  try {
    const { manifest } = await latestRelease();
    const behind = compareVersions(boardVersion, manifest.version) < 0;
    line.textContent = behind ? `New version ${manifest.version} available.` : "Currently up to date.";
    needsInstall(behind, behind);
  } catch (error) {
    line.textContent = "Could not check for updates.";
    needsInstall(true);
  }
}

// ---- connecting -------------------------------------------------------------------------------------------------------------------

function connectionLost(text) {
  state.link = null;
  state.board = null;
  state.entries = [];
  state.roms = [];
  state.busy = false;
  showConnection(text);
  showUpdateStatus(null);
  tell("disconnected");
  render();
}

// showGames: the games list opens with the connection (Connect board in step 2); from the border window it stays folded.
// What the bar says while a connection is made, by the section it was made from (the owner, 26 November).
const CONNECT_LABELS = { games: "Reading your games", borders: "Reading your borders", gallery: "Reading your borders", dialog: "Connecting to your device", multi: "Connecting to your device", dlc: "Checking your game" };

async function connect(showGames = true, where = "games") {
  const connecting = CONNECT_LABELS[where] || "Connecting to your device";
  state.showGames = showGames;
  connectSpan = where === "multi" && afterConnect ? 0.45 : 1;   // the rest of the bar: copying the game
  state.connectPlace = where;   // (the multiplayer tab lets go again when the device plays a game it cannot link)
  if (noSerial) {
    showConnection(NO_SERIAL);
    return;
  }
  if (params.has("fake")) {   // a board that is a list in memory, to try the page without hardware
    const { FakeBoard } = await import("./fake-board.js");
    await work(connecting, async () => {   // (as a real connection: the board is set inside the job, a moment for the bar)
      await new Promise((r) => setTimeout(r, 600));
      state.board = new FakeBoard();
      state.link = state.board;
      showConnection("Connected: a pretend device (no hardware).");
      showUpdateStatus(state.board.version);
      tell("connected", { link: state.link, board: state.board, where: state.connectPlace });
      await refresh();
      if (where === "multi" && afterConnect) await afterConnect(state.pendingListing, state.board);
    }, where);
    connectSpan = 1;
    return;
  }
  // The browser's own window asks for the port: the page shows nothing beside it (the owner, 2 December). The bar starts once a port is picked.
  if (locked()) return;
  let port = null, pickFailed = null;
  try {
    port = await pickPort();
  } catch (error) {
    if (error && error.name === "NotFoundError") { showConnection("No device chosen."); return; }   // the chooser was closed
    pickFailed = error;
  }
  await work(connecting, async () => {
    if (pickFailed) throw pickFailed;
    showConnection("Connecting...");
    progressStep(connecting, 0, 0.05 * connectSpan);
    try {
      await openOn(port);
    } catch (error) {
      if (!error.refusedWithoutReset) throw error;
      const go = confirm("The browser could not open the device without restarting it. That usually means another tab or program has the device open: close it and try again.\n\nOr go on: the device restarts and reloads its game, which takes a few seconds.");
      if (!go) { say(""); showConnection("Not connected: the device was left alone."); return false; }
      await openOn(port, { plain: true });
    }
    if (where === "multi" && afterConnect) await afterConnect(state.pendingListing, state.board);   // inside the same bar
  }, where);
  connectSpan = 1;
}

export function pickPort() {
  return serialApi.requestPort({ filters: [{ usbVendorId: 0x303a }] });   // Espressif: the board's own USB port
}

// The port again after the board restarted (an install ends so). A Web Serial port lives on; a WebUSB device comes back as a new one, which
// the browser hands out without asking again, as the page already had leave to use it.
export async function portAgain(port) {
  if (!viaUsb) return port;
  for (let tries = 0; tries < 10; tries++) {
    const ports = await usbSerial.getPorts();
    const back = ports.find((p) => p.getInfo().usbVendorId === 0x303a);
    if (back) return back;
    await new Promise((resolve) => setTimeout(resolve, 500));
  }
  return port;
}

// Opens the port and talks to the board. plain: the way that restarts the board; otherwise the gentle way, which leaves its game alone.
export async function openOn(port, { plain = false, seconds = 30 } = {}) {
  const link = new SerialLink(port, noticeBoardLine);
  link.onClosed = () => { if (state.link === link) connectionLost("The device was unplugged."); };
  await link.open({ plain });
  stepBar(0.05, 0.15);
  const board = new Board(link);
  if (!(await board.handshake(seconds))) {
    await link.close();
    throw new Error("Connected, but the device did not answer.");
  }
  state.link = link;
  state.board = board;
  showConnection(`Connected: Tamacube firmware ${board.version}.`);
  stepBar(0.15, 0.75);
  showUpdateStatus(board.version);
  try { console.log("[tamacube] board clock: " + (await board.syncClock())); }   // (never stops the connection)
  catch (error) { console.log("[tamacube] board clock not synced: " + error.message); }
  tell("connected", { link, board, where: state.connectPlace });
  await refresh();
}

// The device restarts when its game is switched (or its menu restarts it), and the port can stay open through that: the page kept the old game
// list (the owner, 26 November). Its boot line is noticed among the lines nobody asked for; once the game has loaded it is read again.
let restartTimer = null;
function noticeBoardLine(line) {
  if (!/\[tama\] Tama-emu32 \S+ boot/.test(line) || !state.board) return;
  clearTimeout(restartTimer);
  restartTimer = setTimeout(readAgainAfterRestart, 6000);   // (a game takes a few seconds to load before the device answers)
}
async function readAgainAfterRestart() {
  if (!state.board) return;
  if (locked()) { restartTimer = setTimeout(readAgainAfterRestart, 2000); return; }
  const where = state.connectPlace || "games";
  connectSpan = where === "multi" && afterConnect ? 0.45 : 1;
  await work(CONNECT_LABELS[where] || "Connecting to your device", async () => {
    if (!(await state.board.handshake(30))) throw new Error("The device restarted and did not answer. Press Disconnect, then connect again.");
    showConnection(`Connected: Tamacube firmware ${state.board.version}.`);
    tell("connected", { link: state.link, board: state.board, where });
    await refresh();
    if (where === "multi" && afterConnect) await afterConnect(state.pendingListing, state.board);
  }, where);
  connectSpan = 1;
}

// Lets go of the port without ending the job that is running (the installer needs it for itself). Returns the port, or null.
export async function releasePort() {
  const link = state.link;
  if (!link) return null;
  state.link = null;
  state.board = null;
  state.entries = [];
  state.roms = [];
  showConnection("Installing...");
  tell("disconnected");
  await link.close();
  render();
  return link.port;
}

async function disconnect() {
  if (state.linking) {   // a link is running: stop it, give it a moment to tell the board, then let go of the port
    tell("stoplink");
    for (let i = 0; i < 60 && state.linking; i++) await new Promise((resolve) => setTimeout(resolve, 50));
  }
  if (state.link) await state.link.close();
  connectionLost("Not connected.");
  say("");
}

// ---- what the buttons do ------------------------------------------------------------------------------------------------------------

// Moves loose games into their family's folder of /roms, their saved games with them. Returns [name, folder] of each one moved.
// Only freshly uploaded games come here: the board lists a game by what it is wherever its file lies, so the ones already on the
// card are left where they are (a "Sort into folders" button was taken out the day it was added: the owner, 30 November).
async function sortIntoFolders(roms) {
  const moved = [];
  for (const rom of roms) {
    const folder = folderFor(rom);
    if (!folder) continue;
    const target = join(folder, baseName(rom.path));
    if (state.entries.some((e) => e.path.toLowerCase() === target.toLowerCase())) continue;   // one of that name is there already
    const companions = companionsOf(rom.path).filter((file) => !file.startsWith("/previews/"));   // the board makes a new picture
    await state.board.move(rom.path, target);
    for (const file of companions) await state.board.move(file, join(folder, baseName(file)));
    if (state.meetsKind.has(rom.path.toLowerCase())) state.meetsKind.set(target.toLowerCase(), state.meetsKind.get(rom.path.toLowerCase()));
    moved.push([baseName(withoutBin(rom.path)), folder]);
  }
  return moved;
}

// A ROM goes to /roms, the board says what it is, and it is moved into that family's folder (/roms/iD L ...), where the card has one.
async function uploadFiles(fileList) {
  const files = [...fileList].filter((f) => ROM_ENDING.test(f.name));
  if (!files.length) {
    if (fileList.length) say("Only .bin and .bin.sav files can be added here.", "error");
    return;
  }
  if (!state.board) return;
  await work("Uploading...", async () => {
    const sent = [];
    for (let i = 0; i < files.length; i++) {
      const file = files[i];
      // The same game file anywhere the board looks for games is the one to replace: a second copy would show twice in its list.
      const there = state.entries.find((e) => e.type === "file" && isGameFile(e.path) && baseName(e.path).toLowerCase() === file.name.toLowerCase());
      const path = there ? there.path : join("/roms", file.name);
      if (there && !confirm(`${path} is already on the card. Replace it?`)) continue;
      const bytes = new Uint8Array(await file.arrayBuffer());
      if (bytes.length >= MEETS_BUILD_OFFSET + 4) {
        const word = new DataView(bytes.buffer).getUint32(MEETS_BUILD_OFFSET, true);
        state.meetsKind.set(path.toLowerCase(), ON_BUILDS.has(word));
      }
      const label = files.length > 1 ? ` (${i + 1} of ${files.length})` : "";
      await state.board.upload(path, bytes, (done, total) => { say(`Uploading ${file.name}${label}: ${Math.round((done / total) * 100)}%`); setProgress(`Uploading ${file.name}${label}`, (i + done / total) / files.length * 0.85); });
      sent.push(path.toLowerCase());
    }
    if (!sent.length) return false;
    setProgress("Reading your games", 0.85, 0.95);
    await refresh();
    if (state.listUnanswered) { say("Uploaded, but the device did not send its game list. Press Refresh.", "error"); return; }   // (what the new files are is not known yet)
    const fresh = state.roms.filter((r) => sent.includes(r.path.toLowerCase()));
    const moved = await sortIntoFolders(fresh);
    if (moved.length) await refresh();
    const unknown = fresh.filter((r) => !r.game).map((r) => baseName(r.path));
    const where = moved.length ? " " + moved.map(([name, folder]) => `${name} is in ${folder}.`).join(" ") : "";
    if (unknown.length) say(`Uploaded, but the device does not know ${unknown.join(", ")} as a game: it will not be in its game list.${where}`, "error");
    else say("Uploaded." + where);
  });
}

async function download(path) {
  await work("Downloading...", async () => {
    const data = await state.board.download(path, (done, total) => { say(`Downloading ${baseName(path)}: ${Math.round((done / total) * 100)}%`); setProgress(`Downloading ${baseName(path)}`, done / total * 0.95); });
    saveBlob(baseName(path), data);
    say(`Downloaded ${baseName(path)}.`);
  });
}

// A game: its file and the saves that go with it are renamed together.
async function renameGame(rom) {
  const ending = romEnding(rom.path);   // ".bin", or a tamaemu save's ".bin.sav": the new name keeps it
  const stem = rom.path.slice(0, rom.path.length - ending.length);
  const old = baseName(stem);
  const answer = prompt("New name for this game:", old);
  const name = answer && answer.trim().replace(ROM_ENDING, "");
  if (!name || name === old) return;
  if (/[\/\\]/.test(name)) { say("A name cannot have a / in it.", "error"); return; }
  const target = join(parentOf(rom.path), name + ending);
  const companions = companionsOf(rom.path).filter((file) => !file.startsWith("/previews/"));   // the board makes a new picture for the new name
  await work("Renaming...", async () => {
    await state.board.move(rom.path, target);
    for (const file of companions) {
      await state.board.move(file, join(parentOf(file), name + file.slice(stem.length)));
    }
    await refresh();
    say(`${old} is now ${name}. Its resume point starts over; the save inside the game is kept.`);
  });
}

async function removeGame(rom) {
  const companions = companionsOf(rom.path);
  // (its save files and picture go with it, without being listed: the owner, 26 November)
  if (!confirm(`Delete ${baseName(withoutBin(rom.path))}\n\nYour save will also be lost\n\nThis cannot be undone.`)) return;
  await work("Removing", async () => {
    await state.board.remove(rom.path);
    for (const file of companions) await state.board.remove(file);
    await refresh();
    say(`Deleted ${baseName(withoutBin(rom.path))}.`);
  });
}

// ---- drawing it ---------------------------------------------------------------------------------------------------------------------

function button(label, onClick, disabled = false) {
  const b = document.createElement("button");
  b.type = "button";
  b.textContent = label;
  b.disabled = disabled;
  b.addEventListener("click", onClick);
  return b;
}

function headings(columns) {
  const head = $("file-head");
  head.replaceChildren();
  const tr = head.insertRow();
  for (const [text, shown] of columns) {   // a heading that is not shown is still read aloud
    const th = document.createElement("th");
    th.scope = "col";
    if (shown) th.textContent = text;
    else th.setAttribute("aria-label", text);
    tr.append(th);
  }
}

function emptyRow(body, columns, text) {
  const td = body.insertRow().insertCell();
  td.colSpan = columns;
  td.textContent = text;
}

function drawGames(body) {
  headings([["Game", true], ["Type", false], ["Size", true], ["Actions", false]]);
  if (!state.roms.length) emptyRow(body, 4, "No ROMs yet.");
  for (const rom of state.roms) {
    const tr = body.insertRow();
    const playing = isPlaying(rom);
    const name = tr.insertCell();
    name.className = "name";
    name.title = rom.path;   // where the file is on the card
    name.textContent = baseName(withoutBin(rom.path));
    if (parentOf(rom.path) !== "/") {
      const where = document.createElement("span");
      where.className = "quiet";
      where.textContent = "  " + parentOf(rom.path);
      name.append(where);
    }
    const kind = tr.insertCell();
    kind.className = "kind";
    kind.textContent = rom.game ? rom.game + (playing ? " (playing)" : "") : state.listUnanswered ? "" : "Not recognised";
    if (!rom.game && !state.listUnanswered) {
      kind.classList.add("unknown");
      kind.title = "The device does not know this file as a game, so it is not in its game list.";
      kind.setAttribute("aria-description", kind.title);   // (a title alone is only there for a mouse)
    }
    const size = tr.insertCell();
    size.className = "size";
    size.textContent = megabytes(rom.size);
    const actions = tr.insertCell();
    actions.className = "actions";
    const get = button("Download", () => download(rom.path), locked());
    const rename = button("Rename", () => renameGame(rom), locked() || playing || !!rom.app);
    const del = button("Delete", () => removeGame(rom), locked() || playing);
    for (const b of [get, rename, del]) b.setAttribute("aria-label", `${b.textContent} ${name.firstChild.textContent}`);   // read aloud, each says which game it is for
    actions.append(get, " ");
    if (playing) rename.title = del.title = "The device is playing this game";
    else if (rom.app) rename.title = `The ${rom.device === "smart" ? "Smart" : "Pix"} app looks for this exact name`;
    for (const b of [rename, del]) if (b.title) b.setAttribute("aria-description", b.title);
    actions.append(rename, " ", del);
  }
}

function render() {
  const connected = !!state.board;
  each(".connect-button", (b) => { b.hidden = connected; b.disabled = locked(); });
  each(".disconnect-button", (b) => { b.hidden = !connected; b.disabled = state.busy; });
  $("install-button").disabled = locked();
  if (state.busy) {   // working: the list stays as it was until the bar is full (work draws it then)
    for (const id of ["upload-button", "refresh-button"]) $(id).disabled = true;
    document.querySelectorAll("#file-rows button").forEach((b) => { b.disabled = true; });
    return;
  }
  $("files").hidden = !connected || !state.showGames;
  for (const id of ["upload-button", "refresh-button"]) $(id).hidden = $("files").hidden;   // (they sit in the connection's row)
  $("roms-hint").hidden = connected;
  $("games-folded").hidden = !connected || state.showGames;
  if (connected && !state.showGames)
    $("games-count").textContent = `${state.roms.length} game${state.roms.length === 1 ? "" : "s"} on the card.`;
  if (!connected) return;

  for (const id of ["upload-button", "refresh-button"]) $(id).disabled = locked();

  const body = $("file-rows");
  body.replaceChildren();
  drawGames(body);
}

// ---- wiring -------------------------------------------------------------------------------------------------------------------------

each(".connect-button", (b) => b.addEventListener("click", () => connect(true, b.closest("#panel-multiplayer") ? "multi" : b.closest("#panel-dlc") ? "dlc" : "games")));
$("show-games").addEventListener("click", () => { state.showGames = true; render(); });
each(".disconnect-button", (b) => b.addEventListener("click", disconnect));
$("refresh-button").addEventListener("click", () => work("Reading your games", refresh));
$("upload-button").addEventListener("click", () => $("upload-input").click());
$("upload-input").addEventListener("change", (event) => { uploadFiles(event.target.files); event.target.value = ""; });
const drop = $("files");
drop.addEventListener("dragover", (event) => { event.preventDefault(); });
drop.addEventListener("drop", (event) => { event.preventDefault(); uploadFiles(event.dataTransfer.files); });
render();
