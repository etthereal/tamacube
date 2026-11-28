// Links the board's Tama-Go with a pretend Tama-Go in the page. The pretend one is the board's own emulator core built for WebAssembly
// (web/wasm/tamago.c), started from a copy of the game file and the board's save, so it is a twin of the Tamagotchi on the board. The two
// exchange the game's infrared packets (32 bytes each, see docs/notes/tamago.md "Connection"): the board prints "[tglink] tx <hex>", the
// page answers with "Z<hex>", and "[tglink] polling 1" says the board is on its connection screen.
import { TAMAGO_ICON_ART, FRIENDS_ICON_ART } from "./tamago-icons.js";

const CLOCK_KHZ = 8000;                 // the toy's CPU runs at 8 MHz
const KEY_A = 1, KEY_B = 2, KEY_C = 4;
const PALETTE = [[206, 218, 176], [148, 164, 128], [84, 100, 82], [26, 32, 28]];
const CONNECT_ICON = { tamago: 7, friends: 4 };   // the heart sending waves
// The characters of the Tama-Go by their species byte ($0310). Until 28 November this list was the figures' ids (3 Mametchi ... 14 Makiko), but the
// species byte numbers the game's own characters, so every picture had the wrong name. Each number was drawn by the game on the PC and matched to the
// Tamagotchi Wiki's Tama-Go sprites (TamaTown Tama-Go/Character list): babies, children, teens, then the adult boys, the adult girls and the seniors,
// boys before girls in every stage. 37 on are Nazotchi and characters the game has but never raises: left out.
export const CHARACTERS = [
  [1, "Kinotchi"], [2, "Nokotchi"],                                                         // baby
  [3, "Ahirukutchi"], [4, "Mattaritchi"], [5, "Belltchi"], [6, "Hoshitchi"],                // child
  [7, "Kilalatchi"], [8, "Korokotchi"], [9, "Monpatchi"], [10, "Shelltchi"], [11, "Mikazukitchi"], [12, "Chuchutchi"],   // teen
  [13, "Mametchi"], [14, "Kuromametchi"], [15, "Kikitchi"], [16, "Kuchipatchi"], [17, "Shimashimatchi"], [18, "Wooltchi"],
  [19, "Tarakotchi"], [20, "Nonopotchi"], [21, "Gozarutchi"], [22, "Necktietchi"], [23, "Oyajitchi"],                  // adult boys
  [24, "Lovelitchi"], [25, "Violetchi"], [26, "Chamametchi"], [27, "Memetchi"], [28, "Makiko"], [29, "Ringotchi"],
  [30, "Uwasatchi"], [31, "Kunoitchi"], [32, "Marotchi"], [33, "Pipotchi"], [34, "Grippatchi"],                      // adult girls
  [35, "Ojitchi"], [36, "Otokitchi"],                                                       // senior
];
// The picker's groups, as positions in its list (position 0 is "the same as my board's", then the characters above in order).
export const CHARACTER_GROUPS = [["Your board's", 0, 1], ["Baby", 1, 3], ["Child", 3, 7], ["Teen", 7, 13], ["Adult", 13, 35], ["Senior", 35, 37]];
const SPECIES_ADDRESS = 0x310;
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

function wasiImports(getMemory) {
  const view = () => new DataView(getMemory().buffer);
  return {
    wasi_snapshot_preview1: {
      fd_close: () => 0,
      fd_seek: () => 70,
      fd_write: (fd, iovs, count, written) => {
        let total = 0;
        for (let i = 0; i < count; i++) total += view().getUint32(iovs + i * 8 + 4, true);
        view().setUint32(written, total, true);
        return 0;
      },
      environ_sizes_get: (a, b) => { view().setUint32(a, 0, true); view().setUint32(b, 0, true); return 0; },
      environ_get: () => 0,
      clock_time_get: (id, precision, out) => { view().setBigUint64(out, BigInt(Math.round((id === 0 ? Date.now() : performance.now()) * 1e6)), true); return 0; },
      proc_exit: () => { throw new Error("the other Tama-Go exited"); },
    },
  };
}

