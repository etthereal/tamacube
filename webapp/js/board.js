// The board's serial commands (docs/SERIAL.md): v version, J list the card, F store a file, f send a file back, E delete a file.
import { crc32, hex32 } from "./checksums.js";

const CHUNK = 4096;
const CREDITS_IN_FLIGHT = 3;
const FIRST_VERSION_WITH_FILE_COMMANDS = "1.1.0";   // (of the numbers before Tamacube's own, see fromBeforeOwnNumbers)

export function compareVersions(a, b) {
  const x = String(a).split(".").map(Number), y = String(b).split(".").map(Number);
  for (let i = 0; i < Math.max(x.length, y.length); i++) {
    const d = (x[i] || 0) - (y[i] || 0);
    if (d) return d < 0 ? -1 : 1;
  }
  return 0;
}

// Tamacube counts its own versions from 0.9.0 (5 December 2026; 1.0.0 is the first release). Before that its builds carried Tama-emu32's
// numbers, 1.0.0 to 1.2.0. So firmware (on a device or in a release) with a number of 1 or more that was built before 6 December 2026, or
// that gives no build time (Tama-emu32 1.0.0), is from before Tamacube's own numbers and older than every one of them.
const OWN_NUMBERS_SINCE = new Date(2026, 11, 6).getTime();
const MONTHS = ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"];

// When firmware was built, in ms: "Dec  5 2026 15:07:56" (what a device says) or "2026-12-05 16:22" (a release's manifest); null: not readable.
export function builtTime(built) {
  const text = String(built || "");
  let m = text.match(/^([A-Z][a-z]{2})\s+(\d{1,2})\s+(\d{4})(?:\s+(\d{1,2}):(\d\d))?/);
  if (m && MONTHS.includes(m[1])) return new Date(Number(m[3]), MONTHS.indexOf(m[1]), Number(m[2]), Number(m[4] || 0), Number(m[5] || 0)).getTime();
  m = text.match(/^(\d{4})-(\d\d)-(\d\d)(?:[ T](\d\d):(\d\d))?/);
  if (m) return new Date(Number(m[1]), Number(m[2]) - 1, Number(m[3]), Number(m[4] || 0), Number(m[5] || 0)).getTime();
  return null;
}

// firmware: {version, built}, a Board or a release's manifest.
export function fromBeforeOwnNumbers(firmware) {
  if (!firmware || !firmware.version || compareVersions(firmware.version, "1.0.0") < 0) return false;
  const time = builtTime(firmware.built);
  return time === null || time < OWN_NUMBERS_SINCE;
}

// Which firmware is older: -1 a, 1 b, 0 the same version.
export function compareFirmware(a, b) {
  const early = fromBeforeOwnNumbers(a), other = fromBeforeOwnNumbers(b);
  if (early !== other) return early ? -1 : 1;
  return compareVersions(a.version, b.version);
}

export class Board {
  constructor(link) {
    this.link = link;
    this.version = null;
    this.built = null;        // the build time as the device says it ("Dec  5 2026 15:07:56"); null: it said none
    this.waitingForRom = false;
  }

  // Waits for the firmware to answer. Opening the port can restart the board, and a restarting board only reads its serial port once the
  // game is loaded (several seconds), so "v" is repeated and every line that arrives is looked at, not just the answer to the last one.
  async handshake(maxSeconds = 30) {
    const link = this.link;
    const versionLine = /Tama-emu32 ([\d.]+), built (.*?), (game (.*)|waiting for a ROM)/;
    return link.exclusive(async () => {
      const start = Date.now();
      let probedList = false, sawRomList = false;
      link.discardInput();
      while (Date.now() - start < maxSeconds * 1000) {
        await link.write("v\n");
        const until = Date.now() + 1200;
        while (Date.now() < until) {
          const line = await link.readLine(until - Date.now());
          if (line === null) break;
          const match = line.match(versionLine);
          if (match) {
            this.version = match[1];
            this.built = match[2];
            this.waitingForRom = match[3] === "waiting for a ROM";
            this.game = this.waitingForRom ? null : match[4];
            return true;
          }
          if (/^\[roms\] now playing/.test(line)) sawRomList = true;
          else if (line) link.onLogLine(line);
        }
        // Firmware 1.0.0 does not answer "v" while it waits for a ROM, but it does answer "J": ask once, late, so a slow start is not mistaken for that.
        if (!probedList && Date.now() - start > 12000) {
          probedList = true;
          await link.write("J\n");
        }
        if (sawRomList && Date.now() - start > 16000) {
          this.version = "1.0.0";
          this.built = null;
          this.waitingForRom = true;
          return true;
        }
      }
      return false;
    });
  }

