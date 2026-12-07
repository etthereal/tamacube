// A board that is a list in memory, for trying the page without hardware: open the page with ?fake. Same methods as Board (board.js).
const TITLES = { "plus_color": ["Plus Color", "plus-color"], "ps_en": ["P's", "ps"], "idl": ["iD L E", "idl"], "meets": ["Meets", "meets"], "tamago": ["Tama-Go", "tamago"], "p1_japan": ["Classic", "e0c6"], "friends": ["Friends", "friends"] };

// A border file (borders.js): "TBDR", 480, 48, then the frame's four strips in RGB565, here stripes in two colours with a dot pattern.
function fakeBorder(n) {
  const SIZE = 480, FRAME = 48, hue = (n * 47) % 360;
  const rgb = (h, l) => { const f = (k) => { const a = 0.6 * Math.min(l, 1 - l), m = (k + h / 30) % 12; return l - a * Math.max(-1, Math.min(m - 3, 9 - m, 1)); }; return [f(0), f(8), f(4)].map((v) => Math.round(v * 255)); };
  const a = rgb(hue, 0.6), b = rgb((hue + 40) % 360, 0.35);
  const strips = [[0, 0, SIZE, FRAME], [0, SIZE - FRAME, SIZE, FRAME], [0, FRAME, FRAME, SIZE - 2 * FRAME], [SIZE - FRAME, FRAME, FRAME, SIZE - 2 * FRAME]];
  const out = new Uint8Array(8 + 2 * (2 * SIZE * FRAME + 2 * FRAME * (SIZE - 2 * FRAME)));
  out.set([0x54, 0x42, 0x44, 0x52, SIZE & 255, SIZE >> 8, FRAME, 0]);
  let o = 8;
  for (const [x0, y0, w, h] of strips) {
    for (let y = y0; y < y0 + h; y++) {
      for (let x = x0; x < x0 + w; x++) {
        const c = ((x + y) >> 4) % 2 ? a : b;
        const v = ((c[0] & 0xf8) << 8) | ((c[1] & 0xfc) << 3) | (c[2] >> 3);
        out[o++] = v & 255; out[o++] = v >> 8;
      }
    }
  }
  return out;
}

export class FakeBoard {
  constructor() {
    this.version = "0.9.0";
    this.built = "Dec  5 2026 12:00:00";
    const want = new URLSearchParams(location.search).get("fake");   // ?fake=tamago: that game is the one playing
    this.playing = want ? `/${want}.bin` : "/plus_color.bin";
    this.files = new Map();
    const add = (path, size) => this.files.set(path, size);
    for (const [name, size] of [["plus_color", 4194304], ["ps_en", 8388608], ["idl", 8388608], ["meets", 8388608], ["tamago", 655360], ["p1_japan", 12288], ["friends", 786432]]) add(`/${name}.bin`, size);
    for (const name of ["tamago", "p1_japan", "friends"]) { add(`/${name}.sav`, 7160); add(`/${name}.sav2`, 7160); }
    for (const name of ["plus_color", "ps_en", "idl", "meets", "tamago"]) add(`/${name}.prv`, 32776);
    add("/smart.bin", 16777216); add("/smart.sav", 524288); add("/pix_party.bin", 16777216); add("/pix.sav", 65536); add("/pix_v3.bin", 16777216);   // the other apps' games
    add("/backups/idl/20261125.bin", 8388608);
    add("/dlc/Games/readme.txt", 200);
    add("/overlays/README", 287088);
    add("/overlays/act-led.dtbo", 589);
    add("/kernel.img", 6291456);
    add("/roms/Meets/ON Magic.bin", 8388608);
    add("/roms/not_a_game.bin", 4096);
    add("/roms/iD L/idl.bin.sav", 8388608);   // a tamaemu save: a game's flash under another name, a game to the board (board_games.h)
    this.data = new Map();   // file contents where the page reads them back (the borders)
    const borderCount = Number(new URLSearchParams(location.search).get("borders") ?? 5);   // ?fake&borders=9: that many borders
    const names = ["Egg Yellow", "Egg Pink", "Blue Meets", "cherry blossoms", "Melon Soda", "rainbow", "Wonder Garden", "Red Hexa", "4U Classic", "Cow", "TMGCC White", "Some Purple"];
    for (let i = 0; i < borderCount; i++) {
      const path = `/borders/${i < names.length ? names[i] : `Border ${i + 1}`}.bdr`;
      this.data.set(path, fakeBorder(i));
      add(path, this.data.get(path).length);
    }
    this.kinds = new Map();   // what each game file is (the real board reads it from the file's content, not its name)
    for (const path of this.files.keys()) {
      const name = path.split("/").pop().replace(/\.bin(\.sav)?$/i, "");
      if (/\.bin(\.sav)?$/i.test(path)) this.kinds.set(path, TITLES[name] || (path.startsWith("/roms/Meets/") ? ["ON Magic", "meets"] : null));
    }
    this.folders = new Set(["/backups", "/borders", "/backups/idl", "/dlc", "/dlc/Games", "/overlays", "/roms", "/roms/iD L", "/roms/iD", "/roms/4U", "/roms/Plus Color", "/roms/P's", "/roms/Meets", "/roms/ON", "/roms/Classic", "/roms/Tama-Go", "/roms/Friends"]);
  }

