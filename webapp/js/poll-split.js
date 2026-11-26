// A P's host with several friends talks to them one at a time, and two real friends each hear only the frames meant for them: its broadcast polls come in rounds
// (byte 8 is 0xd0, 0xd2, 0xd4 ...) and every later frame names the friend it is for (the five-letter name in bytes 11-15). Pretend friends that heard everything would
// answer everything, at the same instant, and the host would receive the answers on top of each other. So each pretend friend is given only the polls of its own round
// (round i for friend i) and the frames that carry its own name; everything else (the host's other frames, heartbeats) goes to all of them.
// A frame is held back until the byte that decides who it is for has arrived (byte 8 for polls, byte 15 for the rest).
const FIRST_ROUND = 0xd0, LAST_ROUND = 0xde, RECORD_SIZE = 16, FRAME_GAP_US = 600;
const REC_HEARTBEAT = 3, HEARTBEAT_GAP_US = 1000;   // a withheld byte still tells a friend what time the board has reached, as a heartbeat (at most one per HEARTBEAT_GAP_US)

// A name in the game's character set: capitals start at 0xE0, a space is 0x6C.
export function psNameBytes(name) {
  return Uint8Array.from([...String(name).toUpperCase().replace(/[^A-Z]/g, "").padEnd(5, " ").slice(0, 5)].map((c) => (c >= "A" && c <= "Z" ? 0xe0 + c.charCodeAt(0) - 65 : 0x6c)));
}

export class PollSplitter {
  // names: the five-letter name of each friend, in friend order
  constructor(names) {
    this.names = names.map(psNameBytes);
    this.count = names.length;
    this.frame = null;     // the frame being received: { bytes, lastT, allowed, entries } (allowed: undefined while unknown, null = everybody, else a friend's index)
    this.withheld = [];    // after split(): per friend, how many of the records released were not passed to it
    this.lastGiven = 0;
    this.lastBeat = Array(names.length).fill(-Infinity);   // per friend: the board time of the last heartbeat made from a withheld byte
    this.stats = { polls: Array(8).fill(0), named: Array(8).fill(0), everybody: 0, frames: 0, firstBytes: [] };   // development: what it decided
    this.backlog = [];     // records in arrival order, each { record, entry } where entry.allowed is undefined until it is known who gets it
  }

  // records: a multiple of 16 bytes from the board. Returns one Uint8Array of records per friend.
  // Everything behind a frame whose recipient is not yet known waits for it (heartbeats included), so the friends see the board's records in their real order and
  // spacing, only a few milliseconds later.
  split(records) {
    const decide = (frame) => {
      const b = frame.bytes;
      if (b.length >= 9 && b[1] === 0xff && b[8] >= FIRST_ROUND && b[8] <= LAST_ROUND && b[8] % 2 === 0) return (b[8] - FIRST_ROUND) / 2;   // a poll: its round
      if (b.length < 16) return undefined;
      for (let i = 0; i < this.count; i++) if (this.names[i].every((value, k) => b[11 + k] === value)) return i;                              // addressed by name
      return null;
    };
    const parts = Array.from({ length: this.count }, () => []);
    for (let at = 0; at + RECORD_SIZE <= records.length; at += RECORD_SIZE) {
      const record = records.slice(at, at + RECORD_SIZE);   // a copy: held records are released on a later call, and the caller's buffer may have been reused by then
      if (record[5] !== 0) { this.backlog.push({ record, entry: { allowed: null } }); continue; }   // not an IR byte (heartbeat, offset, ...)
      const byte = record[4];
      let t = 0;
      for (let k = 7; k >= 0; k--) t = t * 256 + record[8 + k];   // microseconds on the sender's clock
      if (this.frame && t - this.frame.lastT > FRAME_GAP_US) {    // the bytes of a frame follow each other closely: a pause means it is over (an 0x03 inside the data does not end it)
        if (this.frame.allowed === undefined) for (const e of this.frame.entries) e.allowed = null;   // one that ended before it could be told apart goes to everybody
        this.frame = null;
      }
      if (byte === 2 && !this.frame) this.frame = { bytes: [], lastT: t, allowed: undefined, entries: [] };
      const frame = this.frame;
      if (!frame) { this.backlog.push({ record, entry: { allowed: null } }); continue; }
      frame.lastT = t;
      frame.bytes.push(byte);
      const entry = { allowed: frame.allowed };
      this.backlog.push({ record, entry });
      if (frame.allowed === undefined) {
        frame.entries.push(entry);
        const allowed = decide(frame);
        if (allowed !== undefined) {
          frame.allowed = allowed; for (const e of frame.entries) e.allowed = allowed; frame.entries = [];
          const st = this.stats; st.frames++;
          if (allowed === null) st.everybody++; else if (frame.bytes[1] === 0xff && frame.bytes[8] >= FIRST_ROUND && frame.bytes[8] % 2 === 0) st.polls[allowed]++; else st.named[allowed]++;
          if (st.firstBytes.length < 6) st.firstBytes.push(frame.bytes.slice(0, 20).map((b) => b.toString(16).padStart(2, "0")).join(""));
        }
      }
    }
    let released = 0;
    const held = Array(this.count).fill(0);
    for (; released < this.backlog.length && this.backlog[released].entry.allowed !== undefined; released++) {
      const { record, entry } = this.backlog[released];
      for (let i = 0; i < this.count; i++) {
        if (entry.allowed === null || entry.allowed === i) { parts[i].push(record); continue; }
        held[i]++;
        // A byte meant for another friend must not reach this one, but its time must: the board sends no heartbeats while it streams data (data records
        // carry its clock), and a friend that never hears the clock move stops, goes quiet, and the board waits for it until the link layer gives up (3 s).
        if (record[5] !== 0) continue;
        let t = 0;
        for (let k = 7; k >= 0; k--) t = t * 256 + record[8 + k];
        if (t - this.lastBeat[i] < HEARTBEAT_GAP_US) continue;
        this.lastBeat[i] = t;
        const beat = record.slice();
        beat[4] = 0; beat[5] = REC_HEARTBEAT; beat[6] = 0; beat[7] = 0;
        parts[i].push(beat);
      }
    }
    this.backlog.splice(0, released);
    this.lastGiven = released;   // records released this time: each friend's share of them is what it got, the rest was meant for others
    this.withheld = held;
    return parts.map((list) => { const out = new Uint8Array(list.length * RECORD_SIZE); list.forEach((r, i) => out.set(r, i * RECORD_SIZE)); return out; });
  }
}
