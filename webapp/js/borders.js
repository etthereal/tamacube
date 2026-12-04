// "Make a border": a picture becomes a border on the board's card (/borders/<name>.bdr), which the board lists in Settings > Border.
// The picture can be moved (drag) and resized (slider, or the mouse wheel) inside the 480 x 480 panel; what lies in the 48 px frame round
// the game's 384 x 384 square is the border. The file: "TBDR", width 480 and frame 48 (16-bit, little-endian), then the frame's strips in
// RGB565 (little-endian): top 480x48, bottom 480x48, left 48x384, right 48x384 (firmware/tama/src/app/bezel.h).
import { page, cardEntries, refreshCard, runJob, connectBoard, setProgress, NO_SERIAL, noSerial } from "./files.js";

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
// The arrow keys move the picture too (8 panel pixels a press, 1 with Shift), for whoever has no pointer.
const ARROWS = { ArrowLeft: [-1, 0], ArrowRight: [1, 0], ArrowUp: [0, -1], ArrowDown: [0, 1] };
canvas.addEventListener("keydown", (event) => {
  const way = ARROWS[event.key];
  if (!way || !view.image) return;
  event.preventDefault();
  const step = event.shiftKey ? 1 : 8;
  view.x += way[0] * step;
  view.y += way[1] * step;
  draw();
});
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
  if (!file) return;
  try {
    view.image = await createImageBitmap(file);   // (the field keeps the file's name: it said "No file chosen" beside a picture, 3 December)
  } catch (error) {
    event.target.value = "";
    say("That file is not a picture this browser can open.", "error");
    return;
  }
  // Every picture brings its own name, the file's (the owner, 2 December: it kept the first picture's, and a second border meant
  // deleting that and typing a new one).
  $("border-name").value = cleanName(file.name.replace(/\.[^.]+$/, ""));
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
  if (text) $("border-status").scrollIntoView({ block: "nearest" });   // (in a low window the line is under the window's own scroll)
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
  if (!page.board && noSerial) { say(NO_SERIAL, "error"); return; }
  if (!page.board) {   // not connected: the connect window first (it has to open straight from this click), then on
    say("Choose your device in the window that opens.");
    await connectBoard();
    if (!page.board) { say("Not connected, so nothing was put on the device.", "error"); return; }
  }
  if (page.busy || page.linking) { say("The device is busy with something else: try again in a moment.", "error"); return; }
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
    say(`${name} is on your device.`);
    const url = thumbFromFile(data);   // its picture for Manage borders, so it need not be fetched back
    if (url) thumbPut(`${path}|${data.length}`, url);
  }
  else say(`It did not go onto the card. ${problem || "Is the device connected and its card in?"}`, "error");
  render();
});

// The Make a border window. In a browser that cannot reach the device it says so at once, before any work is put into a border.
function openMaker() {
  $("border-dialog").showModal();
  draw();
  if (noSerial) say(NO_SERIAL, "error");
}
$("border-open").addEventListener("click", openMaker);
$("border-close").addEventListener("click", () => $("border-dialog").close());

// ---- Manage borders: the window ------------------------------------------------------------------------------------------------------
async function openManager() {
  $("borders-dialog").showModal();
  listSay("");
  asking = null;
  renaming = false;
  render();
  if (!page.board && !noSerial) {   // not connected: the connect window first (straight from this click), the list once the card has been read
    await connectBoard("borders");
    render();
  }
}
$("borders-manage").addEventListener("click", openManager);
$("borders-close").addEventListener("click", () => $("borders-dialog").close());
$("borders-make").addEventListener("click", () => { $("borders-dialog").close(); openMaker(); });

// The two Delete buttons ("Delete selected (n)" among the window's buttons, Delete under the shown picture) ask on themselves: pressed,
// the button says "Sure?" (the owner, 2 December: not a question with Delete and Keep beside it); pressed again it deletes. A press
// on anything else in the window takes the question back.
let askedAt = 0;
function deletePress(which, entries) {
  if (asking !== which) {
    asking = which;
    askedAt = Date.now();
    listSay("");
    renderAsk();
  } else if (Date.now() - askedAt > 400) {   // (a double click is not a yes)
    deleteBorders(entries());
  }
}
$("borders-delete-selected").addEventListener("click", () => deletePress("ticked", () => currentBorders().filter((e) => selected.has(e.path))));
$("borders-dialog").addEventListener("click", (event) => {   // (before the pressed thing's own handler)
  if (!asking || event.target === (asking === "ticked" ? $("borders-delete-selected") : $("border-delete-one"))) return;
  asking = null;
  renderAsk();
}, true);

// Deletes these borders from the card, their kept pictures with them.
function deleteBorders(entries) {
  const names = entries.map(nameOf);
  asking = null;
  render();
  borderJob("Deleting", async () => {
    for (let i = 0; i < entries.length; i++) {
      setProgress(`${i + 1} of ${entries.length}`, i / entries.length);
      await page.board.remove(entries[i].path);
      await thumbDrop(thumbKey(entries[i]));
      selected.delete(entries[i].path);
    }
  }, `Deleted ${entries.length === 1 ? names[0] : `${entries.length} borders`}.`);
}

