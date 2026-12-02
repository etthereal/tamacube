// "Make a border": a picture becomes a border on the board's card (/borders/<name>.bdr), which the board lists in Settings > Border.
// The picture can be moved (drag) and resized (slider, or the mouse wheel) inside the 480 x 480 panel; what lies in the 48 px frame round
// the game's 384 x 384 square is the border. The file: "TBDR", width 480 and frame 48 (16-bit, little-endian), then the frame's strips in
// RGB565 (little-endian): top 480x48, bottom 480x48, left 48x384, right 48x384 (firmware/tama/src/app/bezel.h).
import { page, cardEntries, refreshCard, runJob, connectBoard, setProgress } from "./files.js";

const $ = (id) => document.getElementById(id);
const SIZE = 480, FRAME = 48, CORNER = 40;
const view = { image: null, scale: 1, x: 0, y: 0 };   // the picture's size factor and where its top left sits on the panel

const canvas = $("border-canvas");
const ctx = canvas.getContext("2d");

// The picture as the board would show it, with the game's square and the panel's corners drawn over it.
function draw(withGuides = true) {
  ctx.fillStyle = "#000";
  ctx.fillRect(0, 0, SIZE, SIZE);
  ctx.save();
  ctx.beginPath();
  ctx.roundRect(0, 0, SIZE, SIZE, CORNER);
  ctx.clip();
  if (view.image) {
    ctx.imageSmoothingQuality = "high";
    ctx.drawImage(view.image, view.x, view.y, view.image.width * view.scale, view.image.height * view.scale);
  }
  ctx.restore();
  if (!withGuides) return;
  ctx.fillStyle = "#222";
  ctx.fillRect(FRAME, FRAME, SIZE - 2 * FRAME, SIZE - 2 * FRAME);
  ctx.fillStyle = "#bbb";
  ctx.font = "20px system-ui, sans-serif";
  ctx.textAlign = "center";
  ctx.fillText("Game screen", SIZE / 2, SIZE / 2);
}

// Makes the picture just cover the whole panel, centred.
function fit() {
  if (!view.image) return;
  view.scale = Math.max(SIZE / view.image.width, SIZE / view.image.height);
  view.x = (SIZE - view.image.width * view.scale) / 2;
  view.y = (SIZE - view.image.height * view.scale) / 2;
  syncSlider();
  draw();
}

// The slider goes from "the picture's long side fills the panel" (left) to 4x that.
function fitScale() {
  return view.image ? Math.min(SIZE / view.image.width, SIZE / view.image.height) : 1;
}
function syncSlider() {
  $("border-zoom").value = String(Math.round(100 * view.scale / fitScale()));
}

// Zooms about a point of the panel (the middle, or where the mouse is), so that point stays where it is.
function zoomTo(scale, cx = SIZE / 2, cy = SIZE / 2) {
  if (!view.image) return;
  const min = fitScale(), max = fitScale() * 4;
  scale = Math.min(max, Math.max(min, scale));
  view.x = cx - (cx - view.x) * (scale / view.scale);
  view.y = cy - (cy - view.y) * (scale / view.scale);
  view.scale = scale;
  syncSlider();
  draw();
}

// Panel pixels under the pointer (the canvas is shown smaller on a phone).
function panelPoint(event) {
  const r = canvas.getBoundingClientRect();
  return [(event.clientX - r.left) * SIZE / r.width, (event.clientY - r.top) * SIZE / r.height];
}

let drag = null;
canvas.addEventListener("pointerdown", (event) => {
  if (!view.image) return;
  canvas.setPointerCapture(event.pointerId);
  const [px, py] = panelPoint(event);
  drag = { px, py, x: view.x, y: view.y };
});
canvas.addEventListener("pointermove", (event) => {
  if (!drag) return;
  const [px, py] = panelPoint(event);
  view.x = drag.x + px - drag.px;
  view.y = drag.y + py - drag.py;
  draw();
});
["pointerup", "pointercancel"].forEach((name) => canvas.addEventListener(name, () => { drag = null; }));
canvas.addEventListener("wheel", (event) => {
  if (!view.image) return;
  event.preventDefault();
  const [px, py] = panelPoint(event);
  zoomTo(view.scale * (event.deltaY < 0 ? 1.1 : 1 / 1.1), px, py);
}, { passive: false });
$("border-zoom").addEventListener("input", (event) => zoomTo(fitScale() * Number(event.target.value) / 100));
$("border-fit").addEventListener("click", fit);