const toHex = (bytes) => Array.from(bytes, (b) => b.toString(16).padStart(2, "0")).join("");

export class TamagoPartner {
  static async create(wasmUrl = "wasm/tamago.wasm") {
    let memory;
    const { instance } = await WebAssembly.instantiateStreaming(fetch(wasmUrl), wasiImports(() => memory));
    memory = instance.exports.memory;
    instance.exports._initialize();
    return new TamagoPartner(instance.exports);
  }

  constructor(exports) {
    this.x = exports;
    this.canvas = null;
    this.started = false;
  }

  // rom: the game file (the Tama-Go's 640 KB or the Friends' 768 KB); save: the board's <game>.sav or null; species: a character number from CHARACTERS
  // (null: the save's own; the Tama-Go only); friends: true for the Friends. Returns true when the save was taken.
  start(rom, save, species = null, friends = false) {
    this.friends = !!friends;
    const x = this.x;
    const romPtr = x.t_rom(), statePtr = x.t_state();      // (these may grow the module's memory: views are made after them)
    new Uint8Array(x.memory.buffer, romPtr, rom.length).set(rom);
    if (save) new Uint8Array(x.memory.buffer, statePtr, Math.min(save.length, x.t_state_size())).set(save.subarray(0, x.t_state_size()));
    const took = x.t_start(rom.length, save ? save.length : 0, this.friends ? 1 : 0);
    this.started = true;
    if (took === 1 && species && !this.friends) { x.t_poke(SPECIES_ADDRESS, species); this.run(2500); }   // it draws its new character within a moment
    return took === 1;
  }

  run(ms) {                                  // emulated milliseconds, in pieces
    for (let left = ms; left > 0; left -= 50) this.x.t_run(Math.min(left, 50) * CLOCK_KHZ);
  }

  keys(mask) { this.x.t_keys(mask); }
  crashed() { return this.x.t_crashed(); }
  iconLevels() { return Array.from(new Uint8Array(this.x.memory.buffer, this.x.t_icons(), 10)); }
  polling() { return this.x.t_link_polling() === 1; }
  species() { const ram = new Uint8Array(this.x.memory.buffer, this.x.t_ram(), 0x400); return ram[SPECIES_ADDRESS]; }
  mode() { const p = this.x.t_ram(); const ram = new Uint8Array(this.x.memory.buffer, p, 0x30); return [ram[0x22], ram[0x24]]; }

  // what the game sent since the last call, as hex (a Tama-Go packet: 64 digits; the Friends: the bytes sent, up to 32), or null
  take() {
    if (this.friends) {
      const n = this.x.t_link_take_bytes();
      return n ? toHex(new Uint8Array(this.x.memory.buffer, this.x.t_link_packet(), n)) : null;
    }
    const p = this.x.t_link_take();
    return p ? toHex(new Uint8Array(this.x.memory.buffer, p, 32)) : null;
  }

  give(hex) {
    const p = this.x.t_link_packet();
    const bytes = new Uint8Array(this.x.memory.buffer, p, 32);
    const n = Math.min(32, hex.length >> 1);
    for (let i = 0; i < n; i++) bytes[i] = parseInt(hex.substr(i * 2, 2), 16);
    if (this.friends) this.x.t_link_give_bytes(n); else this.x.t_link_give();
  }

