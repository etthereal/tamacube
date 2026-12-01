// The board's USB bridge mode (serial command Y) sends each link record as  A5 5A + 16 bytes  mixed in with its text output,
// and accepts the same frames back (firmware: console.cpp BRIDGE_FRAME_START, link.cpp linkxport_send).

export const RECORD_SIZE = 16;
const FRAME_SIZE = 2 + RECORD_SIZE;

export function encodeFrames(records) {
  const out = new Uint8Array((records.length / RECORD_SIZE) * FRAME_SIZE);
  for (let i = 0, o = 0; i < records.length; i += RECORD_SIZE, o += FRAME_SIZE) {
    out[o] = 0xa5;
    out[o + 1] = 0x5a;
    out.set(records.subarray(i, i + RECORD_SIZE), o + 2);
  }
  return out;
}

// Splits a byte stream into link records and everything else (the board's text). Text bytes are plain ASCII, so 0xA5 only ever starts a frame.
export class FrameParser {
  constructor() {
    this.rest = new Uint8Array(0);
  }

  // Returns {records: Uint8Array (a multiple of 16 bytes), text: Uint8Array}.
  feed(bytes) {
    const buffer = new Uint8Array(this.rest.length + bytes.length);
    buffer.set(this.rest);
    buffer.set(bytes, this.rest.length);
    const records = [];
    const text = [];
    let textStart = 0, i = 0;
    while (i < buffer.length) {
      if (buffer[i] === 0xa5) {
        if (i + 1 >= buffer.length) break; // might be the start of a frame: wait for more
        if (buffer[i + 1] === 0x5a) {
          if (i + FRAME_SIZE > buffer.length) break;
          text.push(buffer.subarray(textStart, i));
          records.push(buffer.subarray(i + 2, i + FRAME_SIZE));
          i += FRAME_SIZE;
          textStart = i;
          continue;
        }
      }
      i++;
    }
    text.push(buffer.subarray(textStart, i));
    this.rest = buffer.slice(i);
    return { records: concat(records), text: concat(text) };
  }
}

function concat(parts) {
  const out = new Uint8Array(parts.reduce((n, p) => n + p.length, 0));
  let o = 0;
  for (const p of parts) { out.set(p, o); o += p.length; }
  return out;
}