$("border-picture").addEventListener("change", async (event) => {
  const file = event.target.files[0];
  event.target.value = "";
  if (!file) return;
  try {
    view.image = await createImageBitmap(file);
  } catch (error) {
    say("That file is not a picture this browser can open.", "error");
    return;
  }
  if (!$("border-name").value) $("border-name").value = cleanName(file.name.replace(/\.[^.]+$/, ""));
  fit();
  say("");
  render();
});

function listSay(text, kind = "") {
  $("border-list-status").textContent = text;
  $("border-list-status").className = kind;
}

function cleanName(text) {
  return text.replace(/[^A-Za-z0-9 _-]/g, "").trim().slice(0, 24);
}

function say(text, kind = "") {
  $("border-status").textContent = text;
  $("border-status").className = kind;
}

// The border file from what the panel shows now (without the guides).
function borderFile() {
  draw(false);
  const pixels = ctx.getImageData(0, 0, SIZE, SIZE).data;
  draw(true);
  const strips = [[0, 0, SIZE, FRAME], [0, SIZE - FRAME, SIZE, FRAME], [0, FRAME, FRAME, SIZE - 2 * FRAME], [SIZE - FRAME, FRAME, FRAME, SIZE - 2 * FRAME]];
  const count = strips.reduce((n, [, , w, h]) => n + w * h, 0);
  const out = new Uint8Array(8 + count * 2);
  out.set([0x54, 0x42, 0x44, 0x52, SIZE & 255, SIZE >> 8, FRAME, 0], 0);   // "TBDR", 480, 48
  let o = 8;
  for (const [x0, y0, w, h] of strips) {
    for (let y = y0; y < y0 + h; y++) {
      for (let x = x0; x < x0 + w; x++) {
        const i = (y * SIZE + x) * 4;
        const v = ((pixels[i] & 0xf8) << 8) | ((pixels[i + 1] & 0xfc) << 3) | (pixels[i + 2] >> 3);
        out[o++] = v & 255;
        out[o++] = v >> 8;
      }
    }
  }
  return out;
}

$("border-save").addEventListener("click", async () => {
  const name = cleanName($("border-name").value);
  if (!view.image) { say("Choose a picture first.", "error"); return; }
  if (!name) { say("Give the border a name (letters, numbers, spaces).", "error"); return; }
  if (!page.board) {   // not connected: the connect window first (it has to open straight from this click), then on
    say("Choose your Tama in the window that opens.");
    await connectBoard();
    if (!page.board) { say("Not connected, so nothing was put on the Tama.", "error"); return; }
  }
  if (page.busy || page.linking) { say("The board is busy with something else: try again in a moment.", "error"); return; }
  const path = `/borders/${name}.bdr`;
  if (cardEntries().some((e) => e.path.toLowerCase() === path.toLowerCase()) && !confirm(`There is already a border called ${name} on the card. Replace it?`)) return;
  const data = borderFile();
  let done = false, problem = "";
  await runJob("Uploading", async () => {
    try {   // (the job's own error line is under the games, behind this window: the reason is shown here)
      await page.board.upload(path, data, (sent, total) => setProgress("", sent / total * 0.9));   // (the bar under the buttons says how far)
      done = true;
      await refreshCard();
    } catch (error) {
      problem = error && error.message ? error.message : String(error);
      return false;   // (the bar stops: the message says why)
    }
  }, "dialog");
  if (done) {
    say(`${name} is on the Tama. On the Tama: Settings, Border.`);
    const url = thumbFromFile(data);   // its picture for Manage borders, so it need not be fetched back
    if (url) thumbPut(`${path}|${data.length}`, url);
  }
  else say(`It did not go onto the card. ${problem || "Is the board connected and its card in?"}`, "error");
  render();
});

$("border-open").addEventListener("click", () => { $("border-dialog").showModal(); draw(); });
$("border-close").addEventListener("click", () => $("border-dialog").close());