async function borderJob(label, job, done) {
  if (!page.board) return;
  if (page.busy || page.linking) { listSay("The device is busy with something else: try again in a moment.", "error"); return; }
  let problem = "";
  await runJob(label, async () => {
    try { await job(); await refreshCard(); } catch (error) { problem = error.message || String(error); return false; }
  }, "borders");
  if (problem) listSay(problem, "error");
  else listSay(done);
  render();
}

// ---- Manage borders: the names of the borders on the device in a list, and beside it the picture of the one whose name was pressed,
// with Rename and Delete under it. A tick in front of a name picks it for Delete selected. (The owner, 2 December: people come here to
// add a border or to delete one; the pictures need not be there at once.)
// A picture comes from the border file itself (/borders/<name>.bdr, 166 KB, about a second), copied when its name is pressed and kept in
// this browser (IndexedDB "tamacube-borders", by path and size) so it shows at once the next time.
const THUMB = 160;   // the kept picture's size in pixels
const thumbs = new Map();   // "<path>|<size>" -> a data: URL of the picture
const noPicture = new Set();   // ones that could not be read this time (shown as "No picture"; pressing the name tries again)
const thumbKey = (entry) => `${entry.path}|${entry.size}`;
const nameOf = (entry) => entry.path.slice("/borders/".length, -4);
const selected = new Set();   // paths of the ticked borders, for Delete selected
let picked = null;     // path of the border whose picture is shown
let asking = null;     // a question on the screen: "one" (delete the shown border?) or "ticked" (delete the ticked ones?)
let renaming = false;  // the shown border's name is a box to type in

