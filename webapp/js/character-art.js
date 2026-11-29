// The pictures of the characters for the link pickers, made in the browser from the owner's own game file when the page has copied it from the
// board (29 November: the pictures are Bandai's, so they are not hosted; each player's page makes its own from the dump on their card).
// A sheet is cells of 48 x 56 pixels, 8 across, in the order of the picker's names (multiplayer.js SHEETS). Made once per game file and kept in
// this browser (IndexedDB), so later connections show them at once.
//
// Plus Color, iD L and P's (what tools/make_art.mjs did on the PC): the games keep their pictures as images: a header (width, height, number of
// colours, 00, number of frames, ff), a palette of 16-bit words (blue, green, red in 5, 6, 5 bits, high byte first), then the pixels, 4 bits
// each (8 when there are more than 16 colours), two to a byte with the first pixel in the LOW nibble. Palette entry 0 is the see-through one.
//  - P's and iD L: every character has a block of images: ten or eleven 30 x 36 room frames in a row, then pairs of bigger pictures (the second
//    of each pair is the one with open eyes): a 44 x 52 portrait and a 44 x 16 piece. A block starts with its first room frame, so the blocks
//    are found as the runs of at least three 30 x 36 frames. The character number is the number of the run in iD L; in P's the first two runs
//    are other things and the 3rd is character 0.
//  - Plus Color: the characters are the 48 x 48 pictures, in the game's order, from the 4th (after the three machines), with a gap where the
//    game has two pictures for one character (Makiko) and one that no character of the list uses.
// Tama-Go (what tools/make_tamago_art.py did): the game draws them itself. A new toy is set up and hatched in the page's Tama-Go core, then each
// species number is written to $0310 while the baby is awake in its room, and the frame with the most of the character is kept.
import { TamagoPartner, CHARACTERS as TAMAGO_CHARACTERS } from "./tamago-link.js";

const CELL_W = 48, CELL_H = 56, COLUMNS = 8;
const yieldToPage = () => new Promise((resolve) => setTimeout(resolve, 0));

function newSheet(cells) {
  const canvas = document.createElement("canvas");
  canvas.width = COLUMNS * CELL_W;
  canvas.height = Math.max(1, Math.ceil(cells / COLUMNS)) * CELL_H;
  const g = canvas.getContext("2d");
  return { canvas, g, image: g.createImageData(canvas.width, canvas.height) };
}

// ---- pictures stored as images in the game file (Plus Color, iD L, P's) ----------------------------------------------------------------

function scan(rom, singleFrameOnly) {
  const images = [];
  for (let h = 0; h + 8 < rom.length; h++) {
    if (rom[h + 5] !== 0xff || (singleFrameOnly && (rom[h + 3] !== 0 || rom[h + 4] !== 1))) continue;
    const w = rom[h], hh = rom[h + 1], n = rom[h + 2], frames = rom[h + 4];
    if (w < 4 || w > 200 || hh < 4 || hh > 200 || (w & 1) || n < 2 || n > 40 || frames < 1 || frames > 64) continue;
    const frameBytes = n > 16 ? w * hh : (w * hh) >> 1, pixels = h + 6 + 2 * n;
    if (pixels + frameBytes * frames > rom.length) continue;
    images.push({ header: h, pixels, end: pixels + frameBytes * frames, w, h: hh, n });
  }
  return images;
}

function runsOf(images, w, h) {   // runs of at least three consecutive images of one size (each within 3 bytes of where the last one ended)
  const runs = [];
  let current = [];
  for (const image of images) {
    if (image.w === w && image.h === h) {
      const gap = current.length ? image.header - current[current.length - 1].end : -1;
      if (current.length && gap >= 0 && gap <= 3) current.push(image);
      else { if (current.length) runs.push(current); current = [image]; }
    } else if (current.length) { runs.push(current); current = []; }
  }
  if (current.length) runs.push(current);
  return runs.filter((r) => r.length >= 3);
}

