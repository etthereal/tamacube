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
  if (done) say(`${name} is on the Tama. On the Tama: Settings, Border.`);
  else say(`It did not go onto the card. ${problem || "Is the board connected and its card in?"}`, "error");
  render();
});

$("border-open").addEventListener("click", () => { $("border-dialog").showModal(); draw(); });
$("border-close").addEventListener("click", () => $("border-dialog").close());

// ---- Manage borders: the borders on the Tama, each with Rename and Delete ----------------------------------------------------------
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

function render() {
  const list = $("border-list");
  list.replaceChildren();
  const borders = cardEntries().filter((e) => e.type === "file" && /^\/borders\/[^/]+\.bdr$/i.test(e.path))
    .sort((a, b) => a.path.localeCompare(b.path, undefined, { sensitivity: "base" }));
  $("borders-hint").textContent = !page.board ? "Connect to your Tama to see its borders." : borders.length ? `${borders.length} border${borders.length === 1 ? "" : "s"} on your Tama.` : "No borders on your Tama yet. Make one from a picture.";
  for (const entry of borders) {
    const name = entry.path.slice("/borders/".length, -4);
    const tr = list.insertRow();
    tr.insertCell().textContent = name;
    const actions = tr.insertCell();
    actions.className = "actions";
    const rename = document.createElement("button");
    rename.type = "button";
    rename.textContent = "Rename";
    rename.addEventListener("click", () => {
      const answer = prompt("New name for this border:", name);
      const next = answer && cleanName(answer);
      if (!next || next === name) return;
      const target = `/borders/${next}.bdr`;
      if (cardEntries().some((e) => e.path.toLowerCase() === target.toLowerCase())) { listSay(`There is already a border called ${next}.`, "error"); return; }
      borderJob("Renaming", () => page.board.move(entry.path, target), `${name} is now ${next}.`);
    });
    const del = document.createElement("button");
    del.type = "button";
    del.textContent = "Delete";
    del.addEventListener("click", () => {
      if (!confirm(`Delete the border ${name}?\n\nThis cannot be undone.`)) return;
      borderJob("Removing", () => page.board.remove(entry.path), `Deleted ${name}.`);
    });
    actions.append(rename, " ", del);
  }
}

window.addEventListener("tamacube:listing", render);
window.addEventListener("tamacube:disconnected", render);
draw();
render();
