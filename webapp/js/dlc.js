// "Load DLC": connects to the Tama, sees which game it is playing, and puts that game's downloads on the card where its download menu looks
// (firmware dlc.cpp / dlc_menu.cpp). The sorting is tools/dlc_card.py's, done here in the browser: each download's record says what it is
// (a meal, a snack, a game ...) and goes into that category's folder, and the card's names.txt gets its name. Tama-Go figures (.bin) go to
// /figures. A file already on the card with the same size is not sent again.
import { page, cardEntries, refreshCard, runJob, setProgress } from "./files.js";
import { crc32 } from "./checksums.js";

const $ = (id) => document.getElementById(id);
const state = { listing: null, game: null, plan: null };

// ---- which game, and where its downloads go -------------------------------------------------------------------------------------------
// By the board's profile of the running ROM (the "[device]" of its game list), as the firmware picks the folder (game.cpp gameIsIdl ...).
const GAMES = {
  ps: { name: "P's", folder: "/dlc", ext: ".jpg" },
  idl: { name: "iD L", folder: "/dlc_idl", ext: ".jpg" },
  id: { name: "iD", folder: "/dlc_id", ext: ".jpg" },
  "4u": { name: "4U", folder: "/dlc_4u", ext: ".bin" },
  figures: { name: "Tama-Go", folder: "/figures", ext: ".bin" },
};
function gameOf(device) {
  if (!device) return null;
  if (device === "ps") return "ps";
  if (device.startsWith("idl")) return "idl";
  if (device === "id" || device === "id-melody") return "id";
  if (device.startsWith("4u")) return "4u";
  if (device === "tamago") return "figures";
  return null;
}

// ---- reading a download (tools/dlc_card.py) -----------------------------------------------------------------------------------------
const CATEGORY = { "81,02": "Meals", "81,0d": "Snacks", "81,33": "Clothing", "81,34": "Accessories", "81,35": "Accessories", "81,2a": "Items",
  "81,1f": "Wallpapers", "94,47": "Destinations" };
const IDL_CATEGORY = { "81,02,1": "Meals", "81,0c,2": "Snacks", "81,0d,2": "Snacks", "81,1f,0": "Wallpapers", "81,29,0": "Seeds", "81,29,2": "Daily Items",
  "81,2a,1": "Items", "81,33,0": "Clothing", "81,34,0": "Accessories", "81,35,0": "Accessories", "94,47,2": "Destinations", "94,5b,1": "Games",
  "81,51,1": "Letters" };
const ID_CATEGORY = { "01,01,1": "Meals", "01,01,3": "Snacks", "01,04,1": "Toys", "01,06,0": "Letters", "01,07,0": "Interior", "01,02,0": "Accessories",
  "02,03,1": "Outfits", "02,03,2": "Backdrops" };
const FOURU_CATEGORY = { "81,01,1": "Meals", "81,02,1": "Meals", "81,01,2": "Snacks", "81,0d,2": "Snacks", "81,1f,0": "Interior", "81,33,0": "Clothes",
  "81,34,0": "Accessories", "81,35,0": "Accessories", "94,5b,1": "Game Center", "94,5b,2": "Door Icon", "94,47,2": "Door Icon", "94,48,3": "Characters" };
const FOURU_RECORD_NAME = { "ローラっちコーデ": "Rolatchi Coordinate", "ティータイム": "Tea Time", "ハロウィンナイト": "Halloween Night",
  "ポップコーン": "Popcorn", "はいチーズ★": "Say Cheese", "ゆめのマイホーム": "Dream My Home" };
const SKIP_FOLDERS = new Set(["vdp_pack"]);   // a second copy of packs that are in the folder anyway

const hex = (n) => n.toString(16).padStart(2, "0");
const key2 = (a, b) => `${hex(a)},${hex(b)}`;
const key3 = (a, b, c) => `${hex(a)},${hex(b)},${c}`;