// ---- Manage borders: the window ------------------------------------------------------------------------------------------------------
async function openManager() {
  $("borders-dialog").showModal();
  listSay("");
  render();
  if (!page.board) {   // not connected: the connect window first (straight from this click), the list once the card has been read
    await connectBoard("borders");
    render();
  }
}
$("borders-manage").addEventListener("click", openManager);
$("borders-close").addEventListener("click", () => $("borders-dialog").close());
$("borders-make").addEventListener("click", () => { $("borders-dialog").close(); $("border-dialog").showModal(); draw(); });

// "Delete selected (n)": shown while any picture is selected.
function showSelected() {
  const button = $("borders-delete-selected");
  button.hidden = !page.board || !selected.size;
  button.textContent = `Delete selected (${selected.size})`;
}
$("borders-delete-selected").addEventListener("click", () => {
  const picked = currentBorders().filter((e) => selected.has(e.path));
  if (!picked.length) return;
  const names = picked.map((e) => e.path.slice("/borders/".length, -4));
  if (!confirm(`Delete ${picked.length === 1 ? `the border ${names[0]}` : `these ${picked.length} borders: ${names.join(", ")}`}?

This cannot be undone.`)) return;
  borderJob("Deleting", async () => {
    for (let i = 0; i < picked.length; i++) {
      setProgress(`${i + 1} of ${picked.length}`, i / picked.length);
      await page.board.remove(picked[i].path);
      await thumbDrop(thumbKey(picked[i]));
      selected.delete(picked[i].path);
    }
  }, `Deleted ${picked.length === 1 ? names[0] : `${picked.length} borders`}.`);
});

// Every border on the Tama at once (the owner, 2 December: "KILL THE DUMB ASS BORDERS"), after one question.
$("borders-kill").addEventListener("click", () => {
  const borders = currentBorders();
  if (!borders.length) return;
  if (!confirm(`Delete all ${borders.length} border${borders.length === 1 ? "" : "s"} on your Tama?

This cannot be undone.`)) return;
  borderJob("Deleting", async () => {
    for (let i = 0; i < borders.length; i++) {
      setProgress(`${i + 1} of ${borders.length}`, i / borders.length);
      await page.board.remove(borders[i].path);
      await thumbDrop(thumbKey(borders[i]));
    }
  }, `Deleted all ${borders.length} border${borders.length === 1 ? "" : "s"}.`);
});

async function borderJob(label, job, done) {
  if (!page.board) return;
  if (page.busy || page.linking) { listSay("The Tama is busy with something else: try again in a moment.", "error"); return; }
  let problem = "";
  await runJob(label, async () => {
    try { await job(); await refreshCard(); } catch (error) { problem = error.message || String(error); return false; }
  }, "borders");
  if (problem) listSay(problem, "error");
  else listSay(done);
  render();
}

// ---- Manage borders: a grid of the borders on the Tama (the owner, 2 December): each one's picture, its name (press it to rename it on
// the Tama) and a red X to delete it. Ten across (the owner, 2 December: 10 x 10), as many rows as it takes.
// The pictures come from the border files themselves (/borders/<name>.bdr, 166 KB each), fetched one at a time in the background while
// the window is open, and kept in this browser (IndexedDB "tamacube-borders", by path and size) so the next opening shows them at once.
const THUMB = 160;   // the kept picture's size in pixels (the grid shows it smaller)
const thumbs = new Map();   // "<path>|<size>" -> a data: URL of the picture
const noPicture = new Set();   // ones that could not be read this time (shown as "No picture")
const thumbKey = (entry) => `${entry.path}|${entry.size}`;
const selected = new Set();   // paths of the borders picked by pressing their pictures, for Delete selected

let thumbStore = null;
function thumbDb() {
  if (!thumbStore) {
    thumbStore = new Promise((resolve) => {
      try {
        const request = indexedDB.open("tamacube-borders", 1);
        request.onupgradeneeded = () => request.result.createObjectStore("thumbs");
        request.onsuccess = () => resolve(request.result);
        request.onerror = () => resolve(null);
      } catch { resolve(null); }
    });
  }
  return thumbStore;
}
async function thumbDo(mode, fn) {
  const db = await thumbDb();
  if (!db) return undefined;
  return new Promise((resolve) => {
    try {
      const request = fn(db.transaction("thumbs", mode).objectStore("thumbs"));
      request.onsuccess = () => resolve(request.result);
      request.onerror = () => resolve(undefined);
    } catch { resolve(undefined); }
  });
}
const thumbGet = (key) => thumbDo("readonly", (s) => s.get(key));
const thumbPut = (key, url) => { thumbs.set(key, url); return thumbDo("readwrite", (s) => s.put(url, key)); };
const thumbDrop = (key) => { thumbs.delete(key); return thumbDo("readwrite", (s) => s.delete(key)); };

