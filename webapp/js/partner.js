// A second Tamagotchi Plus Color running inside the page (the board's emulator core built for WebAssembly, web/wasm/partner.c), for the
// board to link with. It plays the ROM from the board's card; the page shows its screen and passes its link records to the board.
import { RECORD_SIZE } from "./link-frames.js";

// The game's characters, in the order of its table: the number is what the game keeps in RAM at SPECIES_ADDRESS.
export const CHARACTERS = [
  "Kinotchi", "Nokotchi", "Kuribotchi", "Ahirukutchi", "Sakuramotchi", "Memepetchi", "Youngmametchi", "Kikitchi", "Chamametchi",
  "Ichigotchi", "Mametchi", "Kuchipatchi", "Gozarutchi", "Kuromametchi", "Shimashimatchi", "Nemutchi", "Oyajitchi", "Memetchi",
  "Lovezukintchi", "Marotchi", "Furawatchi", "Maidotchi", "Makiko", "Gorippatchi", "Ojitchi", "Otokitchi", "Patchiman",
];
// The saved Tamagotchi is the 4 KB page at 0x3FE000 of the game file; its first byte is the character (the game copies it to RAM 0x84124 on "Load").
const SAVE_PAGE = 0x3fe000;
const RNG_SEED = 0x842c4;  // the game's random number seed in RAM: zero makes the next roll a visit
// The games the module can play (p_init's argument). Only Plus Color is driven all the way through a link so far.
export const GAME_PLUS_COLOR = 0, GAME_ID_L = 1, GAME_PS = 2;
// The English P's keeps its Tamagotchi's character number (an index into the game's own list of 31, see ps-characters.js) in RAM here; it is sent to the other handheld in a link,
// and the other handheld draws that character when this one visits it.
const PS_SPECIES = 0x13f2;
const PS_PATIENCE = 0x3f1a, PS_PATIENCE_FULL = 492;   // the English P's: the guest's "is the host still there" countdown (16 bits) and the value it is reloaded to
const ROM_8MB = 0x800000;
const IDL_SAVE_PAGE = 0xe000, IDL_RECORD = 0x4e4;   // the iD L (and P's) save: three copies of a 1252-byte record in one 4 KB page
const SCREEN = 128;
const SLICE_S = 0.004;      // emulated seconds per step of the run loop
const TICK_MS = 8;

// The seven system calls the module makes: clocks, stdout, nothing else.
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
      environ_sizes_get: (countPtr, sizePtr) => { view().setUint32(countPtr, 0, true); view().setUint32(sizePtr, 0, true); return 0; },
      environ_get: () => 0,
      clock_time_get: (id, precision, out) => {
        const ns = BigInt(Math.round((id === 0 ? Date.now() : performance.now()) * 1e6));
        view().setBigUint64(out, ns, true);
        return 0;
      },
      proc_exit: () => { throw new Error("the partner exited"); },
    },
  };
}

// A P's name is five letters in the game's own character set (capitals run from 0xE0, a space is 0x6C), kept three times in the save page.
export function psNameBytes(name) {
  return Uint8Array.from([...String(name).toUpperCase().replace(/[^A-Z]/g, "").padEnd(5, " ").slice(0, 5)].map((c) => (c >= "A" && c <= "Z" ? 0xe0 + c.charCodeAt(0) - 65 : 0x6c)));
}
const PS_NAME_OFFSET = 0x5f;
// The iD L keeps its own name in the record at 0x59 (the byte before it is the character), and each friend in its FRIENDS list as the same
// block (friend 1's name at 0xAC). Found 28 November on the PC: CIPT written at 0xAC shows in FRIENDS; a friend made by an earlier link with a
// pretend iD L (a copy of the board's file) carries that file's own name from 0x59. The game stores a short name centred ("  A  ").
const IDL_NAME_OFFSET = 0x59;
export function idlNameBytes(name) {
  const letters = String(name).toUpperCase().replace(/[^A-Z]/g, "").slice(0, 5);
  const left = Math.floor((5 - letters.length) / 2);
  const text = " ".repeat(left) + letters + " ".repeat(5 - left - letters.length);
  return Uint8Array.from([...text].map((c) => (c === " " ? 0x6c : 0xe0 + c.charCodeAt(0) - 65)));
}

