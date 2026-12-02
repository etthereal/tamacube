// A Web Serial port with a byte buffer in front of it: operations ask for "the next line" or "exactly n bytes", and whatever nobody asks
// for goes to the log as text lines (the board prints status lines now and then).

const IDLE_FLUSH_MS = 200;

export class SerialLink {
  constructor(port, onLogLine) {
    this.port = port;
    this.onLogLine = onLogLine || (() => {});
    this.buffer = new Uint8Array(0);
    this.waiters = [];
    this.closed = true;
    this.busy = 0;
    this.partialLine = "";
    this.decoder = new TextDecoder("latin1");
  }

  // plain: false (the default) opens the port in the way that leaves the board alone; it throws (error.refusedWithoutReset) when the browser cannot, and the caller can
  // then ask whether to open it the plain way. plain: true is that plain open, which restarts the board.
  async open({ plain = false } = {}) {
    // On the chip's own USB a plain open raises RTS, and the chip reads RTS as "reset" (it restarts the board and the game with it). Hardware flow
    // control makes the driver handle RTS itself and leaves it alone, so connecting just looks at what is running (writes still go through: measured
    // with pyserial on COM6, CTS stays low and "v" is still answered).
    if (!plain) {
      try {
        await this.port.open({ baudRate: 115200, bufferSize: 1 << 16, flowControl: "hardware" });
      } catch (error) {
        if (error && error.name === "InvalidStateError") throw error;   // already open: not a reason to try again
        const refused = new Error("The browser could not open the device without restarting it.");
        refused.refusedWithoutReset = true;
        refused.original = error;
        throw refused;
      }
    } else {
      await this.port.open({ baudRate: 115200, bufferSize: 1 << 16 });
      try { await this.port.setSignals({ dataTerminalReady: false, requestToSend: false }); } catch (e) { /* not every adapter can */ }
    }
    this.writer = this.port.writable.getWriter();
    this.reader = this.port.readable.getReader();
    this.closed = false;
    this.pump();
    this.idleTimer = setInterval(() => this.logIdleBytes(), IDLE_FLUSH_MS);
  }

  async pump() {
    try {
      for (;;) {
        const { value, done } = await this.reader.read();
        if (done) break;
        if (value && value.length) {
          const joined = new Uint8Array(this.buffer.length + value.length);
          joined.set(this.buffer);
          joined.set(value, this.buffer.length);
          this.buffer = joined;
          this.wake();
        }
      }
    } catch (e) { /* the cable was pulled, or the port was closed */ }
    this.closed = true;
    this.wake();
    if (this.onClosed) this.onClosed();
  }

  wake() {
    const waiting = this.waiters;
    this.waiters = [];
    waiting.forEach((resolve) => resolve());
  }

  // Resolves when something arrived, the port closed, or the time is up.
  waitForData(ms) {
    return new Promise((resolve) => {
      const timer = setTimeout(resolve, ms);
      this.waiters.push(() => { clearTimeout(timer); resolve(); });
    });
  }

  logIdleBytes() {
    if (this.busy || !this.buffer.length) return;
    const text = this.partialLine + this.decoder.decode(this.buffer);
    this.buffer = new Uint8Array(0);
    const lines = text.split("\n");
    this.partialLine = lines.pop();
    lines.forEach((line) => { line = line.replace(/[^\x20-\x7e]/g, "").trim(); if (line) this.onLogLine(line); });
  }

  async write(data) {
    if (typeof data === "string") data = new TextEncoder().encode(data);
    await this.writer.write(data);
  }

  // Runs `work` with nothing else reading the port.
  async exclusive(work) {
    this.busy++;
    this.partialLine = "";
    try { return await work(); } finally { this.busy--; }
  }

  // Everything that has arrived so far, as bytes.
  takeBytes() {
    const out = this.buffer;
    this.buffer = new Uint8Array(0);
    return out;
  }

  discardInput() {
    this.buffer = new Uint8Array(0);
  }

  async readExact(count, timeoutMs) {
    const end = Date.now() + timeoutMs;
    while (this.buffer.length < count) {
      if (this.closed) throw new Error("The device was unplugged.");
      const left = end - Date.now();
      if (left <= 0) throw new Error("The device stopped answering.");
      await this.waitForData(left);
    }
    const out = this.buffer.slice(0, count);
    this.buffer = this.buffer.slice(count);
    return out;
  }

  // The next text line (without its line end); null when none arrived in time. Binary bytes after the line stay in the buffer.
  async readLine(timeoutMs) {
    const end = Date.now() + timeoutMs;
    for (;;) {
      const newline = this.buffer.indexOf(10);
      if (newline >= 0) {
        const line = this.decoder.decode(this.buffer.slice(0, newline));
        this.buffer = this.buffer.slice(newline + 1);
        return line.replace(/[^\x20-\x7e]/g, "").trim();
      }
      if (this.closed) throw new Error("The device was unplugged.");
      const left = end - Date.now();
      if (left <= 0) return null;
      await this.waitForData(left);
    }
  }

  // Reads lines until one matches; the others go to the log. Returns the match result, or null on timeout.
  async waitForLine(pattern, timeoutMs) {
    const end = Date.now() + timeoutMs;
    for (;;) {
      const left = end - Date.now();
      if (left <= 0) return null;
      const line = await this.readLine(left);
      if (line === null) return null;
      const match = line.match(pattern);
      if (match) return match;
      if (line) this.onLogLine(line);
    }
  }

  // All the lines that arrive until the board has been quiet for `quietMs` (or `maxMs` has passed).
  async collectLines(quietMs, maxMs) {
    const lines = [];
    const end = Date.now() + maxMs;
    while (Date.now() < end) {
      const line = await this.readLine(Math.min(quietMs, end - Date.now()));
      if (line === null) break;
      if (line) lines.push(line);
    }
    return lines;
  }

  async close() {
    clearInterval(this.idleTimer);
    this.closed = true;
    try { await this.reader.cancel(); } catch (e) { /* already gone */ }
    try { this.reader.releaseLock(); } catch (e) { /* ditto */ }
    try { this.writer.releaseLock(); } catch (e) { /* ditto */ }
    try { await this.port.close(); } catch (e) { /* ditto */ }
    this.wake();
  }
}