// A border file as a small picture: its frame on the panel's shape, the game's square left dark (null when it is not a border file).
function thumbFromFile(data) {
  if (!data || data.length < 8 || data[0] !== 0x54 || data[1] !== 0x42 || data[2] !== 0x44 || data[3] !== 0x52) return null;   // "TBDR"
  const width = data[4] | (data[5] << 8), frame = data[6] | (data[7] << 8);
  if (width !== SIZE || frame !== FRAME || data.length < 8 + 2 * (2 * SIZE * FRAME + 2 * FRAME * (SIZE - 2 * FRAME))) return null;
  const full = new ImageData(SIZE, SIZE);
  const strips = [[0, 0, SIZE, FRAME], [0, SIZE - FRAME, SIZE, FRAME], [0, FRAME, FRAME, SIZE - 2 * FRAME], [SIZE - FRAME, FRAME, FRAME, SIZE - 2 * FRAME]];
  let o = 8;
  for (const [x0, y0, w, h] of strips) {
    for (let y = y0; y < y0 + h; y++) {
      for (let x = x0; x < x0 + w; x++) {
        const v = data[o] | (data[o + 1] << 8);
        o += 2;
        const i = (y * SIZE + x) * 4;
        full.data[i] = ((v >> 11) & 31) * 255 / 31;
        full.data[i + 1] = ((v >> 5) & 63) * 255 / 63;
        full.data[i + 2] = (v & 31) * 255 / 31;
        full.data[i + 3] = 255;
      }
    }
  }
  const big = document.createElement("canvas");
  big.width = big.height = SIZE;
  big.getContext("2d").putImageData(full, 0, 0);
  const small = document.createElement("canvas");
  small.width = small.height = THUMB;
  const g = small.getContext("2d");
  const k = THUMB / SIZE;
  g.save();
  g.beginPath();
  g.roundRect(0, 0, THUMB, THUMB, CORNER * k);
  g.clip();
  g.imageSmoothingQuality = "high";
  g.drawImage(big, 0, 0, THUMB, THUMB);
  g.fillStyle = "#111";
  g.fillRect(FRAME * k, FRAME * k, THUMB - 2 * FRAME * k, THUMB - 2 * FRAME * k);
  g.restore();
  return small.toDataURL("image/png");
}

function currentBorders() {
  return cardEntries().filter((e) => e.type === "file" && /^\/borders\/[^/]+\.bdr$/i.test(e.path))
    .sort((a, b) => a.path.localeCompare(b.path, undefined, { sensitivity: "base" }));
}

// The picture into its cell, if the cell is on screen.
function showThumb(entry) {
  const cell = [...$("border-list").children].find((c) => c.dataset.key === thumbKey(entry));
  if (!cell) return;
  const old = cell.querySelector(".border-thumb");
  const url = thumbs.get(thumbKey(entry));
  if (url) {
    const img = document.createElement("img");
    img.className = "border-thumb";
    img.alt = "";
    img.src = url;
    old.replaceWith(img);   // (the press that selects it is on the frame round it, so it carries over)
  } else if (noPicture.has(thumbKey(entry))) {
    old.textContent = "No picture";
  }
}

// One at a time, while the window is open and the Tama is free: kept pictures first, then the border files.
let fetching = false;
async function fetchThumbs() {
  if (fetching) return;
  fetching = true;
  try {
    for (;;) {
      if (!$("borders-dialog").open || !page.board) break;
      const next = currentBorders().find((e) => !thumbs.has(thumbKey(e)) && !noPicture.has(thumbKey(e)));
      if (!next) break;
      const key = thumbKey(next);
      const kept = await thumbGet(key);
      if (kept) { thumbs.set(key, kept); showThumb(next); continue; }
      if (page.busy || page.linking) { await new Promise((r) => setTimeout(r, 500)); continue; }
      try {
        const url = thumbFromFile(await page.board.download(next.path));
        if (url) await thumbPut(key, url);
        else noPicture.add(key);
      } catch {
        noPicture.add(key);
      }
      showThumb(next);
    }
  } finally {
    fetching = false;
  }
}

