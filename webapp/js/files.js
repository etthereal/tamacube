// "Your ROMs": connects to the board over USB (Web Serial) and shows the games on its card. "Show all files on the card" switches to the whole
// card as a file browser. The board's side is serial J, l, m, E, F and f (docs/SERIAL.md).
import { SerialLink } from "./serial-link.js";
import { Board, compareVersions } from "./board.js";
import { loadConfig, loadSource, fetchManifest } from "./updates.js";

const $ = (id) => document.getElementById(id);
const params = new URLSearchParams(location.search);
const state = { link: null, board: null, entries: [], roms: [], nowPath: "", nowName: "", folder: "/", showAll: false, busy: false, linking: false, showGames: true };

// What a game goes with: its saved game beside it (the Tama-Go, the Friends and the classics keep it in .sav and .sav2, and the board keeps
// older ones as .old) and its picture.
const COMPANION_ENDINGS = [".sav", ".sav2", ".sav.old", ".sav2.old", ".sav.old2", ".sav2.old2", ".prv"];

// The multiplayer (multiplayer.js) is told about the connection through events, and says when a link is running.
const tell = (name, detail) => window.dispatchEvent(new CustomEvent("tamacube:" + name, { detail }));
window.addEventListener("tamacube:linkstate", (event) => { state.linking = !!event.detail; render(); });
const locked = () => state.busy || state.linking;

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
// them it creeps on towards 90 %, so it never stands still while the Tama works.
const MESSAGE_IDS = { games: "file-message", borders: "border-list-status", dialog: "border-status", multi: "multi-message", dlc: "dlc-message" };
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
let barValue = 0, creep = null, hideTimer = null, barRunning = false, barPlace = "games", barLabel = "Working", barWaiting = false;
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
  bar.querySelector(".work-text").textContent = barWaiting ? barLabel : `${barLabel}... ${Math.floor(shown)}%`;   // (waiting for the owner: no number)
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
// waiting: the page waits for the owner (the browser's port window), so the bar stands still and says what to do, until progressStep.
export function startProgress(where = place, label = "Working", waiting = false) {
  clearTimeout(hideTimer);
  document.querySelectorAll(".work").forEach((bar) => { bar.hidden = true; });
  barPlace = where;
  barRunning = true;
  barValue = waiting ? 0 : 2;
  shown = 0;
  ending = false;
  lastFrameMs = 0;
  barCeiling = 90;
  clearInterval(creep);
  creep = null;
  barWaiting = waiting;
  barLabel = waiting ? label : label.replace(/[.\s]+$/, "") || "Working";
  showBar();
  if (!waiting) progressStep(barLabel);
}
// The page works on its own again (or does the next thing): the bar says so and creeps on.
// fraction: where the bar is now; upTo: how far it may creep while this step runs (both 0..1).
export function progressStep(label, fraction, upTo) {
  if (!barRunning) return;
  barWaiting = false;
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
export function endProgress(done = true) {
  clearInterval(creep);
  creep = null;
  barWaiting = false;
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

function withoutBin(path) {
  return path.replace(/\.bin$/i, "");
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
async function work(startText, job, where = "games", waiting = false) {
  if (locked()) return;
  place = where;
  state.busy = true;
  render();
  say("");
  startProgress(where, startText, waiting);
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
  const i = FAMILIES.findIndex((re) => re.test(rom.device || ""));
  return i < 0 ? FAMILIES.length : i;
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
    noCard = /no memory card/.test(error.message);
  }
  stepBar(0.75, 0.95);
  const listing = await state.board.list();
  if (state.busy) state.pendingListing = listing;   // told once the bar is full (work)
  else tell("listing", listing);
  state.nowPath = listing.nowPlayingPath || "";
  state.nowName = listing.nowPlaying || "";
  state.roms = listing.files
    .filter((f) => f.game)   // only what the board recognised as a game: its reading of the file, not its name
    .map((f) => ({ path: f.path, game: f.game, device: f.device, size: f.size != null ? f.size : (state.entries.find((e) => e.path === f.path) || {}).size || 0 }));
  // The Smart and Pix apps' games: the main app does not list them (it cannot play them); they are found by the names those apps load.
  for (const [path, game, device] of APP_GAMES) {
    const entry = state.entries.find((e) => e.type === "file" && e.path.toLowerCase() === path);
    if (entry && !state.roms.some((r) => r.path.toLowerCase() === path)) state.roms.push({ path: entry.path, game, device, size: entry.size, app: true });
  }
  state.roms.sort((a, b) => familyOrder(a) - familyOrder(b) || baseName(a.path).localeCompare(baseName(b.path), undefined, { sensitivity: "base" }));
  if (state.folder !== "/" && !state.entries.some((e) => e.type === "dir" && e.path === state.folder)) state.folder = "/";
  const files = state.entries.filter((e) => e.type === "file");
  if (noCard) { say("A microSD card is required. Put one in, then press Refresh."); return; }
  if (place !== "games") return;   // (read again after a border was put on: the games' own line stays as it was)
  say(state.showAll ? `${files.length} files, ${megabytes(files.reduce((sum, f) => sum + f.size, 0))} on the card.` : state.roms.length ? "" : "No ROMs found on the microSD card. Upload one to add it.");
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

function childrenOf(folder) {
  const children = state.entries.filter((e) => parentOf(e.path) === folder);
  return children.sort((a, b) => (a.type === b.type ? a.path.localeCompare(b.path, undefined, { sensitivity: "base" }) : a.type === "dir" ? -1 : 1));
}

function hasChildren(folder) {
  return state.entries.some((e) => parentOf(e.path) === folder);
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

// Compares the version the board runs with the latest release.
async function showUpdateStatus(boardVersion) {
  const line = $("update-line");
  if (!boardVersion) {
    line.textContent = "Connect your board to check for updates.";
    return;
  }
  try {
    const { manifest } = await latestRelease();
    line.textContent = compareVersions(boardVersion, manifest.version) < 0 ? `New version ${manifest.version} available` : "Currently up to date";
  } catch (error) {
    line.textContent = "Could not check for updates.";
  }
}

// ---- connecting -------------------------------------------------------------------------------------------------------------------

function connectionLost(text) {
  state.link = null;
  state.board = null;
  state.entries = [];
  state.roms = [];
  state.folder = "/";
  state.busy = false;
  showConnection(text);
  showUpdateStatus(null);
  tell("disconnected");
  render();
}

// showGames: the games list opens with the connection (Connect board in step 2); from the border window it stays folded.
// What the bar says while a connection is made, by the section it was made from (the owner, 26 November).
const CONNECT_LABELS = { games: "Reading your games", borders: "Reading your borders", dialog: "Connecting to your Tama", multi: "Connecting to your Tama", dlc: "Checking your game" };

async function connect(showGames = true, where = "games") {
  const connecting = CONNECT_LABELS[where] || "Connecting to your Tama";
  state.showGames = showGames;
  connectSpan = where === "multi" && afterConnect ? 0.45 : 1;   // the rest of the bar: copying the game
  state.connectPlace = where;   // (the multiplayer tab lets go again when the Tama plays a game it cannot link)
  if (params.has("fake")) {   // a board that is a list in memory, to try the page without hardware
    const { FakeBoard } = await import("./fake-board.js");
    await work(connecting, async () => {   // (as a real connection: the board is set inside the job, a moment for the bar)
      await new Promise((r) => setTimeout(r, 600));
      state.board = new FakeBoard();
      state.link = state.board;
      showConnection("Connected: a pretend board (no hardware).");
      showUpdateStatus(state.board.version);
      tell("connected", { link: state.link, board: state.board, where: state.connectPlace });
      await refresh();
      if (where === "multi" && afterConnect) await afterConnect(state.pendingListing, state.board);
    }, where);
    connectSpan = 1;
    return;
  }
  if (!("serial" in navigator)) {
    showConnection("This browser cannot talk to the board. Use Chrome or Edge on a computer.");
    return;
  }
  await work("Pick the port your ESP is on", async () => {
    showConnection("Connecting...");
    let port;
    try {
      port = await pickPort();
      progressStep(connecting, 0, 0.05 * connectSpan);
    } catch (error) {
      if (error && error.name === "NotFoundError") { say(""); showConnection("No board chosen."); return false; }   // the chooser was closed
      throw error;
    }
    try {
      await openOn(port);
    } catch (error) {
      if (!error.refusedWithoutReset) throw error;
      const go = confirm("The browser could not open the board without restarting it. That usually means another tab or program has the board open: close it and try again.\n\nOr go on: the board restarts and reloads its game, which takes a few seconds.");
      if (!go) { say(""); showConnection("Not connected: the board was left alone."); return false; }
      await openOn(port, { plain: true });
    }
    if (where === "multi" && afterConnect) await afterConnect(state.pendingListing, state.board);   // inside the same bar
  }, where, true);
  connectSpan = 1;
}

export function pickPort() {
  return navigator.serial.requestPort({ filters: [{ usbVendorId: 0x303a }] });   // Espressif: the board's own USB port
}

// Opens the port and talks to the board. plain: the way that restarts the board; otherwise the gentle way, which leaves its game alone.
export async function openOn(port, { plain = false, seconds = 30 } = {}) {
  const link = new SerialLink(port, noticeBoardLine);
  link.onClosed = () => { if (state.link === link) connectionLost("The board was unplugged."); };
  await link.open({ plain });
  stepBar(0.05, 0.15);
  const board = new Board(link);
  if (!(await board.handshake(seconds))) {
    await link.close();
    throw new Error("Connected, but the board did not answer.");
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

// The Tama restarts when its game is switched (or its menu restarts it), and the port can stay open through that: the page kept the old game
// list (the owner, 26 November). Its boot line is noticed among the lines nobody asked for; once the game has loaded it is read again.
let restartTimer = null;
function noticeBoardLine(line) {
  if (!/\[tama\] Tama-emu32 \S+ boot/.test(line) || !state.board) return;
  clearTimeout(restartTimer);
  restartTimer = setTimeout(readAgainAfterRestart, 6000);   // (a game takes a few seconds to load before the Tama answers)
}
async function readAgainAfterRestart() {
  if (!state.board) return;
  if (locked()) { restartTimer = setTimeout(readAgainAfterRestart, 2000); return; }
  const where = state.connectPlace || "games";
  connectSpan = where === "multi" && afterConnect ? 0.45 : 1;
  await work(CONNECT_LABELS[where] || "Connecting to your Tama", async () => {
    if (!(await state.board.handshake(30))) throw new Error("The Tama restarted and did not answer. Press Disconnect, then connect again.");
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

async function uploadFiles(fileList) {
  const files = [...fileList].filter((f) => state.showAll || /\.bin$/i.test(f.name));
  if (!files.length) {
    if (fileList.length) say("Only .bin ROM files can be added here. Tick \"Show all files on the card\" to add other files.", "error");
    return;
  }
  if (!state.board) return;
  await work("Uploading...", async () => {
    const folder = state.showAll ? state.folder : "/roms";   // a ROM goes in /roms: the board finds it there and sorts it by what it is
    for (let i = 0; i < files.length; i++) {
      const file = files[i];
      const path = join(folder, file.name);
      if (state.entries.some((e) => e.path.toLowerCase() === path.toLowerCase()) && !confirm(`${path} is already on the card. Replace it?`)) continue;
      const bytes = new Uint8Array(await file.arrayBuffer());
      const label = files.length > 1 ? ` (${i + 1} of ${files.length})` : "";
      await state.board.upload(path, bytes, (done, total) => { say(`Uploading ${file.name}${label}: ${Math.round((done / total) * 100)}%`); setProgress(`Uploading ${file.name}${label}`, (i + done / total) / files.length * 0.9); });
    }
    await refresh();
    say("Uploaded.");
  });
}

async function download(path) {
  await work("Downloading...", async () => {
    const data = await state.board.download(path, (done, total) => { say(`Downloading ${baseName(path)}: ${Math.round((done / total) * 100)}%`); setProgress(`Downloading ${baseName(path)}`, done / total * 0.95); });
    saveBlob(baseName(path), data);
    say(`Downloaded ${baseName(path)}.`);
  });
}

async function rename(path) {
  const answer = prompt("New name, or a whole new path (starting with /) to move it:", baseName(path));
  if (!answer || answer === baseName(path)) return;
  const target = answer.startsWith("/") ? answer : join(parentOf(path), answer);
  await work("Moving...", async () => {
    await state.board.move(path, target);
    await refresh();
    say(`${path} is now ${target}.`);
  });
}

// A game: its file and the saves that go with it are renamed together.
async function renameGame(rom) {
  const old = baseName(withoutBin(rom.path));
  const answer = prompt("New name for this game (no .bin):", old);
  const name = answer && answer.trim().replace(/\.bin$/i, "");
  if (!name || name === old) return;
  if (/[\/\\]/.test(name)) { say("A name cannot have a / in it.", "error"); return; }
  const target = join(parentOf(rom.path), name + ".bin");
  const companions = companionsOf(rom.path).filter((file) => !file.startsWith("/previews/"));   // the board makes a new picture for the new name
  await work("Renaming...", async () => {
    await state.board.move(rom.path, target);
    for (const file of companions) {
      const ending = file.slice(withoutBin(rom.path).length);
      await state.board.move(file, join(parentOf(file), name + ending));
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

async function remove(entry) {
  const what = entry.type === "dir" ? `the empty folder ${entry.path}` : `${entry.path} (${megabytes(entry.size)})`;
  if (!confirm(`Delete ${what}?\n\nThis cannot be undone.`)) return;
  await work("Removing", async () => {
    await state.board.remove(entry.path);
    await refresh();
    say(`Deleted ${entry.path}.`);
  });
}

async function newFolder() {
  const name = prompt("Name of the new folder:");
  if (!name) return;
  await work("Making the folder...", async () => {
    await state.board.makeFolder(name.startsWith("/") ? name : join(state.folder, name));
    await refresh();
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
  for (const text of columns) {
    const th = document.createElement("th");
    th.textContent = text;
    tr.append(th);
  }
}

function emptyRow(body, columns, text) {
  const td = body.insertRow().insertCell();
  td.colSpan = columns;
  td.textContent = text;
}

function drawGames(body) {
  headings(["Game", "", "Size", ""]);
  if (!state.roms.length) emptyRow(body, 4, "No ROMs yet.");
  for (const rom of state.roms) {
    const tr = body.insertRow();
    const playing = isPlaying(rom);
    const name = tr.insertCell();
    name.className = "name";
    name.title = rom.path;   // the whole name, where the row cuts it short
    name.textContent = baseName(withoutBin(rom.path));
    if (parentOf(rom.path) !== "/") {
      const where = document.createElement("span");
      where.className = "note";
      where.textContent = "  " + parentOf(rom.path);
      name.append(where);
    }
    const kind = tr.insertCell();
    kind.className = "kind";
    kind.textContent = rom.game + (playing ? " (playing)" : "");
    const size = tr.insertCell();
    size.className = "size";
    size.textContent = megabytes(rom.size);
    const actions = tr.insertCell();
    actions.className = "actions";
    actions.append(button("Download", () => download(rom.path), locked()), " ");
    const rename = button("Rename", () => renameGame(rom), locked() || playing || !!rom.app);
    const del = button("Delete", () => removeGame(rom), locked() || playing);
    if (playing) rename.title = del.title = "The board is playing this game";
    else if (rom.app) rename.title = `The ${rom.device === "smart" ? "Smart" : "Pix"} app looks for this exact name`;
    actions.append(rename, " ", del);
  }
}

function drawFiles(body) {
  headings(["Name", "Size", ""]);
  const rows = childrenOf(state.folder);
  if (!rows.length) emptyRow(body, 3, "Nothing here.");
  for (const entry of rows) {
    const tr = body.insertRow();
    const name = tr.insertCell();
    name.className = "name";
    name.title = entry.path;
    if (entry.type === "dir") {
      const open = button(baseName(entry.path) + "/", () => { state.folder = entry.path; render(); }, locked());
      open.className = "link";
      name.append(open);
    } else {
      name.textContent = baseName(entry.path);
    }
    const size = tr.insertCell();
    size.className = "size";
    size.textContent = entry.type === "dir" ? "" : megabytes(entry.size);
    const actions = tr.insertCell();
    actions.className = "actions";
    if (entry.type === "file") actions.append(button("Download", () => download(entry.path), locked()), " ");
    actions.append(button("Rename / move", () => rename(entry.path), locked()), " ");
    actions.append(button("Delete", () => remove(entry), locked() || (entry.type === "dir" && hasChildren(entry.path))));
  }
}

function render() {
  const connected = !!state.board;
  each(".connect-button", (b) => { b.hidden = connected; b.disabled = locked(); });
  each(".disconnect-button", (b) => { b.hidden = !connected; b.disabled = state.busy; });
  $("install-button").disabled = locked();
  if (state.busy) {   // working: the list stays as it was until the bar is full (work draws it then)
    for (const id of ["upload-button", "new-folder-button", "refresh-button", "show-all"]) $(id).disabled = true;
    document.querySelectorAll("#file-rows button").forEach((b) => { b.disabled = true; });
    return;
  }
  $("files").hidden = !connected || !state.showGames;
  $("roms-hint").hidden = connected;
  $("games-folded").hidden = !connected || state.showGames;
  if (connected && !state.showGames)
    $("games-count").textContent = `Connected. ${state.roms.length} game${state.roms.length === 1 ? "" : "s"} on the card.`;
  if (!connected) return;

  $("show-all").checked = state.showAll;
  $("show-all").disabled = locked();
  $("new-folder-button").hidden = !state.showAll;
  $("upload-button").textContent = state.showAll ? "Upload files" : "Upload ROM";
  $("upload-input").accept = state.showAll ? "" : ".bin";
  for (const id of ["upload-button", "new-folder-button", "refresh-button"]) $(id).disabled = locked();

  // where we are in the file browser: Card / roms / Meets, each part a link
  const trail = $("path");
  trail.hidden = !state.showAll;
  trail.replaceChildren();
  if (state.showAll) {
    let at = "/";
    const root = button("Card", () => { state.folder = "/"; render(); }, locked());
    root.className = "link";
    trail.append(root);
    for (const part of state.folder.split("/").filter(Boolean)) {
      at = join(at, part);
      const target = at;
      trail.append(" / ");
      const b = button(part, () => { state.folder = target; render(); }, locked());
      b.className = "link";
      trail.append(b);
    }
  }

  const body = $("file-rows");
  body.replaceChildren();
  if (state.showAll) drawFiles(body); else drawGames(body);
}

// ---- wiring -------------------------------------------------------------------------------------------------------------------------

each(".connect-button", (b) => b.addEventListener("click", () => connect(true, b.closest("#panel-multiplayer") ? "multi" : b.closest("#panel-dlc") ? "dlc" : "games")));
$("show-games").addEventListener("click", () => { state.showGames = true; render(); });
each(".disconnect-button", (b) => b.addEventListener("click", disconnect));
$("refresh-button").addEventListener("click", () => work("Reading your games", refresh));
$("new-folder-button").addEventListener("click", newFolder);
$("show-all").addEventListener("change", (event) => { state.showAll = event.target.checked; state.folder = "/"; render(); });
$("upload-button").addEventListener("click", () => $("upload-input").click());
$("upload-input").addEventListener("change", (event) => { uploadFiles(event.target.files); event.target.value = ""; });
const drop = $("files");
drop.addEventListener("dragover", (event) => { event.preventDefault(); });
drop.addEventListener("drop", (event) => { event.preventDefault(); uploadFiles(event.dataTransfer.files); });
render();