  get canManageFiles() {
    return !!this.version && this.atLeastEarly(FIRST_VERSION_WITH_FILE_COMMANDS);
  }

  // Has this firmware what came in with `version` of the numbers before Tamacube's own (1.1.0, 1.2.0)? Every build with one of Tamacube's own has.
  atLeastEarly(version) {
    return !fromBeforeOwnNumbers(this) || compareVersions(this.version, version) >= 0;
  }

  // What the page calls this firmware: its number, or for a build from before Tamacube's own numbers (it says 1.2.0 or less) what it is.
  get versionText() {
    return fromBeforeOwnNumbers(this) ? "from before version 0.9" : this.version;
  }

  // The card as the board sees it: {nowPlaying, files: [{path, size, game}]}
  // The board mounts the card and reads every ROM's header before it prints the list (about a second), and prints the file lines after
  // another quiet moment, so this waits for the "[roms] microSD" line first and then for the board to stay quiet.
  // The board says how many games it found and then names them in one burst, faster than its USB buffer empties: firmware up to
  // 30 November lost the lines that did not fit (5 of 10 games arrived, another 7 the next time), and the page showed only those. So the
  // list is asked again until as many games as the board counted have been named; what each answer brought is kept.
  async list() {
    const link = this.link;
    return link.exclusive(async () => {
      const games = new Map();
      const families = new Map();   // the folder of /roms each game belongs in, where the firmware says (30 November on)
      const files = [];
      let nowPlaying = null, nowPlayingPath = null, answered = false, counted = null;
      for (let attempt = 0; attempt < 6; attempt++) {
        link.discardInput();
        await link.write("J\n");
        const lines = [];
        const end = Date.now() + 10000;
        while (Date.now() < end) {
          const line = await link.readLine(end - Date.now());
          if (line === null) break;
          if (line) lines.push(line);
          if (/^\[roms\] microSD/.test(line)) break;
        }
        const complete = lines.some((l) => l.startsWith("[roms] microSD"));
        if (complete) lines.push(...(await link.collectLines(attempt ? 600 : 1500, 12000)));
        for (const line of lines) {
          let m;
          if (line.startsWith("[roms]")) answered = true;
          if ((m = line.match(/^\[roms\] now playing (.*)$/))) nowPlaying = m[1];
          else if ((m = line.match(/^\[roms\] playing file (.*)$/))) nowPlayingPath = m[1];
          else if ((m = line.match(/^\[roms\] microSD: (\d+) /))) counted = Number(m[1]);
          else if ((m = line.match(/^\[roms\]\s+(\S.*?) -> (.*?)(?: \[([a-z0-9-]+)\])?$/))) games.set(m[1], { title: m[2], device: m[3] || null });
          else if ((m = line.match(/^\[family\]\s+(.+) = (.+)$/))) families.set(m[1].toLowerCase(), m[2]);
          else if ((m = line.match(/^\[card\]\s+(\S.*) (\d+)$/))) {
            if (!files.some((f) => f.path.toLowerCase() === m[1].toLowerCase())) files.push({ path: m[1], size: Number(m[2]) });
          }
        }
        if (complete && (counted === null || games.size >= counted)) break;
        if (!complete && attempt >= 1) break;   // a board that does not answer: two tries, as before
      }
      for (const [path, rom] of games) {  // a game the board recognised always shows, even if its file line never arrived
        if (!/not a ROM/i.test(rom.title) && !files.some((f) => f.path.toLowerCase() === path.toLowerCase())) files.push({ path, size: null });
      }
      files.forEach((f) => {
        const entry = [...games].find(([path]) => path.toLowerCase() === f.path.toLowerCase());
        const known = entry && !/not a ROM/i.test(entry[1].title);
        f.game = known ? entry[1].title : null;      // the name the board gives it ("iD L E"), for showing
        f.device = known ? entry[1].device : null;   // what it is (the board's emulator profile, from the file's content): "idl"
        f.family = (known && families.get(f.path.toLowerCase())) || null;   // "iD L", "ON": its folder of /roms, or null (not told)
      });
      files.sort((a, b) => a.path.localeCompare(b.path));
      return { nowPlaying, nowPlayingPath, files, answered };
    });
  }