  async listAll() {
    return [...this.folders].map((path) => ({ type: "dir", path, size: 0 })).concat([...this.files].map(([path, size]) => ({ type: "file", path, size })));
  }

  async list() {
    if (new URLSearchParams(location.search).has("nolist")) return { nowPlaying: null, nowPlayingPath: null, files: [], answered: false };   // ?fake&nolist: the game list never comes
    const files = [];
    for (const [path, size] of this.files) {
      const known = this.kinds.get(path) || null;
      if (/\.bin(\.sav)?$/i.test(path)) files.push({ path, size, game: known ? known[0] : null, device: known ? known[1] : null });
    }
    return { nowPlaying: this.playing.split("/").pop().replace(/\.bin$/i, ""), nowPlayingPath: this.playing, files, answered: true };
  }

  async upload(path, data, progress) {
    for (let i = 1; i <= 4; i++) { await new Promise((r) => setTimeout(r, 120)); if (progress) progress(i * data.length / 4, data.length); }
    this.files.set(path, data.length);
    this.data.set(path, data);
    if (/\.bin(\.sav)?$/i.test(path)) this.kinds.set(path, ["Plus Color", "plus-color"]);   // pretend every uploaded ROM is recognised
  }

  async download(path, progress) {
    await new Promise((r) => setTimeout(r, 300));   // (a border takes about this long on a real board)
    const data = this.data.get(path) || new Uint8Array(10);
    if (progress) progress(data.length, data.length);
    return data;
  }

  async remove(path) {
    if (path === this.playing) throw new Error("The device said: that ROM is the one running");
    if (this.files.delete(path)) { this.data.delete(path); return; }
    if (this.folders.has(path)) {
      if ([...this.files.keys(), ...this.folders].some((p) => p !== path && p.startsWith(path + "/"))) throw new Error("The device said: FAILED to delete (is it empty?) folder " + path);
      this.folders.delete(path);
      return;
    }
    throw new Error("The device said: FAILED to delete " + path);
  }

  async move(from, to) {
    if (from === this.playing) throw new Error("The device said: that ROM is the one running");
    if (this.files.has(to) || this.folders.has(to)) throw new Error("The device said: already there: " + to);
    if (this.files.has(from)) {
      this.folders.add(to.slice(0, to.lastIndexOf("/")));
      this.files.set(to, this.files.get(from));
      this.files.delete(from);
      if (this.data.has(from)) { this.data.set(to, this.data.get(from)); this.data.delete(from); }
      if (this.kinds.has(from)) { this.kinds.set(to, this.kinds.get(from)); this.kinds.delete(from); }
      return;
    }
    throw new Error("The device said: not on the card: " + from);
  }

  async close() {}
}