function paste(rom, picture, sheet, cell) {   // centred across, standing on the bottom of its cell
  const data = sheet.image.data, sheetW = sheet.canvas.width;
  const cellX = (cell % COLUMNS) * CELL_W, cellY = Math.floor(cell / COLUMNS) * CELL_H;
  const offsetX = (CELL_W - picture.w) >> 1, offsetY = CELL_H - picture.h;
  for (let y = 0; y < picture.h; y++) for (let x = 0; x < picture.w; x++) {
    const i = y * picture.w + x;
    const index = picture.n > 16 ? rom[picture.pixels + i] : i & 1 ? rom[picture.pixels + (i >> 1)] >> 4 : rom[picture.pixels + (i >> 1)] & 15;
    if (index === 0 || index >= picture.n) continue;
    const word = (rom[picture.header + 6 + 2 * index] << 8) | rom[picture.header + 7 + 2 * index];
    const o = ((cellY + offsetY + y) * sheetW + cellX + offsetX + x) * 4;
    data[o] = Math.round((word & 31) * 255 / 31); data[o + 1] = Math.round(((word >> 5) & 63) * 255 / 63); data[o + 2] = Math.round(((word >> 11) & 31) * 255 / 31); data[o + 3] = 255;
  }
}

function blockPictures(rom, firstRun, count) {   // P's and iD L: each character's portrait (the last 44 x 52 of its block), or its first room frame
  const images = scan(rom, true), runs = runsOf(images, 30, 36);
  if (runs.length < firstRun + count) throw new Error(`only ${runs.length} runs of room frames in the game file`);
  const pictures = [];
  for (let c = 0; c < count; c++) {
    const from = runs[firstRun + c][0].header, to = Math.min(from + 12000, firstRun + c + 1 < runs.length ? runs[firstRun + c + 1][0].header : Infinity);
    const portraits = images.filter((im) => im.header >= from && im.header < to && im.w === 44 && im.h === 52);
    pictures.push(portraits.length ? portraits[portraits.length - 1] : runs[firstRun + c][0]);
  }
  return pictures;
}

const PC_PICTURES = [...Array.from({ length: 23 }, (_, c) => c + 3), 27, 28, 29, 31];   // Kinotchi .. Makiko, Gorippatchi, Ojitchi, Otokitchi, Patchiman

function storedSheet(kind, rom, count) {
  let pictures;
  if (kind === "plus-color") {
    const square = scan(rom, false).filter((im) => im.w === 48 && im.h === 48);
    if (square.length !== 32) throw new Error(`expected 32 pictures of 48 x 48 in the Plus Color file, found ${square.length}`);
    pictures = PC_PICTURES.map((i) => square[i]);
  } else {
    pictures = blockPictures(rom, kind === "ps" ? 2 : 0, count);
  }
  const sheet = newSheet(pictures.length);
  pictures.forEach((picture, cell) => paste(rom, picture, sheet, cell));
  sheet.g.putImageData(sheet.image, 0, 0);
  return sheet.canvas;
}

// ---- Tama-Go: drawn by the game ---------------------------------------------------------------------------------------------------

const TG_PAL = [[206, 218, 176], [148, 164, 128], [84, 100, 82], [26, 32, 28]];   // the page's and the board's Tama-Go colours
const TG_QUESTION = ["01110", "10001", "00001", "00110", "00100", "00000", "00100"];   // a "?" for the "same as my board's" entry
const TG_SPECIES = 0x310, ROOM_TOP = 14;
const KEY_A = 1, KEY_B = 2, KEY_C = 4;