  // The toy's screen as the board draws it (tamagoCopyPicture in app/tamago.cpp): the 48 x 31 picture in the middle of a 128 x 128 square, the ten icons
  // at half size above and below it (lit ones in their shade, the others faint).
  draw() {
    if (!this.canvas) return;
    const x = this.x;
    const px = new Uint8Array(x.memory.buffer, x.t_picture(), 48 * 31);
    const icons = new Uint8Array(x.memory.buffer, x.t_icons(), 10);
    const g = this.canvas.getContext("2d");
    const image = g.createImageData(128, 128);
    const put = (X, Y, c) => { const o = (Y * 128 + X) * 4; image.data[o] = c[0]; image.data[o + 1] = c[1]; image.data[o + 2] = c[2]; image.data[o + 3] = 255; };
    for (let Y = 0; Y < 128; Y++) for (let X = 0; X < 128; X++) put(X, Y, PALETTE[0]);
    const height = Math.floor(31 * 128 / 48), top = Math.floor((128 - height) / 2);
    for (let Y = 0; Y < height; Y++) {
      for (let X = 0; X < 128; X++) put(X, top + Y, PALETTE[px[Math.floor(Y * 31 / height) * 48 + Math.floor(X * 48 / 128)] & 3]);
    }
    const faint = PALETTE[0].map((v, k) => Math.round(v + (PALETTE[1][k] - v) * 0.25));
    for (let i = 0; i < 10; i++) {
      const icon = (this.friends ? FRIENDS_ICON_ART : TAMAGO_ICON_ART)[i];
      const colour = icons[i] ? PALETTE[icons[i] & 3] : faint;
      const x0 = 14 + (i % 5) * 22, y0 = i < 5 ? 7 : 128 - 15;
      for (let y = 0; y < 12; y++) {
        for (let xx = 0; xx < 12; xx++) {
          const set = [0, 1].some((dy) => [0, 1].some((dx) => icon[y * 2 + dy][xx * 2 + dx] === "#"));
          if (set) put(x0 + xx, y0 + y, colour);
        }
      }
    }
    g.putImageData(image, 0, 0);
  }

  // Presses a key for `hold` emulated ms then lets `after` ms go by (the pretend toy runs faster than real time while it is being steered)
  tap(key, hold = 400, after = 900) {
    this.keys(key); this.run(hold); this.keys(0); this.run(after);
  }

  // From wherever the toy is to the screen where it waits for the other one, and true when it is waiting (polling).
  // Tama-Go: Connection > TAMA-GO > GAME or VISIT (option "game" / "visit") > STAND BY.
  // Friends: the exchange icon, then VISIT BUMP > VISIT or HOST (option "visit": the board visits, so this one hosts; "host": the board hosts, so this one visits),
  // or BFF BUMP (option "bff": the board takes the left half of the heart, this one the right half) > CONNECT.
  toStandBy(option) {
    this.run(3000);
    this.tap(KEY_C, 400, 1500);
    const icon = CONNECT_ICON[this.friends ? "friends" : "tamago"];
    for (let i = 0; i < 24; i++) {
      this.tap(KEY_A, 400, 900);
      const lit = this.iconLevels().findIndex((v) => v > 0);
      if (lit === icon) break;
    }
    this.tap(KEY_B, 400, 1500);           // the connection menu
    if (!this.friends) {
      this.tap(KEY_B, 400, 1500);         // TAMA-GO: GAME / VISIT
      if (option === "visit") this.tap(KEY_A, 400, 900);
      this.tap(KEY_B, 400, 2000);         // STAND BY
    } else if (option === "bff" || option === "bffleft") {
      this.tap(KEY_A, 300, 700);          // BFF BUMP
      this.tap(KEY_B, 400, 2500);         // SELECT (a heart in two halves)
      if (option === "bff") this.tap(KEY_A, 300, 700);          // the right half ("bffleft", the left one, is for a test that plays the board)
      this.tap(KEY_B, 400, 2500);
    } else {
      this.tap(KEY_A, 300, 700); this.tap(KEY_A, 300, 700);   // VISIT BUMP
      this.tap(KEY_B, 400, 2500);         // VISIT / HOST
      if (option === "visit") this.tap(KEY_A, 300, 700);       // the board visits: this one is the host
      this.tap(KEY_B, 400, 2500);         // CONNECT
    }
    this.run(1000);
    return this.polling();
  }
}

