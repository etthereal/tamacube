// "Your ROMs": connects to the board over USB (Web Serial) and shows the games on its card. "Show all files on the card" switches to the whole
// card as a file browser. The board's side is serial J, l, m, E, F and f (docs/SERIAL.md).
import { SerialLink } from "./serial-link.js";
import { Board, compareVersions } from "./board.js";
import { loadConfig, loadSource, fetchManifest } from "./updates.js";

const $ = (id) => document.getElementById(id);
const params = new URLSearchParams(location.search);
const state = { link: null, board: null, entries: [], roms: [], nowPath: "", nowName: "", folder: "/", showAll: false, busy: false, linking: false };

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

// The connect row (Connect, Disconnect, how it stands) is on both tabs: one connection, shown in both places.
const each = (selector, job) => document.querySelectorAll(selector).forEach(job);
export function showConnection(text) {
  each(".connection-status", (span) => { span.textContent = text; });
}

// ---- small helpers ----------------------------------------------------------------------------------------------------------------

function say(text, kind = "") {
  const box = $("file-message");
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
async function work(startText, job) {
  if (locked()) return;
  state.busy = true;
  render();
  say(startText);
  try {
    await job();
  } catch (error) {
    const text = error && error.message ? error.message : String(error);
    say(text, "error");
    if (!state.board) showConnection(text);
  } finally {
    state.busy = false;
    render();
  }
}

// ---- the card ---------------------------------------------------------------------------------------------------------------------

async function refresh() {
  let noCard = false;
  try {
    state.entries = await state.board.listAll();
  } catch (error) {
    if (!state.board.waitingForRom) throw error;
    state.entries = [];   // a board with no game yet: without a card it has nothing to list
    noCard = /no memory card/.test(error.message);
  }
  const listing = await state.board.list();
  tell("listing", listing);
  state.nowPath = listing.nowPlayingPath || "";
  state.nowName = listing.nowPlaying || "";
  state.roms = listing.files
    .filter((f) => f.game)   // only what the board recognised as a game: its reading of the file, not its name
    .map((f) => ({ path: f.path, game: f.game, size: f.size != null ? f.size : (state.entries.find((e) => e.path === f.path) || {}).size || 0 }))
    .sort((a, b) => baseName(a.path).localeCompare(baseName(b.path), undefined, { sensitivity: "base" }));
  if (state.folder !== "/" && !state.entries.some((e) => e.type === "dir" && e.path === state.folder)) state.folder = "/";
  const files = state.entries.filter((e) => e.type === "file");
  if (noCard) { say("A microSD card is required. Put one in, then press Refresh."); return; }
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

async function connect() {
  if (params.has("fake")) {   // a board that is a list in memory, to try the page without hardware
    const { FakeBoard } = await import("./fake-board.js");
    state.board = new FakeBoard();
    state.link = state.board;
    showConnection("Connected: a pretend board (no hardware).");
    showUpdateStatus(state.board.version);
    tell("connected", { link: state.link, board: state.board });
    await work("Reading the card...", refresh);
    return;
  }
  if (!("serial" in navigator)) {
    showConnection("This browser cannot talk to the board. Use Chrome or Edge on a computer.");
    return;
  }
  await work("Connecting...", async () => {
    showConnection("Connecting...");
    let port;
    try {
      port = await pickPort();
    } catch (error) {
      if (error && error.name === "NotFoundError") { say(""); showConnection("No board chosen."); return; }   // the chooser was closed
      throw error;
    }
    try {
      await openOn(port);
    } catch (error) {
      if (!error.refusedWithoutReset) throw error;
      const go = confirm("The browser could not open the board without restarting it. That usually means another tab or program has the board open: close it and try again.\n\nOr go on: the board restarts and reloads its game, which takes a few seconds.");
      if (!go) { say(""); showConnection("Not connected: the board was left alone."); return; }
      await openOn(port, { plain: true });
    }
  });
}

export function pickPort() {
  return navigator.serial.requestPort({ filters: [{ usbVendorId: 0x303a }] });   // Espressif: the board's own USB port
}

// Opens the port and talks to the board. plain: the way that restarts the board; otherwise the gentle way, which leaves its game alone.
export async function openOn(port, { plain = false, seconds = 30 } = {}) {
  const link = new SerialLink(port, () => {});
  link.onClosed = () => { if (state.link === link) connectionLost("The board was unplugged."); };
  await link.open({ plain });
  const board = new Board(link);
  if (!(await board.handshake(seconds))) {
    await link.close();
    throw new Error("Connected, but the board did not answer.");
  }
  state.link = link;
  state.board = board;
  showConnection(`Connected: Tamacube firmware ${board.version}.`);
  showUpdateStatus(board.version);
  tell("connected", { link, board });
  await refresh();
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
      await state.board.upload(path, bytes, (done, total) => say(`Uploading ${file.name}${label}: ${Math.round((done / total) * 100)}%`));
    }
    await refresh();
    say("Uploaded.");
  });
}