  // Stores `data` on the card as `path`. Returns when the board's checksum matched ours.
  async upload(path, data, progress) {
    const link = this.link;
    return link.exclusive(async () => {
      link.discardInput();
      await link.write(`F${path},${data.length}\n`);
      const ready = await link.waitForLine(/^\[sdput\] (ready|.*)$/, 15000);
      if (!ready) throw new Error("The device did not answer. Is the microSD card in?");
      if (ready[1] !== "ready") throw new Error("The device said: " + ready[0].replace("[sdput] ", ""));
      for (let offset = 0; offset < data.length; offset += CHUNK) {
        await link.write(data.subarray(offset, Math.min(offset + CHUNK, data.length)));
        const ack = await link.readExact(1, 30000); // one "." per chunk: the board drops bytes if we run ahead of it
        if (ack[0] !== 0x2e) throw new Error("The device lost track of the transfer at " + offset + " bytes.");
        if (progress && (offset / CHUNK) % 16 === 0) progress(offset, data.length);
      }
      const done = await link.waitForLine(/^\[sdput\] (done|FAILED)\b.*$/, 90000);
      if (!done) throw new Error("The device never said it was finished.");
      if (done[1] !== "done") throw new Error("The device reports: " + done[0].replace("[sdput] ", ""));
      const crc = (done[0].match(/crc ([0-9a-f]+)/) || [])[1];
      const mine = hex32(crc32(data));
      if (crc !== mine) throw new Error(`Checksum mismatch (device ${crc}, file ${mine}). Try again.`);
      if (progress) progress(data.length, data.length);
    });
  }

  // Reads a file off the card. Resolves with a Uint8Array whose checksum matched the board's.
  async download(path, progress) {
    const link = this.link;
    return link.exclusive(async () => {
      link.discardInput();
      await link.write(`f${path}\n`);
      const ready = await link.waitForLine(/^\[sdget\] (ready (\d+)|.*)$/, 20000);
      if (!ready) throw new Error("The device did not answer.");
      if (!ready[2]) throw new Error("The device said: " + ready[0].replace("[sdget] ", ""));
      const size = Number(ready[2]);
      const out = new Uint8Array(size);
      const pieces = Math.ceil(size / CHUNK);
      const every = pieces > 64 ? 16 : 1;   // a small file (a save) reports every piece: every sixteenth would be its start and its end only
      let asked = 0;
      const ask = async () => { if (asked < pieces) { asked++; await link.write("n"); } };
      for (let i = 0; i < CREDITS_IN_FLIGHT; i++) await ask();
      for (let offset = 0; offset < size; offset += CHUNK) {
        const piece = await link.readExact(Math.min(CHUNK, size - offset), 15000);
        out.set(piece, offset);
        await ask();
        if (progress && (offset / CHUNK) % every === 0) progress(offset, size);
      }
      const done = await link.waitForLine(/^\[sdget\] (done|FAILED)\b.*$/, 15000);
      if (!done || done[1] !== "done") throw new Error("The device reports: " + (done ? done[0].replace("[sdget] ", "") : "no ending"));
      const crc = (done[0].match(/crc ([0-9a-f]+)/) || [])[1];
      const mine = hex32(crc32(out));
      if (crc !== mine) throw new Error(`Checksum mismatch (device ${crc}, received ${mine}). Try again.`);
      if (progress) progress(size, size);
      return out;
    });
  }