function checksumOk(b, length) {
  if (length < 3) return false;
  let sum = 0;
  for (let i = 0; i < length - 2; i++) sum += b[i];
  return (sum & 0xffff) === ((b[length - 2] << 8) | b[length - 1]);
}
function find(data, needle, from = 0) {
  outer: for (let i = from; i <= data.length - needle.length; i++) {
    for (let k = 0; k < needle.length; k++) if (data[i + k] !== needle[k]) continue outer;
    return i;
  }
  return -1;
}
const TAMAGO = [0x54, 0x41, 0x4d, 0x41, 0x47, 0x4f];
// The record inside a download, or null.
function extract(data) {
  let blob;
  if (find(data.subarray(0, 6), TAMAGO) === 0) blob = data;
  else {
    const eoi = find(data, [0xff, 0xd9]);
    const at = find(data, TAMAGO, eoi >= 0 ? eoi + 2 : 0);
    if (at < 0) return null;
    blob = data.subarray(at);
  }
  let declared = 0;
  if (blob.length >= 0x4c) {
    const n = ((blob[0x48] << 24) | (blob[0x49] << 16) | (blob[0x4a] << 8) | blob[0x4b]) >>> 0;
    if (n >= 0x60 && n <= blob.length) declared = n;
  }
  if (declared && checksumOk(blob, declared)) return blob.subarray(0, declared);
  for (let slack = 0; slack <= 16; slack++) {
    const c = blob.length - slack;
    if (c >= 0x60 && c >= declared && checksumOk(blob, c)) return blob.subarray(0, c);
  }
  return null;
}
function recordId(r) {
  let s = "";
  for (let i = 0x34; i < 0x48 && r[i]; i++) s += String.fromCharCode(r[i]);
  return s;
}
function fouruItemNumber(r) {
  const m = recordId(r).match(/\d{2,}/);
  return m && Number(m[0]) <= 0xffff ? Number(m[0]) : null;
}
function fouruLabel(r, fileStem) {
  const rid = recordId(r);
  let own = new TextDecoder("utf-16be").decode(r.subarray(0x06, 0x34)).split("\0")[0].trim();
  own = own.replace(/^DL_T4UA_/, "").replace(/\.jpg$/i, "");
  if (FOURU_RECORD_NAME[own]) return FOURU_RECORD_NAME[own];
  return rid && /^[ -~]+$/.test(rid) ? rid : fileStem;
}
// "Meals", "Games" ... , "pierce" for a part of a VDP pierce, or null when the game has no known store for it.
function kindOf(r, game) {
  const typ = r[0x4e], cat = r[0x50], flag = r[0x51];
  if (game === "idl") return IDL_CATEGORY[key3(typ, cat, flag)] || null;
  if (game === "id") {
    if (typ === 0x14 && r[0x4f] === 0x02 && flag === 0x00) return r.length <= 0x64 ? null : r[0x64] === 0x37 ? "Games" : "Destinations";
    return ID_CATEGORY[key3(typ, r[0x4f], flag)] || null;
  }
  if (game === "4u") {
    const number = fouruItemNumber(r);
    const within = number === null ? -1 : number % 1000;
    if (typ === 0x81 && cat === 0x2a && flag === 1) {
      if (number === null) return null;
      return within >= 601 && within <= 749 ? "Coupon" : within >= 801 && within <= 949 ? "Decorations" : "TamaDepa";
    }
    if (typ === 0x81 && cat === 0x29 && flag === 0) return within >= 301 && within <= 449 ? "Bingo" : within >= 601 && within <= 749 ? "Gashapon" : null;
    return FOURU_CATEGORY[key3(typ, cat, flag)] || null;
  }
  if (typ === 0x94 && cat === 0x5b) return flag === 1 ? "Games" : "pierce";
  if (typ === 0x81 && cat === 0x29) return recordId(r).startsWith("idn_rec") ? null : "pierce";
  return CATEGORY[key2(typ, cat)] || null;
}
const safe = (name) => name.replace(/[<>:"/\\|?*]/g, "").replace(/^[ .]+|[ .]+$/g, "");
function packName(folder) {   // 'aikatsu-dream-academy-vdp-plus' -> 'Aikatsu Dream Academy'
  let name = folder.replace(/\(\d+\)$/, "").replace(/[- ]?vdp\+?(-plus)?(-r\d+|-v\d+)?\s*$/i, "");
  if (name === name.toLowerCase()) name = name.replace(/-/g, " ").replace(/\b\w/g, (c) => c.toUpperCase());
  return safe(name) || safe(folder);
}
const sameRecord = (a, b) => a.length === b.length && a.every((v, i) => v === b[i]);

// [{file, card}], the names file's lines, and what was left out.
async function plan(files, game) {
  const g = GAMES[game];
  const out = [], names = [], seen = new Map(), taken = new Set();
  const leftOut = { "no known store": 0, damaged: 0, duplicate: 0 };
  const rel = (f) => f.webkitRelativePath || f.name;
  const sorted = [...files].sort((a, b) => rel(a).localeCompare(rel(b)));
  for (let i = 0; i < sorted.length; i++) {
    const file = sorted[i];
    const parts = rel(file).split("/");
    const entry = parts[parts.length - 1];
    if (!entry.toLowerCase().endsWith(g.ext) || entry.startsWith("_")) continue;
    if (parts.slice(0, -1).some((p) => SKIP_FOLDERS.has(p))) continue;
    if (i % 25 === 0) setProgress("Sorting your downloads", 0.05 + 0.25 * (i / sorted.length), 0.3);
    if (game === "figures") {   // a figure is copied as it is
      out.push({ file, card: `${g.folder}/${safe(entry)}` });
      continue;
    }
    const top = parts.length > 2 ? parts[1] : "";   // the folder inside the chosen one (a VDP pack)
    const record = extract(new Uint8Array(await file.arrayBuffer()));
    if (!record) { leftOut.damaged++; continue; }
    // The VDP+ pierce parts (id "DecoPierceLoader...") are the P's alone: their record types read as Seeds on the iD L (27 November).
    if (game !== "ps" && recordId(record).startsWith("DecoPierce")) { leftOut["for the P's"] = (leftOut["for the P's"] || 0) + 1; continue; }
    const kind = kindOf(record, game);
    if (!kind) { leftOut["no known store"]++; continue; }
    const crc = crc32(record) >>> 0;
    if ((seen.get(crc) || []).some((r) => sameRecord(r, record))) { leftOut.duplicate++; continue; }
    seen.set(crc, (seen.get(crc) || []).concat([record]));
    let stem = safe(entry.slice(0, -4));
    if (game === "4u") stem = safe(fouruLabel(record, stem));
    let card, label;
    if (kind === "pierce") {
      const pack = top ? packName(top) : stem;
      card = `${g.folder}/VDP Pierces/${pack}/${safe(entry)}`;
      const part = stem.match(/(\d-\d)$/);
      label = part ? `${pack} ${part[1]}` : pack;
    } else {
      label = stem;
      for (let n = 2; taken.has(`${kind}\n${label.toLowerCase()}`); n++) label = `${stem} ${n}`;   // two items with one name
      taken.add(`${kind}\n${label.toLowerCase()}`);
      card = `${g.folder}/${kind}/${label}${entry.slice(-4).toLowerCase()}`;
    }
    out.push({ file, card, kind });
    names.push(`${crc.toString(16).padStart(8, "0")}\t${label}`);
  }
  return { files: out, names, leftOut };
}

// ---- the page -------------------------------------------------------------------------------------------------------------------------
function say(text, kind = "") {
  const box = $("dlc-message");
  box.textContent = text;
  box.className = kind;
}

function show() {
  const connected = !!page.board;
  const game = state.game;
  $("dlc-section").hidden = !connected || !state.listing;
  if (!connected) { $("dlc-hint").hidden = false; return; }
  $("dlc-hint").hidden = true;
  const playing = state.listing && (state.listing.nowPlaying || "");
  if (!game) {
    $("dlc-game").textContent = playing ? `Your Tama is playing ${playing}, which has no downloads.` : "Your Tama is not playing a game.";
    $("dlc-pick").hidden = true;
    $("dlc-plan").hidden = true;
    return;
  }
  $("dlc-game").textContent = game === "figures" ? `Your Tama is playing the Tama-Go. Choose your figures (.bin files).`
    : `Your Tama is playing ${playing} (${GAMES[game].name}). Choose a folder of ${GAMES[game].name} downloads, or some files.`;
  $("dlc-pick").hidden = false;
}

function showPlan() {
  const p = state.plan;
  if (!p) { $("dlc-plan").hidden = true; return; }
  const counts = {};
  for (const f of p.files) {
    const where = f.card.split("/")[2] || "";
    counts[where] = (counts[where] || 0) + 1;
  }
  const rows = Object.keys(counts).sort().map((k) => `<tr><td>${k.replace(/\.bin$/i, "")}</td><td>${counts[k]}</td></tr>`).join("");
  $("dlc-counts").innerHTML = state.game === "figures" ? `<tr><td>Figures</td><td>${p.files.length}</td></tr>` : rows;
  const skipped = Object.entries(p.leftOut).filter(([, n]) => n).map(([why, n]) => `${n} ${why}`).join(", ");
  $("dlc-left-out").textContent = skipped ? `Left out: ${skipped}.` : "";
  $("dlc-put").disabled = !p.files.length;
  $("dlc-plan").hidden = false;
}

// The page runs one job at a time and drops a new one while another runs: what was chosen meanwhile (the connection still reading the card)
// waits its turn instead of being lost.
async function whenFree() {
  for (let i = 0; i < 600 && (page.busy || page.linking); i++) await new Promise((resolve) => setTimeout(resolve, 100));
}

async function choose(fileList) {
  if (!fileList || !fileList.length) return;
  const files = [...fileList];
  await whenFree();
  if (!state.game) return;
  state.plan = null;
  showPlan();
  await runJob("Sorting your downloads", async () => {
    state.plan = await plan(files, state.game);
    say(state.plan.files.length ? "" : `No ${GAMES[state.game].name} downloads found in what you chose.`, state.plan.files.length ? "" : "error");
  }, "dlc");
  showPlan();
}

async function putOnTama() {
  await whenFree();
  const p = state.plan, game = state.game;
  if (!p || !page.board) return;
  await runJob("Uploading", async () => {
    const board = page.board;
    const onCard = new Map(cardEntries().filter((e) => e.type === "file").map((e) => [e.path.toLowerCase(), e.size]));
    // A figure is found by the board wherever it is (the card's top folder, /figures, /roms/figures): one of the same name and size anywhere
    // is already there, and a second copy would only show twice in Load figure.
    const baseOf = (path) => path.slice(path.lastIndexOf("/") + 1).toLowerCase();
    const figuresOnCard = new Set(game === "figures" ? [...onCard].map(([path, size]) => `${baseOf(path)}\n${size}`) : []);
    const todo = p.files.filter((f) => onCard.get(f.card.toLowerCase()) !== f.file.size && !figuresOnCard.has(`${baseOf(f.card)}\n${f.file.size}`));
    for (let i = 0; i < todo.length; i++) {
      const { file, card } = todo[i];
      setProgress(`Uploading ${i + 1} of ${todo.length}`, 0.02 + 0.9 * (i / Math.max(1, todo.length)), 0.02 + 0.9 * ((i + 1) / todo.length));
      await board.upload(card, new Uint8Array(await file.arrayBuffer()));
    }
    if (game !== "figures" && p.names.length) {   // the card's names.txt: this game's names, the new ones added to the ones already there
      setProgress("Saving the names", 0.93, 0.98);
      const path = `${GAMES[game].folder}/names.txt`;
      let lines = [];
      if (onCard.has(path.toLowerCase())) lines = new TextDecoder().decode(await board.download(path)).split("\n").filter((l) => l.trim());
      const byCrc = new Map(lines.map((l) => [l.split("\t")[0], l]));
      for (const l of p.names) byCrc.set(l.split("\t")[0], l);
      await board.upload(path, new TextEncoder().encode([...byCrc.values()].join("\n") + "\n"));
    }
    setProgress("Reading the card", 0.98, 0.99);
    await refreshCard();   // what is on the card now: a second press skips what this one put there
    const sent = todo.length, already = p.files.length - todo.length;
    say(`Done: ${sent} put on your Tama${already ? `, ${already} were already there` : ""}. On the Tama they are in the menu under ${game === "figures" ? "Load figure" : "Downloads"}.`);
  }, "dlc");
}

window.addEventListener("tamacube:listing", (event) => {
  state.listing = event.detail;
  const path = (state.listing && state.listing.nowPlayingPath || "").toLowerCase();
  const file = path && state.listing.files.find((f) => f.path.toLowerCase() === path);
  const game = gameOf(file && file.device);
  if (game !== state.game) { state.plan = null; showPlan(); }
  state.game = game;
  show();
});
window.addEventListener("tamacube:disconnected", () => { state.listing = null; state.game = null; state.plan = null; showPlan(); show(); say(""); });

$("dlc-folder-button").addEventListener("click", () => $("dlc-folder").click());
$("dlc-files-button").addEventListener("click", () => $("dlc-files").click());
$("dlc-folder").addEventListener("change", (e) => { choose(e.target.files); e.target.value = ""; });
$("dlc-files").addEventListener("change", (e) => { choose(e.target.files); e.target.value = ""; });
$("dlc-put").addEventListener("click", putOnTama);
show();