// Runs the link until stopped. `link` is the page's SerialLink (the caller holds it exclusively), `partner` a started TamagoPartner.
// callbacks: log(text, kind), status(text), stopped() -> bool. Returns a short text saying how it ended.
export async function runTamagoLink({ link, partner, option, log, status, stopped, boardWaitMs = 120000 }) {
  const friends = partner.friends;
  const what = friends ? "Friends" : "Tama-Go";
  await link.write("Y1\n");
  const on = await link.waitForLine(/\[tglink\] (on|not for this game|off)/, 3000);
  if (!on || on[1] !== "on") throw new Error(`This board's firmware does not have the ${what} link (or it is not playing the ${what}). Update the firmware.`);
  const where = friends
    ? (option === "bff" ? "the heart-with-waves icon, BFF BUMP (take the left half of the heart: just press B), then CONNECT"
      : `the heart-with-waves icon, VISIT BUMP, ${option === "visit" ? "VISIT" : "HOST"}, then CONNECT`)
    : `Connection, TAMA-GO, ${option === "visit" ? "VISIT" : "GAME"} and STAND BY`;
  let boardPolling = false, sent = 0, received = 0, started = false;
  try {
    // 1. the person puts the board on its waiting screen (the board says so with "[tglink] polling 1")
    status("waiting for your board to be on its waiting screen");
    log(`On your board open ${where} and stay there.`);
    const waitEnd = performance.now() + boardWaitMs;
    while (!boardPolling && !stopped() && performance.now() < waitEnd) {
      const line = await link.readLine(150);
      if (line && /\[tglink\] polling 1/.test(line)) boardPolling = true;
      else if (line) log(line, "dev");
      partner.draw();
    }
    if (stopped()) return "Stopped.";
    if (!boardPolling) return `Your board was not on its waiting screen within ${boardWaitMs / 1000} seconds: stopped.`;
    log("The board is waiting for the link.", "ok");
    // 2. the pretend toy goes to its waiting screen as well (faster than real time: the board is waiting)
    status(`taking the other ${what} to its waiting screen`);
    if (!partner.toStandBy(option)) return `The other ${what} could not get to its waiting screen (is its Tamagotchi asleep or sick?): stopped.`;
    partner.draw();
    // 3. real time from here (the Tama-Go's pretend toy starts the exchange with B; the Friends start by themselves), packets cross
    status("linking");
    let last = performance.now(), pressedAt = 0, keyDown = false, lastDraw = 0;
    while (!stopped()) {
      const now = performance.now();
      partner.run(Math.min(now - last, 100));
      last = now;
      if (!friends && !started && !pressedAt && partner.polling() && boardPolling) { partner.keys(KEY_B); keyDown = true; pressedAt = now; }
      if (keyDown && now - pressedAt > 400) { partner.keys(0); keyDown = false; }
      let packet;
      while ((packet = partner.take())) {   // what the pretend toy sent goes to the board
        await link.write("Z" + packet + "\n");
        sent++; started = true;
        log("other toy -> your Tama " + packet.slice(0, 16) + (packet.length > 16 ? "..." : ""), "dev");
      }
      for (;;) {                            // what the board sent goes to the pretend toy; its other lines go to the log
        const line = await link.readLine(0);
        if (line === null) break;
        const m = line.match(/\[tglink\] tx ([0-9a-f]+)/);
        if (m) {
          if (partner.polling()) { partner.give(m[1]); received++; started = true; log("your Tama -> other toy " + m[1].slice(0, 16) + (m[1].length > 16 ? "..." : ""), "dev"); }
          else log("data from your Tama dropped: the other toy is not waiting", "dev");
        } else if (/\[tglink\] polling (\d)/.test(line)) boardPolling = line.endsWith("1");
        else if (line) log(line, "dev");
      }
      if (now - lastDraw > 66) { lastDraw = now; partner.draw(); status(`linking: ${sent} to the board, ${received} from it`); }
      if (partner.crashed()) return `The other ${what} stopped on an unknown opcode.`;
      await sleep(4);
    }
    return started ? `The link ran (${sent} sent to the board, ${received} from it). Stopped.` : "Stopped.";
  } finally {
    try { await link.write("Y0\n"); } catch (e) { /* the board is gone */ }
  }
}