  async remove(path) {
    const link = this.link;
    return link.exclusive(async () => {
      link.discardInput();
      await link.write(`E${path}\n`);
      const reply = await link.waitForLine(/^\[sdrm\] (.*)$/, 10000);
      if (!reply) throw new Error("The device did not answer.");
      if (!/^deleted /.test(reply[1])) throw new Error("The device said: " + reply[1]);
    });
  }

  // ---- the whole card (the file browser, 25 November) ----

  // Every file and folder on the card: [{type: "dir"|"file", path, size}] (firmware 1.2.x of 25 November on: serial l).
  async listAll() {
    const link = this.link;
    return link.exclusive(async () => {
      link.discardInput();
      await link.write("l\n");
      const entries = [];
      let silent = 0;
      while (silent < 4) {
        const line = await link.readLine(5000);
        if (line === null) { silent++; continue; }
        silent = 0;
        let m;
        if (/^\[ls\] no card/.test(line)) throw new Error("The device has no microSD card in it.");
        if ((m = line.match(/^\[ls\] dir (.+)$/))) entries.push({ type: "dir", path: m[1], size: 0 });
        else if ((m = line.match(/^\[ls\] (\d+) (.+)$/))) entries.push({ type: "file", path: m[2], size: Number(m[1]) });
        else if (/^\[ls\] end:/.test(line)) return entries;
      }
      throw new Error("The device did not list its card. It may need an update: see step 1.");
    });
  }

  // Renames or moves a file or folder (serial m). Folders the new place needs are made.
  async move(from, to) {
    const link = this.link;
    return link.exclusive(async () => {
      link.discardInput();
      await link.write(`m${from},${to}\n`);
      const reply = await link.waitForLine(/^\[sdmv\] (.*)$/, 15000);
      if (!reply) throw new Error("The device did not answer.");
      if (!/^moved /.test(reply[1])) throw new Error("The device said: " + reply[1]);
    });
  }

  // Sets the board clock (RTC) to this computer's time when it is wrong or was never set (the owner, 27 November: the files the PC copies
  // over USB are dated by it). Serial t reads it and t<year> <month> <day> <hour> <minute> <second> sets it; the board keeps local time, as
  // its own Set time does. Firmware before 1.2.0 is left alone (its t may not be the clock). Returns what happened, for the log.
  async syncClock() {
    if (!this.version || !this.atLeastEarly("1.2.0")) return "firmware too old";
    const link = this.link;
    return link.exclusive(async () => {
      link.discardInput();
      await link.write("t\n");
      const read = await link.waitForLine(/^\[time\] (\d{4})-(\d\d)-(\d\d) (\d\d):(\d\d):(\d\d)\s+valid (\d)/, 4000);
      if (!read) return "no answer";
      const n = read.slice(1).map(Number);
      const board = new Date(n[0], n[1] - 1, n[2], n[3], n[4], n[5]);
      const off = Math.round((board - Date.now()) / 1000);
      if (n[6] === 1 && Math.abs(off) <= 2) return `already right (${off} s)`;
      const now = new Date();
      const pad = (v) => String(v).padStart(2, "0");
      await link.write(`t${now.getFullYear()} ${now.getMonth() + 1} ${now.getDate()} ${now.getHours()} ${now.getMinutes()} ${now.getSeconds()}\n`);
      const set = await link.waitForLine(/^\[time\] set .*: (ok|refused)/, 4000);
      const when = `${now.getFullYear()}-${pad(now.getMonth() + 1)}-${pad(now.getDate())} ${pad(now.getHours())}:${pad(now.getMinutes())}:${pad(now.getSeconds())}`;
      return set ? `set to ${when}: ${set[1]} (was ${n[6] === 1 ? off + " s off" : "never set"})` : "set sent, no answer";
    });
  }
}