export class Partner {
  static async create(wasmUrl = "wasm/partner.wasm") {
    let memory;
    const { instance } = await WebAssembly.instantiateStreaming(fetch(wasmUrl), wasiImports(() => memory));
    memory = instance.exports.memory;
    instance.exports._initialize();
    return new Partner(instance.exports);
  }

  constructor(exports) {
    this.x = exports;
    this.running = false;
    this.timer = null;
    this.onRecords = () => {};
    this.canvas = null;
    this.wallStart = 0;
    this.emuStart = 0;
    this.warp = 1;        // the faster clock while the link is quiet (1 = off)
    this.lastTickAt = 0;
    this.lastDraw = 0;
    this.error = null;
    this.characterPicture = null;
    this.held = 0;
    this.slices = 0;
  }

  // Sound: `context` is an AudioContext (null = silent). The game's buzzer is a square wave whose pitch and pulse width it sets; each change is
  // an event stamped with the emulated time, played here one tick behind the emulation so notes keep their lengths.
  setSound(context) {
    this.stopSound();
    if (!context) return;
    const osc = context.createOscillator(), gain = context.createGain();
    osc.type = "square";
    gain.gain.value = 0;
    osc.connect(gain).connect(context.destination);
    osc.start();
    this.sound = { context, osc, gain, base: null, emu0: 0 };
    this.toneSeen = this.x.p_tone_count();
  }

  stopSound() {
    const s = this.sound;
    if (!s) return;
    this.sound = null;
    try { s.gain.gain.cancelScheduledValues(0); s.gain.gain.value = 0; s.osc.stop(); s.osc.disconnect(); } catch { /* already stopped */ }
  }

  playTones() {
    const x = this.x, s = this.sound, count = x.p_tone_count();
    if (!s) { this.toneSeen = count; return; }
    const ring = x.p_tone_ring();
    if (count - this.toneSeen > ring) this.toneSeen = count - ring / 2;
    while (this.toneSeen !== count) {
      const i = this.toneSeen++;
      const t = x.p_tone(i, 0), hz = x.p_tone(i, 1), duty = x.p_tone(i, 2), on = x.p_tone(i, 3);
      if (this.toneSeen !== count) {   // the game re-programs the timer in steps: an event followed within a millisecond by another is a glitch, as on the board
        const next = x.p_tone(i + 1, 0);
        if (next >= t && next - t < 0.001) continue;
      }
      const now = s.context.currentTime;
      let when = s.base === null ? -1 : s.base + (t - s.emu0);
      if (when < now || when > now + 0.5) { s.base = now + 0.04; s.emu0 = t; when = s.base; }   // (re)anchor: the first note, or after a stall in the emulation
      const audible = on && hz >= 20 && hz <= 20000;
      if (audible) s.osc.frequency.setValueAtTime(hz, when);
      s.gain.gain.setValueAtTime(audible ? Math.sin(Math.PI * Math.min(Math.max(duty, 0), 1)) * 0.2 : 0, when);   // loudness is the pulse width
    }
  }

  // The elastic link clock's own report (as the board's Q prints it).
  elastic() {
    const pointer = this.x.p_elastic();
    const bytes = new Uint8Array(this.x.memory.buffer, pointer, 512);
    const end = bytes.indexOf(0);
    return new TextDecoder().decode(bytes.subarray(0, end < 0 ? 512 : end));
  }

  // One line of timing for the log: the game's own clock against the real one, and what the link is doing.
  timing() {
    const x = this.x;
    const wall = performance.now() / 1000 - this.wallStart, emu = x.p_time() - this.emuStart;
    return `partner clock ${emu.toFixed(1)} s in ${wall.toFixed(1)} s, link ${x.p_link_active()} window ${x.p_window_open()} peer ${x.p_peer_recent()}, held ${this.held} ran ${this.slices}, pc ${x.p_pc().toString(16)}, ir tx/rx ${x.p_dbg(10)}/${x.p_dbg(11)} symbols ${x.p_dbg(12)}/${x.p_dbg(13)} overflow ${x.p_dbg(14)}`;
  }