async function download(path) {
  await work("Downloading...", async () => {
    const data = await state.board.download(path, (done, total) => say(`Downloading ${baseName(path)}: ${Math.round((done / total) * 100)}%`));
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
  const extra = companions.length ? `\n\nAlso deleted with it: ${companions.map(baseName).join(", ")}.` : "";
  if (!confirm(`Delete ${baseName(rom.path)} (${rom.game}, ${megabytes(rom.size)})?\n\nThe game's save is inside this file, so it goes too.${extra}\n\nThis cannot be undone.`)) return;
  await work("Deleting...", async () => {
    await state.board.remove(rom.path);
    for (const file of companions) await state.board.remove(file);
    await refresh();
    say(`Deleted ${baseName(rom.path)}.`);
  });
}

async function remove(entry) {
  const what = entry.type === "dir" ? `the empty folder ${entry.path}` : `${entry.path} (${megabytes(entry.size)})`;
  if (!confirm(`Delete ${what}?\n\nThis cannot be undone.`)) return;
  await work("Deleting...", async () => {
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
    name.textContent = baseName(withoutBin(rom.path));
    if (parentOf(rom.path) !== "/") {
      const where = document.createElement("span");
      where.className = "note";
      where.textContent = "  " + parentOf(rom.path);
      name.append(where);
    }
    tr.insertCell().textContent = rom.game + (playing ? " (playing)" : "");
    tr.insertCell().textContent = megabytes(rom.size);
    const actions = tr.insertCell();
    actions.className = "actions";
    actions.append(button("Download", () => download(rom.path), locked()), " ");
    const rename = button("Rename", () => renameGame(rom), locked() || playing);
    const del = button("Delete", () => removeGame(rom), locked() || playing);
    if (playing) rename.title = del.title = "The board is playing this game";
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
    if (entry.type === "dir") {
      const open = button(baseName(entry.path) + "/", () => { state.folder = entry.path; render(); }, locked());
      open.className = "link";
      name.append(open);
    } else {
      name.textContent = baseName(entry.path);
    }
    tr.insertCell().textContent = entry.type === "dir" ? "" : megabytes(entry.size);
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
  $("files").hidden = !connected;
  $("roms-hint").hidden = connected;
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

each(".connect-button", (b) => b.addEventListener("click", connect));
each(".disconnect-button", (b) => b.addEventListener("click", disconnect));
$("refresh-button").addEventListener("click", () => work("Reading the card...", refresh));
$("new-folder-button").addEventListener("click", newFolder);
$("show-all").addEventListener("change", (event) => { state.showAll = event.target.checked; state.folder = "/"; render(); });
$("upload-button").addEventListener("click", () => $("upload-input").click());
$("upload-input").addEventListener("change", (event) => { uploadFiles(event.target.files); event.target.value = ""; });
const drop = $("files");
drop.addEventListener("dragover", (event) => { event.preventDefault(); });
drop.addEventListener("drop", (event) => { event.preventDefault(); uploadFiles(event.dataTransfer.files); });
render();