// The name, pressed: a box to type the new one in. Enter (or leaving the box) renames it on the Tama, Escape leaves it as it was.
function startRename(entry, name, button) {
  const input = document.createElement("input");
  input.type = "text";
  input.className = "border-name-input";
  input.maxLength = 24;
  input.value = name;
  let finished = false;
  const finish = (keep) => {
    if (finished) return;
    finished = true;
    const next = cleanName(input.value);
    input.replaceWith(button);
    if (!keep || !next || next === name) return;
    const target = `/borders/${next}.bdr`;
    if (cardEntries().some((e) => e.path.toLowerCase() === target.toLowerCase())) { listSay(`There is already a border called ${next}.`, "error"); return; }
    const url = thumbs.get(thumbKey(entry));
    borderJob("Renaming", async () => {
      await page.board.move(entry.path, target);
      if (url) await thumbPut(`${target}|${entry.size}`, url);   // the picture goes with it
      await thumbDrop(thumbKey(entry));
    }, `${name} is now ${next}.`);
  };
  input.addEventListener("keydown", (event) => {
    if (event.key === "Enter") { event.preventDefault(); finish(true); }
    else if (event.key === "Escape") { event.preventDefault(); event.stopPropagation(); finish(false); }   // (not the window's own Escape)
  });
  input.addEventListener("blur", () => finish(true));
  button.replaceWith(input);
  input.focus();
  input.select();
}

function render() {
  const grid = $("border-list");
  grid.replaceChildren();
  const borders = currentBorders();
  $("borders-hint").textContent = !page.board ? "Connect to your Tama to see its borders." : borders.length ? `${borders.length} border${borders.length === 1 ? "" : "s"} on your Tama. Press a name to rename it.` : "No borders on your Tama yet. Make one from a picture.";
  $("borders-kill").hidden = !page.board || !borders.length;
  for (const path of [...selected]) if (!borders.some((e) => e.path === path)) selected.delete(path);   // gone from the card
  showSelected();
  grid.style.gridTemplateColumns = "repeat(10, minmax(0, 1fr))";
  $("borders-dialog").style.width = "min(1100px, calc(100vw - 2rem))";
  for (const entry of borders) {
    const name = entry.path.slice("/borders/".length, -4);
    const cell = document.createElement("div");
    cell.className = "border-cell";
    cell.dataset.key = thumbKey(entry);
    const picture = document.createElement("div");
    picture.className = "border-thumb";
    picture.textContent = noPicture.has(thumbKey(entry)) ? "No picture" : "";
    const label = document.createElement("button");
    label.type = "button";
    label.className = "border-name";
    label.textContent = name;
    label.title = `${name}: press to rename it on the Tama`;
    label.addEventListener("click", () => startRename(entry, name, label));
    const del = document.createElement("button");   // a red X in the picture's corner (the owner, 2 December)
    del.type = "button";
    del.className = "border-delete";
    del.textContent = "×";
    del.title = `Delete ${name}`;
    del.setAttribute("aria-label", `Delete ${name}`);
    del.addEventListener("click", () => {
      if (!confirm(`Delete the border ${name}?\n\nThis cannot be undone.`)) return;
      borderJob("Removing", async () => { await page.board.remove(entry.path); await thumbDrop(thumbKey(entry)); }, `Deleted ${name}.`);
    });
    const frame = document.createElement("div");
    frame.className = "border-pic";
    frame.title = "Press to select it";
    frame.classList.toggle("selected", selected.has(entry.path));
    frame.addEventListener("click", (event) => {   // the picture: select it, or let it go (the red X has its own press)
      if (event.target === del) return;
      if (selected.has(entry.path)) selected.delete(entry.path);
      else selected.add(entry.path);
      frame.classList.toggle("selected", selected.has(entry.path));
      showSelected();
    });
    frame.append(picture, del);
    cell.append(frame, label);
    grid.append(cell);
    if (thumbs.has(thumbKey(entry))) showThumb(entry);
  }
  if (borders.length) fetchThumbs();
}

window.addEventListener("tamacube:listing", render);
window.addEventListener("tamacube:disconnected", render);
draw();
render();