  // Loads the game from `rom` and takes it to the Link screen, waiting for the board. `species` is an index into CHARACTERS (null = keep the saved one).
  start(rom, species, game = 0, options = {}) {
    const x = this.x;
    const size = game === GAME_PLUS_COLOR ? rom.length : ROM_8MB;   // the 8 MB games are a few bytes short in some dumps: the rest reads as erased flash
    const ptr = x.p_rom_alloc(size);
    const image = new Uint8Array(x.memory.buffer, ptr, size);
    image.fill(0xff);
    image.set(rom.subarray(0, size));
    if (species != null && game === GAME_ID_L) {   // the iD L's saved Tamagotchi: its character number is the first byte of the record, kept three times
      if (rom.length < IDL_SAVE_PAGE + 0x1000) throw new Error("This game file has no saved Tamagotchi where it was expected, so the character cannot be chosen.");
      for (let copy = 0; copy < 3; copy++) image[IDL_SAVE_PAGE + copy * IDL_RECORD] = species;
    }
    if (species != null && game === GAME_PLUS_COLOR) {  // the copy in this page only: the card is not touched
      if (rom.length < SAVE_PAGE + 0x1000 || image[SAVE_PAGE] >= CHARACTERS.length) throw new Error("This game file has no saved Tamagotchi where it was expected, so the character cannot be chosen.");
      image[SAVE_PAGE] = species;
    }
    if (game === GAME_ID_L && options.name) {   // the name the board keeps this pretend Tamagotchi under in its FRIENDS list
      if (rom.length < IDL_SAVE_PAGE + 0x1000) throw new Error("This game file has no saved Tamagotchi where it was expected, so its name cannot be set.");
      const bytes = idlNameBytes(options.name);
      for (let copy = 0; copy < 3; copy++) if (image[IDL_SAVE_PAGE + copy * IDL_RECORD] !== 0xff) image.set(bytes, IDL_SAVE_PAGE + copy * IDL_RECORD + IDL_NAME_OFFSET);
    }
    if (game === GAME_PS && options.name) {   // the name this pretend Tamagotchi goes by (the host tells its friends apart by it)
      if (rom.length < IDL_SAVE_PAGE + 0x1000) throw new Error("This game file has no saved Tamagotchi where it was expected, so its name cannot be set.");
      const bytes = psNameBytes(options.name);
      for (let copy = 0; copy < 3; copy++) image.set(bytes, IDL_SAVE_PAGE + copy * IDL_RECORD + PS_NAME_OFFSET);
    }
    this.game = game;
    if (!x.p_init(game)) throw new Error("The game could not start.");
    x.p_idle(game === GAME_PS ? 1 : 0);   // P's: skip the game's idle loops as the board does (same link result, a fraction of the CPU: several friends share one page)
    // A high id: the side with the higher id is the one that learns the clock offset and tells the other, and the page can then be sure to repeat that message.
    x.p_set_link_id((0xffff0000 | (crypto.getRandomValues(new Uint32Array(1))[0] & 0xffff) | 1) >>> 0);
    this.runFor(3);
    this.press(2); this.runFor(4);          // "Load" (the first press only wakes the menu)
    this.press(2); this.runFor(game === GAME_PS ? 6 : 5);   // confirm: the saved Tamagotchi appears
    if (game === GAME_PS) { this.press(2); this.runFor(4); }  // P's asks to set the time first: B again
    this.psSpecies = game === GAME_PS && options.species != null ? options.species : null;
    this.applySpecies();
    this.characterPicture = this.picture(); // what the game shows of it, for the page when the wiki's picture is missing
    if (game !== GAME_PLUS_COLOR) return;   // iD L's STAND BY screen only lasts about ten seconds: enterLinkScreen() goes there when the board is ready
    this.enterLinkScreen(game);
  }