async function tamagoSheet(rom, onProgress) {
  const toy = await TamagoPartner.create();
  toy.start(rom, null, null, false);   // a new toy (the card's save is not needed)
  // first run: clock, birthday, user name, then the egg and the baby (tools/dev/tamago/setupgame.py)
  toy.run(12000);
  const mode = () => toy.mode();
  for (let i = 0; i < 4; i++) { toy.tap(KEY_B); const [a, b] = mode(); if (a === 0 && b === 1) break; }
  for (const key of [KEY_A, KEY_A, KEY_A, KEY_B, KEY_A, KEY_A, KEY_B, KEY_A, KEY_B, KEY_B]) toy.tap(key);
  for (let i = 0; i < 30 && mode()[0] === 0; i++) toy.tap(KEY_B);
  toy.run(3000);
  toy.run(60000);
  for (const key of [KEY_A, KEY_B, KEY_C]) toy.tap(key, 300, 1500);
  toy.run(3000);
  await yieldToPage();
  const sheet = newSheet(TAMAGO_CHARACTERS.length + 1);
  const put = (x, y, c) => { const o = (y * sheet.canvas.width + x) * 4; sheet.image.data.set([c[0], c[1], c[2], 255], o); };
  for (let y = 0; y < sheet.canvas.height; y++) for (let x = 0; x < sheet.canvas.width; x++) put(x, y, TG_PAL[0]);
  TG_QUESTION.forEach((row, r) => [...row].forEach((ch, c) => {
    if (ch === "1") for (let dy = 0; dy < 5; dy++) for (let dx = 0; dx < 5; dx++) put(14 + c * 5 + dx, 10 + r * 5 + dy, TG_PAL[3]);
  }));
  const picture = () => Array.from(new Uint8Array(toy.x.memory.buffer, toy.x.t_picture(), 48 * 31), (v) => v & 3);
  for (let n = 0; n < TAMAGO_CHARACTERS.length; n++) {
    toy.x.t_poke(TG_SPECIES, TAMAGO_CHARACTERS[n][0]);
    toy.run(2500);
    let best = null;
    for (let k = 0; k < 4; k++) {   // it walks about: keep the frame with the most of it
      const p = picture(), dark = [];
      for (let y = ROOM_TOP; y < 31; y++) for (let x = 0; x < 48; x++) if (p[y * 48 + x] === 3) dark.push([x, y]);
      if (!best || dark.length > best.dark.length) best = { p, dark };
      toy.run(700);
    }
    if (best.dark.length) {
      const { p, dark } = best;
      const x0 = Math.max(0, Math.min(...dark.map((d) => d[0])) - 1), x1 = Math.min(47, Math.max(...dark.map((d) => d[0])) + 1);
      const y0 = Math.max(ROOM_TOP, Math.min(...dark.map((d) => d[1])) - 1), y1 = Math.min(30, Math.max(...dark.map((d) => d[1])) + 1);
      const w = (x1 - x0 + 1) * 2, h = (y1 - y0 + 1) * 2, cell = n + 1;
      const cx = (cell % COLUMNS) * CELL_W + ((CELL_W - w) >> 1), cy = Math.floor(cell / COLUMNS) * CELL_H + CELL_H - 8 - h;
      for (let y = y0; y <= y1; y++) for (let x = x0; x <= x1; x++) {
        const v = y < ROOM_TOP + 2 && (p[y * 48 + x] === 1 || p[y * 48 + x] === 2) ? 0 : p[y * 48 + x];   // (the clock band's edge is not the character)
        for (let dy = 0; dy < 2; dy++) for (let dx = 0; dx < 2; dx++) put(cx + (x - x0) * 2 + dx, cy + (y - y0) * 2 + dy, TG_PAL[v]);
      }
    }
    if (onProgress) onProgress((n + 1) / TAMAGO_CHARACTERS.length);
    if (n % 4 === 3) await yieldToPage();
  }
  sheet.g.putImageData(sheet.image, 0, 0);
  return sheet.canvas;
}

// ---- kept in this browser ---------------------------------------------------------------------------------------------------------

function openStore() {
  return new Promise((resolve, reject) => {
    const request = indexedDB.open("tamacube-art", 1);
    request.onupgradeneeded = () => request.result.createObjectStore("sheets");
    request.onsuccess = () => resolve(request.result);
    request.onerror = () => reject(request.error);
  });
}
async function kept(key) {
  try {
    const db = await openStore();
    return await new Promise((resolve) => {
      const request = db.transaction("sheets").objectStore("sheets").get(key);
      request.onsuccess = () => resolve(request.result instanceof Blob ? request.result : null);
      request.onerror = () => resolve(null);
    });
  } catch { return null; }
}
async function keep(key, blob) {
  try {
    const db = await openStore();
    await new Promise((resolve) => { const tx = db.transaction("sheets", "readwrite"); tx.objectStore("sheets").put(blob, key); tx.oncomplete = tx.onerror = tx.onabort = () => resolve(); });
  } catch { /* not kept: made again next time */ }
}

// The sheet for a game file, as an object URL: from this browser if it was made before (`key` names the file, e.g. "idl.bin:8388608"), else
// made now from `rom`. kind: "plus-color", "idl", "ps" or "tamago"; count: how many characters the picker lists (iD L and P's).
export async function characterSheet(kind, key, rom, count, onProgress) {
  const name = `${kind}:${key}:v1`;
  let blob = await kept(name);
  if (!blob) {
    const canvas = kind === "tamago" ? await tamagoSheet(rom, onProgress) : storedSheet(kind, rom, count);
    blob = await new Promise((resolve) => canvas.toBlob(resolve, "image/png"));
    if (!blob) throw new Error("the picture could not be made");
    await keep(name, blob);
  }
  return URL.createObjectURL(blob);
}