let thumbStore = null;
function thumbDb() {
  if (!thumbStore) {
    thumbStore = new Promise((resolve) => {
      // The pretend device (?fake) keeps nothing: its made-up pictures were kept under the names of real borders ("Blue Meets",
      // "cherry blossoms": every border file has the same size) and then shown for the real device's (the owner, 2 December).
      // Version 2 empties what version 1 kept, those among it.
      if (page.fake) { resolve(null); return; }
      try {
        const request = indexedDB.open("tamacube-borders", 2);
        request.onupgradeneeded = () => {
          const db = request.result;
          if (db.objectStoreNames.contains("thumbs")) db.deleteObjectStore("thumbs");
          db.createObjectStore("thumbs");
        };
        request.onblocked = () => resolve(null);   // another tab still has the old one open: this time nothing is kept
        request.onsuccess = () => {
          request.result.onversionchange = () => request.result.close();   // (so this tab never blocks a later version in another)
          resolve(request.result);
        };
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

const pickedEntry = () => currentBorders().find((e) => e.path === picked) || null;

// The shown border's picture into its square: the kept picture, else what is going on.
function showPicture() {
  const box = $("border-shown");
  if (!box) return;
  const entry = pickedEntry();
  const url = entry && thumbs.get(thumbKey(entry));
  if (url) {
    const img = document.createElement("img");
    img.alt = nameOf(entry);
    img.src = url;
    box.replaceChildren(img);
  } else {
    box.textContent = !entry ? "Press a name to see it." : noPicture.has(thumbKey(entry)) ? "No picture. Press the name to try again." : "Copying...";
  }
}

// Gets the shown border's picture while the window is open: the kept one, else the border file from the device (when it is free).
// A name pressed meanwhile is next: the loop takes whichever border is shown when the copy ends.
let fetching = false;
async function fetchPicked() {
  if (fetching) return;
  fetching = true;
  try {
    for (;;) {
      const entry = pickedEntry();
      if (!entry || !$("borders-dialog").open || !page.board) break;
      const key = thumbKey(entry);
      if (thumbs.has(key) || noPicture.has(key)) break;
      const kept = await thumbGet(key);
      if (kept) { thumbs.set(key, kept); showPicture(); continue; }
      if (page.busy || page.linking) { await new Promise((r) => setTimeout(r, 500)); continue; }
      try {
        const url = thumbFromFile(await page.board.download(entry.path));
        if (url) await thumbPut(key, url);
        else noPicture.add(key);
      } catch {
        noPicture.add(key);
      }
      showPicture();
    }
  } finally {
    fetching = false;
  }
}

function button(text, press) {
  const b = document.createElement("button");
  b.type = "button";
  b.textContent = text;
  b.addEventListener("click", press);
  return b;
}

function buttonRow(...buttons) {
  const row = document.createElement("p");
  row.className = "buttons";
  row.append(...buttons);
  return row;
}

// Rename, pressed: a box to type the new name in. Enter (or leaving the box) renames the border on the device, Escape leaves it as it was.
function renameField(entry) {
  const name = nameOf(entry);
  const input = document.createElement("input");
  input.type = "text";
  input.maxLength = 24;
  input.value = name;
  input.setAttribute("aria-label", `New name for ${name}`);
  let finished = false;
  const finish = (keep) => {
    if (finished) return;
    finished = true;
    renaming = false;
    const next = cleanName(input.value);
    const target = `/borders/${next}.bdr`;
    // Only this side is drawn again, so a press on a name in the list (which took the box's focus away) still lands; and after this
    // event, since the box may be losing its focus because the side is being drawn.
    queueMicrotask(renderSide);
    if (!keep || !next || next === name) return;
    if (cardEntries().some((e) => e.path.toLowerCase() === target.toLowerCase())) { listSay(`There is already a border called ${next}.`, "error"); return; }
    const url = thumbs.get(thumbKey(entry));
    borderJob("Renaming", async () => {
      await page.board.move(entry.path, target);
      if (url) await thumbPut(`${target}|${entry.size}`, url);   // the picture goes with it
      await thumbDrop(thumbKey(entry));
      if (picked === entry.path) picked = target;   // the renamed border stays the shown one, and ticked if it was
      if (selected.delete(entry.path)) selected.add(target);
    }, `${name} is now ${next}.`);
  };
  input.addEventListener("keydown", (event) => {
    if (event.key === "Enter") { event.preventDefault(); finish(true); }
    else if (event.key === "Escape") { event.preventDefault(); event.stopPropagation(); finish(false); }   // (not the window's own Escape)
  });
  input.addEventListener("blur", () => finish(true));
  return input;
}

// The names: a tick and the name in each row.
function renderList() {
  const list = $("border-list"), at = list.scrollTop;
  list.replaceChildren(...currentBorders().map((entry) => {
    const name = nameOf(entry);
    const tick = document.createElement("input");
    tick.type = "checkbox";
    tick.checked = selected.has(entry.path);
    tick.setAttribute("aria-label", `Select ${name}`);
    tick.addEventListener("change", () => {
      if (tick.checked) selected.add(entry.path);
      else selected.delete(entry.path);
      if (asking === "ticked") asking = null;
      listSay("");
      renderAsk();
    });
    const label = document.createElement("label");
    label.append(tick);
    const show = button(name, () => {
      picked = entry.path;
      if (asking === "one") asking = null;
      renaming = false;
      noPicture.delete(thumbKey(entry));   // (pressed again after "No picture": another try)
      listSay("");
      render();
    });
    show.className = "border-name" + (entry.path === picked ? " on" : "");
    show.setAttribute("aria-pressed", String(entry.path === picked));
    const row = document.createElement("div");
    row.className = "border-row";
    row.append(label, show);
    return row;
  }));
  list.scrollTop = at;
}

// Beside the names: the shown border's picture, and under it Rename and Delete, the box to type a new name in, or "Delete <name>?".
function renderSide() {
  const side = $("border-side");
  const box = document.createElement("div");
  box.id = "border-shown";
  box.className = "border-thumb";
  side.replaceChildren(box);
  const entry = pickedEntry();
  if (entry && renaming) {
    const input = renameField(entry);
    side.append(input);
    input.focus();
    input.select();
  } else if (entry) {
    const del = button("Delete", () => deletePress("one", () => [entry]));
    del.id = "border-delete-one";
    side.append(buttonRow(button("Rename", () => { renaming = true; listSay(""); renderSide(); }), del));
    renderAsk();
  }
  showPicture();
  if (entry) fetchPicked();
}

// What the two Delete buttons say: their own words, or "Sure?" on the one that has been pressed (as wide as it was, so the buttons
// beside it stay where they are). "Delete selected (n)" is there while borders are ticked.
function renderAsk() {
  const ticked = currentBorders().filter((e) => selected.has(e.path));
  if (asking === "ticked" && !ticked.length) asking = null;
  const one = $("border-delete-one");
  if (asking === "one" && !one) asking = null;
  const all = $("borders-delete-selected");
  all.hidden = !page.board || !ticked.length;
  for (const [el, which, words] of [[all, "ticked", `Delete selected (${ticked.length})`], [one, "one", "Delete"]]) {
    if (!el) continue;
    if (asking === which) {
      if (!el.style.minWidth) el.style.minWidth = `${el.offsetWidth}px`;
      el.textContent = "Sure?";
    } else {
      el.style.minWidth = "";
      el.textContent = words;
    }
  }
}

function render() {
  const borders = currentBorders();
  for (const path of [...selected]) if (!borders.some((e) => e.path === path)) selected.delete(path);   // gone from the card
  if (picked && !borders.some((e) => e.path === picked)) {
    picked = null;
    renaming = false;
    if (asking === "one") asking = null;
  }
  $("borders-hint").textContent = !page.board && noSerial ? NO_SERIAL : !page.board ? "Connect to your device to see its borders." : borders.length ? `${borders.length} border${borders.length === 1 ? "" : "s"} on your device.` : "No borders on your device yet. Make one from a picture.";
  $("border-manager").hidden = !page.board || !borders.length;
  renderList();
  renderSide();
  renderAsk();
}

window.addEventListener("tamacube:listing", render);
window.addEventListener("tamacube:disconnected", render);
draw();
render();