  // P's: the character this pretend Tamagotchi is (the game's number for it); set after the game has loaded its save, and again before a link.
  applySpecies() {
    if (this.psSpecies == null) return;
    this.x.p_poke(PS_SPECIES, this.psSpecies);
    this.runFor(0.5);
  }

  // Takes the loaded game to the screen where it waits for the other handheld.
  enterLinkScreen(game = GAME_PLUS_COLOR) {
    for (let i = 0; i < 5; i++) { this.press(1); this.runFor(0.6); }   // the Link icon
    if (game === GAME_ID_L) {
      this.press(2); this.runFor(2);        // Link: iDL / iD / Plus Color / Download
      this.press(2); this.runFor(2);        // iDL: Play / Swap item / Take photo / Propose
      this.press(2); this.runFor(1);        // Play: "STAND BY"
      return;
    }
    if (game === GAME_PS) {                 // as a guest: Link, Tama P's, Play, Go play: "STANDBY..."
      for (let i = 0; i < 4; i++) { this.press(2); this.runFor(2); }
      this.applySpecies();
      return;
    }
    this.press(2); this.runFor(2);          // Link
    this.press(2); this.runFor(3);          // Tamagotchi Color: "Waiting..."
  }

  runFor(seconds) {
    const r = this.x.p_run(seconds);
    if (r < 0) throw new Error("The game stopped: " + this.stopReason());
    return r;
  }

  press(mask, seconds = 0.4) {
    this.x.p_keys(mask);
    this.runFor(seconds);
    this.x.p_keys(0);
    this.runFor(0.6);
  }

  stopReason() {
    const bytes = new Uint8Array(this.x.memory.buffer, this.x.p_stop_reason(), 128);
    const end = bytes.indexOf(0);
    return new TextDecoder().decode(bytes.subarray(0, end < 0 ? 128 : end));
  }

  // Records from the board (a multiple of 16 bytes).
  feed(records) {
    const x = this.x;
    const count = Math.min(records.length / RECORD_SIZE, x.p_io_records());
    new Uint8Array(x.memory.buffer, x.p_io(), count * RECORD_SIZE).set(records.subarray(0, count * RECORD_SIZE));
    x.p_put_in(count);
  }

  // Runs in real time (the link holds it back when it is ahead of the board).
  go(canvas = null) {
    if (canvas) this.canvas = canvas;  // without one nothing is drawn
    // What the game sent while it was being taken to the Link screen is old news. Sent now, those records (stamped with times 30 s back)
    // would teach the board a wrong offset between the two clocks, and each side would then wait for the other until the link failed.
    while (this.x.p_take_out() > 0);
    this.running = true;
    this.toneSeen = this.x.p_tone_count();  // sounds from getting to the Link screen are old news
    this.wallStart = performance.now() / 1000;
    this.emuStart = this.x.p_time();
    this.timer = setInterval(() => this.tick(), TICK_MS);
  }

  // After the game was taken somewhere in one go while the partner was already running (a later friend joining): the emulated time is far ahead of the wall clock now.
  reanchor() {
    this.wallStart = performance.now() / 1000;
    this.emuStart = this.x.p_time();
  }

  // IR bytes of the board's that were meant for another friend and so not passed to this one: they still count as traffic that keeps its link window open.
  // Bytes were withheld from this friend: the host was talking to another friend. A real handheld hears those frames too, and the game takes any frame from the host as
  // a sign the host is still there: its patience timer (a countdown in RAM, reloaded to 492 ticks, about 7 s) starts again. Without that, the friend the host dealt with
  // first times out and shows FAILED while the others are still being dealt with (three friends), so the timer is topped up while it is partway down.
  activity(bytes) {
    if (bytes <= 0) return;
    this.x.p_activity(bytes);
    if (this.game !== GAME_PS) return;
    const timer = this.x.p_peek(PS_PATIENCE) | (this.x.p_peek(PS_PATIENCE + 1) << 8);
    if (timer > 0 && timer < PS_PATIENCE_FULL) { this.x.p_poke(PS_PATIENCE, PS_PATIENCE_FULL & 255); this.x.p_poke(PS_PATIENCE + 1, PS_PATIENCE_FULL >> 8); }
  }

