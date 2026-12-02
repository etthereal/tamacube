// Links the board to the in-page partner (partner.js): takes the board to its Link screen with its keys, puts it in USB link mode, and
// passes link records between the board and the partner until stopped.
import { PollSplitter } from "./poll-split.js";
import { FrameParser, encodeFrames, RECORD_SIZE } from "./link-frames.js";

const BACKLOG_MS = 800;
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

// The handheld's 128x128 picture as RGB565 words (serial command L).
async function screenshot(link) {
  link.discardInput();
  await link.write("L");
  let header = "";
  for (;;) {
    const byte = (await link.readExact(1, 5000))[0];
    header += String.fromCharCode(byte);
    if (byte === 0x23 && /\[lcd\] \d+ \d+#$/.test(header)) break;
    if (header.length > 2000) throw new Error("The device sent no screenshot.");
  }
  const [, w, h] = header.match(/\[lcd\] (\d+) (\d+)#$/);
  const bytes = await link.readExact(w * h * 2, 8000);
  return { width: +w, height: +h, words: new Uint16Array(bytes.buffer, bytes.byteOffset, w * h) };
}

const isDark = (shot) => shot.words.every((p) => p === 0);

// A dialog box in the middle of the picture is mostly near-white (the Link menu and the "Waiting..." box).
function showsBox(shot, fraction = 0.6) {
  let white = 0, total = 0;
  for (let y = 44; y < 84; y += 4) {
    for (let x = 20; x < 108; x += 4) {
      const p = shot.words[y * shot.width + x];
      const r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
      total++;
      if (r > 27 && g > 54 && b > 27) white++;
    }
  }
  return white > total * fraction;
}

// The Link menu's pointing hand sits at the left of one of its three rows (Tamagotchi Color, Password, Special Link). Returns 0..2, or -1 if it cannot be found.
const MENU_ROWS = [39, 55, 72];
function menuRow(shot) {
  const dark = MENU_ROWS.map((centre) => {
    let n = 0;
    for (let y = centre - 7; y <= centre + 7; y++) {
      for (let x = 4; x < 24; x++) {
        const p = shot.words[y * shot.width + x];
        if (((p >> 11) & 31) < 6 && ((p >> 5) & 63) < 16 && (p & 31) < 12) n++;
      }
    }
    return n;
  });
  const best = Math.max(...dark);
  return best < 8 ? -1 : dark.indexOf(best);
}

async function press(link, key, waitMs) {
  await link.write(key);
  await sleep(waitMs);
}

// The "Waiting..." box: the white dialog with pink hearts (the Linking box has red ones, the Link menu none).
function showsWaiting(shot) {
  if (!showsBox(shot, 0.3)) return false;   // (P's "PRESS B WHEN READY!" has a lot of text in its box)
  let pink = 0;
  for (let y = 68; y < 92; y++) {
    for (let x = 20; x < 110; x++) {
      const p = shot.words[y * shot.width + x];
      const r = ((p >> 11) & 31) * 255 / 31, g = ((p >> 5) & 63) * 255 / 63, b = (p & 31) * 255 / 31;
      if (r > 230 && g > 90 && g < 170 && b > 130 && b < 220) pink++;
    }
  }
  return pink > 40;
}

// Waits, looking at the board's screen once a second, until the person has put it on Link > Tamagotchi Color > "Waiting...". The page presses
// no keys. Returns true when it is there, false if `cancelled()` says so or `timeoutMs` pass.
export async function waitForWaitingScreen(link, { cancelled, timeoutMs, onTick, steadyChecks = 1 }) {
  const end = performance.now() + timeoutMs;
  while (!cancelled() && performance.now() < end) {
    if (showsWaiting(await screenshot(link))) {
      let misses = 0;                            // make sure it is steady, not a frame passing by (P's menus have screens that look alike on the way); its hearts blink, so one miss is allowed
      for (let i = 0; i < steadyChecks && misses < (steadyChecks > 1 ? 2 : 1); i++) {
        await sleep(600);
        if (!showsWaiting(await screenshot(link))) misses++;
      }
      if (misses < (steadyChecks > 1 ? 2 : 1)) return true;
    }
    if (onTick) onTick(Math.ceil((end - performance.now()) / 1000));
    await sleep(700);
  }
  return false;
}

// Wakes the handheld, opens Link > Tamagotchi Color and leaves it at "Waiting...". Throws when it will not (a sleeping or sick Tamagotchi cannot link).
export async function boardToWaiting(link, log) {
  await press(link, "c", 700);                     // C closes any menu that is open
  if (isDark(await screenshot(link))) {            // its screen is off: the first key wakes it (and may move the menu a step too)
    await press(link, "a", 1500);
    await press(link, "c", 700);                   // so close the menu again: the Link icon is then the fifth step
  }
  for (let i = 0; i < 5; i++) await press(link, "a", 900);   // the Link icon
  await press(link, "b", 1500);                    // Link
  let menu = await screenshot(link);
  if (!showsBox(menu)) throw new Error("The device's Link menu did not open. Is its Tamagotchi asleep or sick? It must be awake and well.");
  let row = menuRow(menu);
  for (let i = 0; i < 3 && row > 0; i++) {         // the menu remembers its last row: move the hand to Tamagotchi Color (never Special Link)
    await press(link, "a", 700);
    row = menuRow(menu = await screenshot(link));
  }
  if (row > 0) throw new Error("Could not put the device's menu hand on \"Tamagotchi Color\".");
  await press(link, "b", 2500);                    // Tamagotchi Color: "Waiting..."
  if (!showsBox(await screenshot(link))) throw new Error("The device did not reach its \"Waiting...\" screen.");
  log("The device is waiting for a link.");
}

// How far ahead of the other side each may run and how long link records are held before they are played, per game (the board's GAME_CONFIGS
// rows, app/game.cpp): iD L's connect handshake is tight, Plus Color's pulse protocol is looser.
const TOLERANCES = { 0: [25000, 45000], 1: [4000, 8000], 2: [4000, 8000] };

// Presses a key on the board and checks that its screen changed (a key press now and then gets lost); presses again if not. Returns true when it did.
export async function pressUntilChanged(link, key, attempts = 3) {
  const before = await screenshot(link);
  for (let i = 0; i < attempts; i++) {
    await link.write(key);
    await sleep(1800);
    const after = await screenshot(link);
    let different = 0;
    for (let k = 0; k < after.words.length; k += 7) if (after.words[k] !== before.words[k]) different++;
    if (different > 200) return true;   // the box with its text changed, not just a pet moving
  }
  return false;
}

export async function enterBridgeMode(link, game = 0) {
  const [SLACK_US, LEAD_US] = TOLERANCES[game];
  link.discardInput();
  await link.write(`y${SLACK_US} ${LEAD_US}\n`);
  const tolerance = await link.waitForLine(/^\[link\] slack (\d+) us, lead (\d+) us/, 3000);
  if (!tolerance || Number(tolerance[2]) !== LEAD_US) throw new Error("The device did not accept the link settings. A Plus Color or iD L game must be running on it.");
  for (let attempt = 0; attempt < 2; attempt++) {  // Y toggles between Wi-Fi and USB
    await link.write("Y");
    const mode = await link.waitForLine(/^\[link\] mode (.*)$/, 3000);
    if (!mode) throw new Error("The device did not answer.");
    if (mode[1].startsWith("USB")) return;
  }
  throw new Error("Could not switch the device to USB link mode.");
}

export async function leaveBridgeMode(link) {
  try {
    await link.write("Y");
    await link.waitForLine(/^\[link\] mode/, 2000);
    await link.write("c");                          // back out of any Link screen that is still up
  } catch (e) { /* the device is gone */ }
}

// Passes records between the board and the partner until `done` resolves. Returns the counts.
// One or several pretend Tamagotchis: what the board sends goes to all of them, what each of them sends goes to the board (a star: the pretend ones do
// not hear each other, as each only needs the host).
export async function relay(link, partnerOrPartners, done, onStats, onLog, options = {}) {
  const partners = [].concat(partnerOrPartners);
  const parser = new FrameParser();
  const counts = { toPartner: 0, toBoard: 0 };
  const splitter = partners.length > 1 ? new PollSplitter(options.names) : null;
  globalThis.psSplitter = splitter;   // development: window.psSplitter.stats
  let ending = false;
  const tap = globalThis.psRecordTap;   // development: set window.psRecordTap = (who, records) => ... to watch every record (see tools/dev/partner)
  partners.forEach((partner, index) => partner.onRecords = (records) => {
    if (tap) tap("guest" + (index + 1), records);
    link.write(encodeFrames(records)).catch(() => {});
    counts.toBoard += records.length / RECORD_SIZE;
  });
  done.then(() => { ending = true; link.wake(); });
  // While the board waited on its Link screen it queued its heartbeats (500 a second) and sends them all the moment USB mode starts. They are
  // old news: fed to the partner they would teach it a wrong offset between the two clocks and the link would fail. Drop the first moment's worth.
  const liveFrom = performance.now() + BACKLOG_MS;
  while (!ending && !link.closed && !partners.some((p) => p.error)) {
    await link.waitForData(100);
    const chunk = link.takeBytes();
    if (chunk.length) {
      const { records, text } = parser.feed(chunk);
      if (records.length) {   // development: what the board's records look like (window.psRelayStats)
        const st = globalThis.psRelayStats || (globalThis.psRelayStats = { chunks: 0, records: 0, types: {}, firstMs: Math.round(performance.now()) });
        st.chunks++; st.records += records.length / RECORD_SIZE;
        for (let k = 5; k < records.length; k += RECORD_SIZE) st.types[records[k]] = (st.types[records[k]] || 0) + 1;
      }
      if (records.length && performance.now() >= liveFrom) {
        if (tap) tap("board", records);
        if (splitter) {   // several friends: each hears the polls of its own round only (see poll-split.js)
          const parts = splitter.split(records);
          partners.forEach((partner, i) => { if (parts[i].length) partner.feed(parts[i]); partner.activity(splitter.withheld[i]); });
        } else for (const partner of partners) partner.feed(records);
        counts.toPartner += records.length / RECORD_SIZE;
      }
      new TextDecoder("latin1").decode(text).split("\n").forEach((line) => {
        line = line.replace(/[^\x20-\x7e]/g, "").trim();
        if (line) onLog(line);
      });
    }
    onStats(counts);
  }
  for (const partner of partners) partner.onRecords = () => {};
  const failed = partners.find((p) => p.error);
  if (failed) throw failed.error;
  if (link.closed) throw new Error("The device was unplugged.");
  return counts;
}