  // True once the board's infrared has reached the game: the exchange has begun.
  linkStarted() { return this.x.p_dbg(11) > 0 || this.x.p_dbg(13) > 0; }

  // True while the game is in its link exchange (it closes the window a few seconds after the infrared goes quiet).
  linkBusy() { return this.x.p_window_open() !== 0; }

  // B on "Waiting..." starts the exchange, and the side that starts it is the one that visits: so the pretend Tamagotchi presses B and calls
  // on the board's. (The game's random number seed is zeroed first so that the roll is a visit.)
  startExchange() {
    if (this.game === GAME_PLUS_COLOR) for (let address = RNG_SEED; address < RNG_SEED + 4; address++) this.x.p_poke(address, 0);
    this.x.p_keys(2);
    setTimeout(() => this.x.p_keys(0), 450);
  }

  tick() {
    if (!this.running) return;
    const x = this.x;
    try {
      // Faster clock (experiment, see firmware app/emulation.cpp): while the link is quiet (its window closed) the game only waits, and its clock runs `warp` times
      // faster than the wall clock, as the board's does, so the two stay together. The moment the window opens the clock is real time again.
      const at = performance.now() / 1000;
      if (this.warp > 1 && this.lastTickAt && at - this.lastTickAt < 0.1 && x.p_window_open() === 0 && x.p_time() - this.emuStart >= at - this.wallStart - 0.05) this.wallStart -= (this.warp - 1) * (at - this.lastTickAt);
      this.lastTickAt = at;
      let guard = 0;
      while (guard++ < 400) {
        // Real time. (It used to run flat out while the link was busy, but then it raced ahead of the board by seconds.)
        const now = performance.now() / 1000;
        if (x.p_time() - this.emuStart >= now - this.wallStart) break;
        const r = x.p_run(SLICE_S);
        if (r < 0) throw new Error("The game stopped: " + this.stopReason());
        if (r === 1) {  // ahead of the board: wait for its next records, then carry on from here rather than racing to make up the time
          this.held++;
          this.wallStart = now;
          this.emuStart = x.p_time();
          break;
        }
        this.slices++;
      }
      this.playTones();
      const n = x.p_take_out();
      if (n) this.onRecords(new Uint8Array(x.memory.buffer, x.p_io(), n * RECORD_SIZE).slice());
    } catch (error) {
      this.error = error;
      this.stop();
      return;
    }
    const now = performance.now();
    if (now - this.lastDraw > 40) { this.lastDraw = now; this.draw(); }
  }

  draw() {
    if (this.canvas) this.drawTo(this.canvas);
  }

  // The game's screen as a picture (data URL).
  picture() {
    if (typeof document === "undefined") return null;  // no page (Node)
    const canvas = document.createElement("canvas");
    canvas.width = canvas.height = SCREEN;
    this.drawTo(canvas);
    return canvas.toDataURL("image/png");
  }

  drawTo(canvas) {
    const x = this.x;
    const width = x.p_lcd_width(), on = x.p_lcd_on(), flags = x.p_lcd_flags();
    const words = new Uint16Array(x.memory.buffer, x.p_lcd(), width * x.p_lcd_height());
    const ctx = canvas.getContext("2d");
    const image = ctx.createImageData(SCREEN, SCREEN);
    for (let y = 0; y < SCREEN; y++) {
      for (let xx = 0; xx < SCREEN; xx++) {
        let p = on ? words[y * width + xx] : 0;
        if (flags & 1) p = ~p & 0xffff;
        if (flags & 2) p = ((p & 31) << 11) | (p & 0x7e0) | (p >> 11);
        const o = (y * SCREEN + xx) * 4;
        image.data[o] = ((p >> 11) & 31) * 255 / 31;
        image.data[o + 1] = ((p >> 5) & 63) * 255 / 63;
        image.data[o + 2] = (p & 31) * 255 / 31;
        image.data[o + 3] = 255;
      }
    }
    ctx.putImageData(image, 0, 0);
  }

  stop() {
    this.stopSound();
    this.running = false;
    clearInterval(this.timer);
    this.timer = null;
  }
}
