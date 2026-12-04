#include "emulation.h"

#include <esp_cpu.h>
#include <esp_heap_caps.h>

#include "../core/idle.h"
#include "../core/linkff.h"
#include "../core/psspin.h"
#include "../core/nfcspin.h"
#include "../core/keywait.h"
#include "../core/tunewait.h"
#include "../core/recsearch.h"
#include "audio.h"
#include "battery_meter.h"
#include "boardtime.h"
#include "buttons.h"
#include "console.h"
#include "core_exports.h"
#include "display.h"
#include "dlc_menu.h"
#include "game.h"
#include "link.h"
#include "meets.h"
#include "menus.h"
#include "petting.h"
#include "romcard.h"
#include "snapshot.h"
#include "e0c6.h"
#include "tamago.h"
#include "spinwait.h"
#include "storepoint.h"

static void applyBoardTime();
static bool calendarOffBoardTime();

// ==== timing constants ================================================================================================

constexpr uint64_t SLICE_US = 8000;         // the emulation runs in slices of at most this much wall time
constexpr uint32_t TICK_CYCLES = 1024;      // CPU cycles between peripheral ticks
constexpr uint32_t TICK_CYCLES_LINK = 256;  // ... while an IR link moves data (the bit timing breaks at 1024)
constexpr int STEPS_PER_TIME_CHECK = 64;
constexpr double RESYNC_LAG_S = 0.5;        // further behind than this: drop the lag
constexpr double LINK_RESYNC_LAG_S = 0.06;  // ... or this far while a link window is open but no data moves
constexpr uint64_t INPUT_POLL_US = 12000;
constexpr uint64_t RENDER_INTERVAL_US = 33000;
constexpr uint64_t PUSH_WAIT_SLICE_US = 2000;  // the game's turns while the rest of a pass waits for the panel
constexpr uint32_t ROM_WRITE_QUIET_MS =
    2000;  // game saves go to the card once its flash writes have been quiet this long
constexpr uint32_t SNAPSHOT_INTERVAL_MS = 300000;
constexpr uint32_t STATS_INTERVAL_MS = 5000;
constexpr uint32_t RADIO_IDLE_OFF_MS = 45000;  // radio off once the game has been out of the IR code this long
constexpr uint32_t ATTENTION_WAKE_GAP_MS = 20000;
constexpr uint32_t ATTENTION_SELF_WAKE_MS = 1500;  // how long a call may play before we press C to light the screen

// ==== state ===========================================================================================================

static IdleDet idleDetector;
static uint64_t stepsRun = 0, tickUs = 0, emuUs = 0, inputUs = 0, renderUs = 0, maxLoopGapUs = 0;
static uint64_t fastForwards = 0, linkHolds = 0;
static uint32_t renderMaxUs = 0;
static uint32_t queuedCall = 0, queuedCallArgument = 0;
static bool linkTrace = false;

// ==== diagnostics: sampled program counters ==========================================================================

static uint32_t pcBucket[128], pcCount[128];
static int pcBuckets = 0;

static void samplePc() {
  const uint32_t bucket = E->pc & ~0xFu;
  int k = 0;
  for (; k < pcBuckets; k++) {
    if (pcBucket[k] == bucket) {
      pcCount[k]++;
      break;
    }
  }
  if (k == pcBuckets && pcBuckets < 128) {
    pcBucket[pcBuckets] = bucket;
    pcCount[pcBuckets++] = 1;
  }
}

// The busiest code in the last window, with a disassembly.
static void printHotCode() {
  uint32_t total = 0;
  for (int k = 0; k < pcBuckets; k++)
    total += pcCount[k];
  for (int rank = 0; rank < 4 && total > 200; rank++) {
    int best = -1;
    uint32_t bestCount = 0;
    for (int k = 0; k < pcBuckets; k++) {
      if (pcCount[k] > bestCount) {
        bestCount = pcCount[k];
        best = k;
      }
    }
    if (best < 0 || bestCount * 20 < total)
      break;
    char text[96];
    disasm_one(E, pcBucket[best], text, sizeof text);
    Serial.printf("   hot %08x %3u%%  %s\n", (unsigned)pcBucket[best], (unsigned)(100 * bestCount / total), text);
    pcCount[best] = 0;
  }
  pcBuckets = 0;
}

// ==== the link window =================================================================================================
// While two handhelds exchange data over the board link, their emulated clocks have to stay close together.

struct LinkWindow {
  bool fast;                  // IR data is moving: tick often and use the fast paths
  bool open;                  // a link session is active: the clocks are coupled
  double irEventAt = -100.0;  // emulated time of the last IR pulse / byte
  uint64_t irEventsSeen = 0;
  bool initialised = false, wasOpen = false;
};
static LinkWindow lw;

// A stall: emulated time stood still for a while (a hold or a freeze), recorded for the 'Q' report.
struct Stall {
  uint32_t wallMs, durationMs, pc;
  float emu;
  uint16_t holds;
  int16_t aheadMs, heardMs;
  uint8_t window;
};
static Stall stalls[32];
static uint32_t stallCount = 0;

static void updateLinkWindow(double *wall, bool *resync) {
  const uint64_t events = E->irg_tx_events + E->irg_rx_events + E->ir_tx_symbols + E->ir_rx_symbols;
  if (!lw.initialised) {  // a saved game carries old event counts: not an exchange
    lw.initialised = true;
    lw.irEventsSeen = events;
  }
  if (events != lw.irEventsSeen) {
    lw.irEventsSeen = events;
    lw.irEventAt = E->emu_secs;
  }
  // The iD L's byte-wise UART IR has no connect-driver PC range: its register writes stand in for "game is in the IR code".
  const double codeAt = E->dev.ir_gpio ? irg_code_at : E->ir_active_at;
  const double now = E->emu_secs;
  lw.fast = E->dev.ir_gpio && E->link && E->ir_active_at > 0.0 && now - E->ir_active_at < 3.0 &&
            (link_data_pending(E->link) || E->irg_tx_burst || E->irg_rx_have ||
             (now - lw.irEventAt < 1.0 && now - codeAt < 0.3));
  // Coupled while IR pulses are moving (+4 s), or while the game sits in the IR code waiting for a link to start. Right
  // after an exchange the game re-enters the IR code at the end of the contest; coupling then held the loser to the
  // winner's slow money animation, so for 45 s after the last pulse the IR-code rule is ignored.
  lw.open = E->link && ((now - lw.irEventAt < 4.0) || (now - codeAt < 4.0 && now - lw.irEventAt > 45.0));
  link_hb_enable = lw.open;
  if (lw.wasOpen && !lw.open && E->link)
    link_window_end(E->link);
  lw.wasOpen = lw.open;
  // After the slow part of a link the emulator is up to 0.4 s behind; catching that up ran the game (and its sound) at
  // 1.5-2x. Between exchanges (no IR moving) drop the lag instead of racing it.
  if (lw.open && !lw.fast && now < *wall - LINK_RESYNC_LAG_S)
    *resync = true;
}

static void applyLinkTolerances() {
  const GameConfig &gc = GAME_CONFIGS[game.configRow];
  const bool bulk = E->emu_secs - ir_data_emu < 2.0;  // a bulk data exchange is running: relaxed link timing
  link_slack_us = bulk ? gc.linkSlackDataUs : gc.linkSlackUs;
  link_lead_us = bulk ? gc.linkLeadDataUs : gc.linkLeadUs;
}

// The radio is off once the game has been out of the IR code for a while (the contest re-enters it about 19 s after the
// exchange, so a shorter delay would cause a restart hitch mid-game).
static void stopRadioWhenIdle(uint32_t ms) {
  static uint32_t idleSince = 0;
  const bool wanted = (E->ir_active_at > 0.0 && E->emu_secs - E->ir_active_at < 5.0) || linkTrafficPending() ||
                      (E->link && link_data_pending(E->link));
  if (wanted)
    idleSince = 0;
  else if (!idleSince)
    idleSince = ms;
  if (linkRadioUp() && idleSince && ms - idleSince > RADIO_IDLE_OFF_MS)
    linkRadioStop();
}

// '+': a link timeline every 250 ms while a session is open.
static void traceLink(uint32_t ms) {
  static uint32_t last = 0;
  static uint64_t holds = 0, out = 0, in = 0, irTx = 0, irRx = 0, tickAtLast = 0;
  static double emu = 0;
  if (!linkTrace || !E->link || ms - last < 250 || !(lw.open || ms - last < 2000))
    return;
  long long ahead = 0, heardAgo = 0;
  int frozen = 0;
  link_ahead_dbg(E->link, &ahead, &heardAgo, &frozen);
  const LinkCounters lc = linkCounters();
  Serial.printf(
      "[lk] %lu emu+%.3f win=%d ahead=%lldms%s heard=%lldms holds+%lu out+%lu in+%lu irtx+%lu irrx+%lu fail=%lu\n",
      (unsigned long)ms, E->emu_secs - emu, lw.open, ahead / 1000, frozen ? "" : "(learning)", heardAgo / 1000,
      (unsigned long)(linkHolds - holds), (unsigned long)(lc.recordsOut - out), (unsigned long)(lc.recordsIn - in),
      (unsigned long)(E->irg_tx_events - irTx), (unsigned long)(E->irg_rx_events - irRx),
      (unsigned long)lc.framesFailed);
  const float window = (float)(ms - last) * 2400.0f;  // CPU cycles (240 MHz) per 1% of the window
  Serial.printf(
      "[lkp] %%cpu: rx_pending %.0f (n%lu) net_pump %.0f (n%lu) should_wait %.0f (n%lu) linkff %.0f cpu_step %.0f "
      "(n%lu, %.1fus each) tick %.0f\n",
      lkprof_cyc[0] / window, (unsigned long)lkprof_n[0], lkprof_cyc[1] / window, (unsigned long)lkprof_n[1],
      lkprof_cyc[2] / window, (unsigned long)lkprof_n[2], lkprof_cyc[3] / window, lkprof_cyc[4] / window,
      (unsigned long)lkprof_n[4], lkprof_n[4] ? lkprof_cyc[4] / 240.0f / lkprof_n[4] : 0.0f,
      (float)(tickUs - tickAtLast) / ((ms - last) * 10.0f));
  for (int k = 0; k < 6; k++) {
    lkprof_cyc[k] = 0;
    lkprof_n[k] = 0;
  }
  tickAtLast = tickUs;
  last = ms;
  holds = linkHolds;
  out = lc.recordsOut;
  in = lc.recordsIn;
  irTx = E->irg_tx_events;
  irRx = E->irg_rx_events;
  emu = E->emu_secs;
}

static void recordStalls(uint32_t ms) {
  static double lastEmu = 0;
  static uint32_t lastMs = 0, holdsAtLast = 0;
  if (E->emu_secs == lastEmu)
    return;
  if (lastMs && ms - lastMs > 150 && stallCount < 1000000 && E->link && E->ir_active_at > 0.0 &&
      E->emu_secs - E->ir_active_at < 90.0) {
    Stall &s = stalls[stallCount++ & 31];
    long long ahead = 0, heardAgo = 0;
    int frozen = 0;
    link_ahead_dbg(E->link, &ahead, &heardAgo, &frozen);
    s.pc = E->pc;
    s.wallMs = ms;
    s.durationMs = ms - lastMs;
    s.emu = (float)E->emu_secs;
    s.window = lw.open;
    s.holds = (uint16_t)(linkHolds - holdsAtLast > 65535 ? 65535 : linkHolds - holdsAtLast);
    s.aheadMs = (int16_t)(ahead / 1000);
    s.heardMs = (int16_t)(heardAgo > 32000000 ? 32000 : heardAgo / 1000);
  }
  lastEmu = E->emu_secs;
  lastMs = ms;
  holdsAtLast = (uint32_t)linkHolds;
}

// ==== running the CPU =================================================================================================

static bool linkShouldHold() {
  if (lw.open && link_should_wait(E->link)) {
    linkHolds++;
    return true;
  }
  return false;
}

// ---- Screen "always on": the game's own idle timer ---------------------------------------------------------------------------------
// Clearing the device row's sleep flag every tick (below) keeps the 4U, 4U+, Plus Color and Hexagontchi awake, but not the iD, iD
// Melody, iD L, 15th, Spacey and P's: there the flag is the sleep STATE, and by the tick it is cleared the game has already gone on to
// switch its LCD off (PC run of the board's core, 23 November: LCD off 40 to 48 s after the last key with the setting on, and the panel,
// kept lit by the setting, showed a still picture until a key). What sends them to sleep is the same few instructions in every one of
// these firmwares, run once a second: a byte counts up, and above 30 the sleep state is set (cmp %r4,30 / jrule / ld.w %r5,2 / ld.b
// [flag],%r5 ... add %r4,1 / ld.b [timer],%r4; the flag it writes is the device row's sleep_flag in all ten ROMs). Holding that byte at
// 0, as a key press does, keeps the game awake: ten minutes on the PC for each, the room animating on. The addresses were read from
// that code in each ROM and are listed by reset vector, so a build that is not listed keeps the old behaviour and nothing is written
// to an address that was not checked. (The iD v43 dump was not at hand.)
struct IdleTimer {
  uint32_t resetVector, address;
};
static const IdleTimer IDLE_TIMERS[] = {
    {0x024FDFE6u, 0x00001455u},  // P's
    {0x024CAA72u, 0x000840E1u},  // iD L E
    {0x024CA8FEu, 0x000840E1u},  // iD L (Japanese): the same check at the same addresses; on the PC only seen on its clock-set screen
    {0x024BD18Au, 0x000840E1u},  // iD L 15th
    {0x024C14F6u, 0x000840E1u},  // Spacey
    {0x00C907FAu, 0x0008406Du},  // iD
    {0x00C939EAu, 0x0008406Du},  // iD Melody
};
static uint32_t idleTimerAddress() {
  static int forProfile = -2;
  static uint32_t address = 0;
  if (forProfile != game.profile) {
    forProfile = game.profile;
    address = 0;
    for (const IdleTimer &t : IDLE_TIMERS) {
      if (game.profile >= 0 && ROM_PROFILES[game.profile].resetVector == t.resetVector)
        address = t.address;
    }
  }
  return address;
}

// One peripheral tick: timers, RTC, keys, idle detection, polling-loop skipping.
static void tickPeripherals(bool *hold) {
  const uint64_t t = esp_timer_get_time();
  periph_tick(E, (uint32_t)(E->cycles - E->last_tick));
  E->last_tick = E->cycles;
  periph_buttons(E, buttonsForGame());  // latched taps are held for at least one tick
  if (game.isIdlFamily)
    idle_tick(E, &idleDetector);
  // Screen "always on": the firmware never gets to its idle sleep (like the desktop emulator's --stay-awake).
  if (E->stay_awake && E->dev.has_sleep_flag)
    E->a0ram[E->dev.sleep_flag - E->dev.a0ram_base] = 0;
  if (E->stay_awake && idleTimerAddress())
    mem_write8(E, idleTimerAddress(), 0);
  if (!(game.isIdlFamily && idleDetector.mode))
    spinwaitSkip(lw.fast);
  if (linkShouldHold())
    *hold = true;
  tickUs += esp_timer_get_time() - t;
}

// While its reader listens (a TOUCH screen, a bingo or gashapon card, a store point) the 4U polls its NFC chip non-stop at 30 MHz: 23 million
// instructions a second on the toy, about 60 times what can be interpreted here. Until 24 November each instruction of that driver counted
// for 63 more cycles of emulated time, which got those screens from 2% to about 15% of real time but made every call into the driver last 45
// times as long as on the toy (and had to be left off while a sound played). Now the driver runs in its own time and what it spins in is
// skipped: the wait for each answer of the chip, the polling rounds that change nothing, and its delay loops (core/nfcspin.h).
constexpr uint32_t NFC_DRIVER_4UP = 0x0252C400, NFC_DRIVER_4U = 0x024F4250;
static void *nfcSpinMemory = nullptr;

// The record search of the P's and the 4U: 150 / 100 records of 100 bytes in the flash, about 18 instructions each, looked through all the
// time (the P's 20 times a second in its room, 137 times a second with an egg waiting). It was three quarters of what ran during the 4U's
// attention call, which then played 30% slow, and 75% of the P's egg screen. The P's attention call played 1.6 times slow for the same
// reason (30 November: the game wakes itself for the call and searches 0.47 M instructions a second for over a second, the board
// manages 0.3, and the sound follows the game's clock). The records that change nothing are passed natively, cycle for cycle what the
// game's code takes (core/recsearch.h).
constexpr uint32_t RECORD_SEARCH_LO = 0x02400000, RECORD_SEARCH_HI = 0x02430000;  // where both games have it

static void findRecordSearch() {
  const bool oneCycleTiming = GAME_CONFIGS[game.configRow].timing[0] == 0;
  if (E->dev.rom_base <= RECORD_SEARCH_LO && RECORD_SEARCH_HI <= E->dev.rom_base + E->dev.rom_size &&
      recsearch_init(E, RECORD_SEARCH_LO, RECORD_SEARCH_HI, oneCycleTiming))
    Serial.printf("[emu] record search at %08x (r%d, r%d, r%d)\n", (unsigned)recsearch.pc, recsearch.ptr, recsearch.res, recsearch.idx);
  else
    recsearch.pc = 1;  // an address no code runs from
}

void emulationCycleRecordSearch() {
  recsearch.mode = recsearch.mode == 1 ? 2 : recsearch.mode == 2 ? 0 : 1;
  recsearch.verify.active = 0;
  recsearch.ok = recsearch.bad = recsearch.cycles_off = 0;
  recsearch.verify_cycles = recsearch.verify_entries = 0;
  Serial.printf("[emu] record search: %s\n", recsearch.mode == 1 ? "native" : recsearch.mode == 2 ? "verify" : "off");
}

// ---- the firmware's flash writes, done in one step -------------------------------------------------------------------------------
// The iD / iD L / P's / 4U firmware writes its flash through a routine it copies into RAM: one halfword per call, the command sequence, then
// polling the chip until it is done (about 30 instructions a word). A block routine next to it rewrites whole 64 KB blocks that way when a room or
// an item is bought: 64 K words, seconds of frozen game here and a held note. These do the same here at once: the program (bits only go from 1
// to 0) and the routine's answer, 0 = written. Anything that would fail on the real chip is left to the real code, which then reports it.
constexpr uint16_t FLASH_ONE_CODE[] = {  // program_halfword(r6 address, r7 value, r8 chip base): every ROM of the family has it
    0x0203, 0x2E60, 0x2E82, 0xAD71, 0xC3FF, 0x6BF1, 0x1941, 0x6C03, 0x2C64, 0xAD46, 0xC3FF, 0x6BF6, 0x1906, 0x2A16, 0x193A, 0x2E34,
    0x1F38, 0x6C14, 0xC003, 0x6F04, 0x3884, 0x2E06, 0x1D55, 0x2E17, 0xC002, 0x6C07, 0x2E15, 0x3275, 0xC003, 0x6F08, 0xC001, 0xDD08,
    0x6FF9, 0x2C04, 0xAD46, 0x2E64, 0x3274, 0x2A45, 0x1B10, 0x2E64, 0x2C04, 0xAD46, 0x2A61, 0x191D, 0x2E34, 0x6C13, 0x3828, 0x6C04,
    0x2E95, 0x6014, 0x2A54, 0x0EFE, 0x1F14, 0x2E34, 0xC000, 0x7204, 0x6804, 0x18E8, 0x2C04, 0xC002, 0x7004, 0x2A45, 0x18E3, 0x6C23,
    0x3828, 0x6C04, 0x2E95, 0x6014, 0x2A54, 0x0FFF, 0x6014, 0x2E34, 0x0243, 0x0640};
// program_block(r6 source, r7 address, r8 halfwords, r9 1 = the same source word), as in the iD L 15th. Every game of the family has it, with
// two things of its own (see blockCodeAt): the address of a counter, and the flash chip's base (the iD and iD Melody have theirs at 0xC00000).
constexpr uint16_t FLASH_BLOCK_CODE[] = {
    0x0203, 0x6C0A, 0x2AA8, 0x195B, 0x2E91, 0xC001, 0xC11C, 0x6D83, 0xC040, 0xC02A, 0x6EA2, 0x2C6D, 0xC3FF, 0x6BFD, 0x1A05, 0x3034,
    0x6014, 0x3C34, 0x1E43, 0xC003, 0x6F05, 0xC040, 0xC000, 0x6C04, 0x3845, 0xC002, 0x6EA4, 0x3824, 0xC001, 0x6D55, 0xC040, 0xC015,
    0x6D44, 0x3845, 0xC002, 0x6E04, 0x3824, 0x387D, 0xC002, 0x6C0C, 0x2EDB, 0x32CB, 0xC040, 0xC000, 0x6C09, 0xC003, 0x6F0E, 0xC001,
    0xDD08, 0x6FF0, 0x2C74, 0xAD45, 0x2E54, 0x32C4, 0x2A4B, 0x1B0E, 0x2E54, 0x2C74, 0xAD45, 0x2A5D, 0x1819, 0x6C1A, 0x389E, 0x6C04,
    0x2E05, 0x6014, 0x2A54, 0x0EFE, 0x1E11, 0xC000, 0x7204, 0x6804, 0x18EA, 0x2C74, 0xC002, 0x7004, 0x2A4B, 0x18E5, 0x6C2A, 0x389E,
    0x6C04, 0x2E05, 0x6014, 0x2A54, 0x0EFE, 0x680A, 0x1B08, 0x6811, 0x1802, 0x6026, 0x6418, 0x6808, 0x1BAF, 0x6027, 0x2EA4, 0x0243,
    0x0640};
constexpr int BLOCK_COUNTER_AT = 5;  // ext, ext, ld.w %r3: the address where the routine counts the 0xFFFF source words it leaves out
constexpr int BLOCK_CHIP_AT[] = {8, 21, 30, 42};  // ext: the flash chip's base, bits 19 and up, for the chip's command addresses
constexpr uint32_t FLASH_WORD_CYCLES = 300;       // what the chip's programming took, about 10 us
constexpr uint32_t FLASH_FIND_EVERY_MS = 2000;    // the routines arrive in RAM some time after a cold start
constexpr uint32_t FLASH_BLOCK_TRIES = 15;
static uint32_t flashOnePc = 1, flashBlockPc = 1;  // an address no code runs from until found
static uint32_t flashSkippedWords = 0;              // the block routine's counter, read from its code
static int flashMode = 1;                          // 0 off, 1 on, 2 verify: the real code runs and the flash is compared
static uint32_t flashWords = 0, flashCalls = 0, flashOk = 0, flashBad = 0;
static struct { bool active; uint32_t ret, sp, r4, address, words, hash; } flashVerify;

static bool ramHasCode(uint32_t at, const uint16_t *code, int words) {
  for (int k = 0; k < words; k++) {
    if (mem_read16(E, at + 2 * k) != code[k])
      return false;
  }
  return true;
}

// The block routine at `at`, the same as FLASH_BLOCK_CODE but for its counter's address and the chip's base, which must be this game's ROM.
// Its counter goes to *counter.
static bool blockCodeAt(uint32_t at, uint32_t *counter) {
  const uint16_t chip = (uint16_t)(0xC000 | (E->dev.rom_base >> 19));
  for (int k = 0, chips = 0; k < (int)(sizeof FLASH_BLOCK_CODE / 2); k++) {
    if (k >= BLOCK_COUNTER_AT && k < BLOCK_COUNTER_AT + 3)
      continue;
    const bool chipWord = chips < 4 && k == BLOCK_CHIP_AT[chips];
    chips += chipWord;
    if (mem_read16(E, at + 2 * k) != (chipWord ? chip : FLASH_BLOCK_CODE[k]))
      return false;
  }
  const uint32_t c = at + 2 * BLOCK_COUNTER_AT;
  const uint16_t ext1 = mem_read16(E, c), ext2 = mem_read16(E, c + 2), ld = mem_read16(E, c + 4);
  if ((ext1 & 0xE000) != 0xC000 || (ext2 & 0xE000) != 0xC000 || (ld & 0xFC0F) != 0x6C03)  // ext, ext, ld.w %r3, imm6
    return false;
  const uint32_t a = (uint32_t)(ext1 & 0x1FFF) << 19 | (uint32_t)(ext2 & 0x1FFF) << 6 | (ld >> 4 & 0x3F);
  if ((a & 3) || a - E->dev.dstram_base + 4 > E->dev.dstram_size)  // 0x84458 to 0x84728 in the ROMs seen
    return false;
  *counter = a;
  return true;
}

static uint32_t findRamCode(const uint16_t *code, int words) {
  for (uint32_t a = E->dev.a0ram_base; a + 2 * words <= E->dev.a0ram_base + E->dev.a0ram_size; a += 2) {
    if (mem_read16(E, a) == code[0] && (code == FLASH_BLOCK_CODE ? blockCodeAt(a, &flashSkippedWords) : ramHasCode(a, code, words)))
      return a;
  }
  return 1;
}

static void findFlashRoutines(uint32_t ms) {
  static uint32_t lastMs = 0, tries = 0;
  if (!game.isIdlFamily || (flashOnePc != 1 && (flashBlockPc != 1 || tries > FLASH_BLOCK_TRIES)) || (lastMs && ms - lastMs < FLASH_FIND_EVERY_MS))
    return;
  lastMs = ms;
  if (flashOnePc != 1)
    tries++;  // the two arrive together: a game without the block routine stops looking for it after a while
  if (flashOnePc == 1 && (flashOnePc = findRamCode(FLASH_ONE_CODE, sizeof FLASH_ONE_CODE / 2)) != 1)
    Serial.printf("[emu] flash write routine at %06x\n", (unsigned)flashOnePc);
  if (flashBlockPc == 1 && (flashBlockPc = findRamCode(FLASH_BLOCK_CODE, sizeof FLASH_BLOCK_CODE / 2)) != 1)
    Serial.printf("[emu] flash block routine at %06x, its counter at %06x\n", (unsigned)flashBlockPc, (unsigned)flashSkippedWords);
}

static uint16_t flashWord(uint32_t address) {
  const uint8_t *p = rom_ptr(E, address - E->dev.rom_base);
  return (uint16_t)(p[0] | p[1] << 8);
}

static bool flashProgram(uint32_t address, uint16_t value) {
  uint8_t *lo = rom_wptr(E, address - E->dev.rom_base), *hi = rom_wptr(E, address - E->dev.rom_base + 1);
  if (!lo || !hi)
    return false;
  *lo &= (uint8_t)value;
  *hi &= (uint8_t)(value >> 8);
  E->flash_dirty = true;
  E->flash_programs++;
  E->flash_state = 0;
  E->cycles += FLASH_WORD_CYCLES;
  flashWords++;
  return true;
}

static uint32_t flashHash(uint32_t address, uint32_t words) {
  uint32_t h = 2166136261u;
  for (uint32_t k = 0; k < words; k++)
    h = (h ^ flashWord(address + 2 * k)) * 16777619u;
  return h;
}

// What the routine at pc will answer and leave in the flash; false when it is not one of them or would fail.
static bool flashPredict(uint32_t pc, uint32_t *r4, uint32_t *address, uint32_t *words, uint32_t *hash) {
  const uint32_t romEnd = E->dev.rom_base + E->dev.rom_size;
  if (pc == flashOnePc) {
    const uint32_t a = E->r[6];
    const uint16_t v = (uint16_t)E->r[7];
    if ((a & 1) || a < E->dev.rom_base || a + 2 > romEnd || !ramHasCode(pc, FLASH_ONE_CODE, sizeof FLASH_ONE_CODE / 2))
      return false;
    const uint16_t now = flashWord(a);
    *r4 = v == 0xFFFF || now == v || now == 0xFFFF ? 0 : 1;  // an erased word takes any value; a different one cannot be written
    *address = a;
    *words = 1;
    *hash = (2166136261u ^ (uint32_t)(v == 0xFFFF ? now : now == 0xFFFF ? v : now)) * 16777619u;
    return true;
  }
  const uint32_t src = E->r[6], a = E->r[7], n = E->r[8];
  uint32_t counter;
  if ((a & 1) || a < E->dev.rom_base || a + 2 * n > romEnd || n > 0x10000 || !blockCodeAt(pc, &counter) || counter != flashSkippedWords)
    return false;
  uint32_t h = 2166136261u;
  for (uint32_t k = 0; k < n; k++) {
    const uint16_t v = mem_read16(E, src + (E->r[9] == 1 ? 0 : 2 * k)), now = flashWord(a + 2 * k);
    if (v != 0xFFFF && (now & v) != v)
      return false;  // bits would have to go from 0 to 1: the real routine reports the failure
    h = (h ^ (uint32_t)(v == 0xFFFF ? now : (uint16_t)(now & v))) * 16777619u;
  }
  *r4 = 0;
  *address = a;
  *words = n;
  *hash = h;
  return true;
}

// ---- the game's own loops around the halfword routine ------------------------------------------------------------------------
// The IDLE saves an item without the block routine: it copies a 64 KB block out to a spare block, erases it and copies it back, a
// call to the halfword routine per halfword: 32 K passes of the game's own loop each way, seconds of frozen game here and a held note. At the
// loop's head these passes are done at once, all but the last: the real code does that one (or one that would fail) and leaves every
// register as it would. The loops are found from the return address of a call to the halfword routine.
enum LoopKind : uint8_t { LOOP_COPY_OUT, LOOP_COPY_BACK, LOOP_WRITE };
struct LoopShape {
  LoopKind kind;
  const uint16_t *code;
  uint8_t words, head, ret, table;  // table: the 3-word load of the game's block table (0 = none)
  uint8_t bases[3];                 // 3-word loads of the flash chip's base (0 = none)
};
// From the IDLE: 0x024dd116, 0x024dd18a and 0x024dd41e. ext words and the call's offset (low byte) may differ between games.
constexpr uint16_t LOOP_COPY_OUT_CODE[] = {  // r0 offset in the chip, r1 destination, r2 block number x4, r3 the chip's base
    0xc040, 0xc000, 0x6c03, 0x8c22, 0x2e04, 0x2234, 0x2c47, 0x2e16, 0xdfb0, 0xd91c, 0x1d80, 0x2e38,
    0x6804, 0x1b0b, 0x2e24, 0x6020, 0xc049, 0xdbe3, 0x6e85, 0x2254, 0x3044, 0x2a40, 0x15ee, 0x6021};
constexpr uint16_t LOOP_COPY_BACK_CODE[] = {  // r0 offset, r1 block number x4, r2 source, r3 and [sp] the part left out
    0x8c21, 0x2e05, 0xc040, 0xc000, 0x6005, 0x2a35, 0x1506, 0x2e34, 0x5006, 0x2264, 0x2a45, 0x140e,
    0x2e06, 0xc040, 0xc000, 0x6006, 0x2c27, 0xc040, 0xc000, 0x6c08, 0xdfb0, 0xd91c, 0x1c3a, 0x6804,
    0x1a0b, 0x6020, 0x2e14, 0xc049, 0xdbe3, 0x6e85, 0x2254, 0x3044, 0x2a40, 0x15e0, 0x6022};
constexpr uint16_t LOOP_WRITE_CODE[] = {  // r0 destination, r1 source, r2 the end
    0x2e20, 0x2e42, 0x2c17, 0xc040, 0xc000, 0x6c08, 0xdfb0, 0xd91a, 0x1dfe, 0x2e06, 0x6804, 0x1a05, 0x6020, 0x2a20, 0x15f4, 0x6021};
constexpr LoopShape LOOP_SHAPES[] = {
    {LOOP_COPY_OUT, LOOP_COPY_OUT_CODE, sizeof LOOP_COPY_OUT_CODE / 2, 4, 12, 16, {0, 0, 0}},
    {LOOP_COPY_BACK, LOOP_COPY_BACK_CODE, sizeof LOOP_COPY_BACK_CODE / 2, 1, 23, 27, {2, 13, 17}},
    {LOOP_WRITE, LOOP_WRITE_CODE, sizeof LOOP_WRITE_CODE / 2, 2, 10, 0, {3, 0, 0}},
};
constexpr uint32_t LOOP_PASS_CYCLES = 60;  // the loop's own instructions and the routine's, when nothing is programmed
constexpr int MAX_LOOPS = 4, MAX_NOT_LOOPS = 8;
struct FlashLoop { LoopKind kind; uint32_t start, head, exit, table; };
static FlashLoop loops[MAX_LOOPS];
static int loopCount = 0;
static uint32_t notLoops[MAX_NOT_LOOPS], notLoopNext = 0;
static int loopMode = 1;  // 0 off, 1 on, 2 verify: the real loop runs and its writes are compared with the ones predicted (verified on the IDLE 2026-11-04: 3 of 3 loops matched)
static uint32_t loopRuns = 0, loopPasses = 0, loopOk = 0, loopBad = 0;
static struct { bool active; uint32_t head, exit, sp, r0, from, words, hash; } loopVerify;

static uint32_t loadedValue(uint32_t at) {  // ext, ext, op with imm6 in bits 4-9: a 32-bit value
  const uint16_t e1 = mem_read16(E, at), e2 = mem_read16(E, at + 2), op = mem_read16(E, at + 4);
  return (uint32_t)(e1 & 0x1FFF) << 19 | (uint32_t)(e2 & 0x1FFF) << 6 | (op >> 4 & 0x3F);
}

static bool loopShapeAt(const LoopShape &s, uint32_t start) {
  for (int k = 0; k < s.words; k++) {
    const uint16_t want = s.code[k], have = mem_read16(E, start + 2 * k);
    const bool exts = (want & 0xE000) == 0xC000 && (have & 0xE000) == 0xC000;
    const bool call = (want >> 8 == 0x1C || want >> 8 == 0x1D) && have >> 8 == want >> 8;
    if (want != have && !exts && !call)
      return false;
  }
  for (uint8_t b : s.bases) {
    if (b && loadedValue(start + 2 * b) != E->dev.rom_base)
      return false;
  }
  return !s.table || loadedValue(start + 2 * s.table) - E->dev.rom_base < E->dev.rom_size;
}

// A call to the halfword routine returning to `ret`: is it one of the loops? Each return address is looked at once.
static void noteHalfwordCaller(uint32_t ret) {
  for (int i = 0; i < loopCount; i++) {
    if (ret == loops[i].start + 2 * (uint32_t)LOOP_SHAPES[loops[i].kind].ret)
      return;
  }
  for (uint32_t r : notLoops) {
    if (r == ret)
      return;
  }
  for (const LoopShape &s : LOOP_SHAPES) {
    const uint32_t start = ret - 2 * s.ret;
    if (loopCount < MAX_LOOPS && loopShapeAt(s, start)) {
      loops[loopCount++] = {s.kind, start, start + 2 * s.head, start + 2 * s.words, s.table ? loadedValue(start + 2 * s.table) : 0};
      Serial.printf("[emu] flash loop %d at %08x\n", (int)s.kind, (unsigned)start);
      return;
    }
  }
  notLoops[notLoopNext++ % MAX_NOT_LOOPS] = ret;
}

// What the halfword routine leaves at `a` after writing v; false when it would report a failure.
static bool halfwordResult(uint32_t a, uint16_t v, uint16_t *after) {
  if ((a & 1) || a < E->dev.rom_base || a + 2 > E->dev.rom_base + E->dev.rom_size)
    return false;
  const uint16_t now = flashWord(a);
  if (v != 0xFFFF && now != v && now != 0xFFFF)
    return false;
  *after = v == 0xFFFF ? now : v;
  return true;
}

// The pass at the loop's head: where it writes (*a), what (*v), and whether it writes at all; false when it is the last pass.
static bool loopPass(const FlashLoop &l, const uint32_t *r, uint32_t sp, uint32_t *a, uint16_t *v, bool *writes) {
  switch (l.kind) {
    case LOOP_COPY_OUT:
      if (r[0] + 2 >= mem_read32(E, l.table + r[2]))
        return false;
      *a = r[1];
      *v = mem_read16(E, r[0] + r[3]);
      *writes = true;
      return true;
    case LOOP_COPY_BACK:
      if (r[0] + 2 >= mem_read32(E, l.table + r[1]))
        return false;
      *a = r[0] + E->dev.rom_base;
      *v = mem_read16(E, r[2]);
      *writes = *a < r[3] || *a >= r[3] + mem_read32(E, sp);
      return true;
    default:
      if (r[0] + 2 >= r[2])
        return false;
      *a = r[0];
      *v = mem_read16(E, r[1]);
      *writes = true;
      return true;
  }
}

static void loopNext(const FlashLoop &l, uint32_t *r) {
  r[0] += 2;
  r[l.kind == LOOP_COPY_BACK ? 2 : 1] += 2;
}

static void stepFlashLoop(const FlashLoop &l) {
  if (loopVerify.active) {
    if (E->sp == loopVerify.sp && E->pc == loopVerify.head && E->r[0] == loopVerify.r0) {  // the last pass: the others are written
      flashHash(loopVerify.from, loopVerify.words) == loopVerify.hash ? loopOk++ : loopBad++;
      loopVerify.active = false;
    } else if (E->sp == loopVerify.sp && E->pc == loopVerify.exit) {
      loopBad++;  // it ended before the pass predicted to be the last
      loopVerify.active = false;
    }
    return;
  }
  if (E->pc != l.head)
    return;
  uint32_t r[4] = {E->r[0], E->r[1], E->r[2], E->r[3]}, a, from = 0, passes = 0, h = 2166136261u;
  uint16_t v, after;
  bool writes;
  while (loopPass(l, r, E->sp, &a, &v, &writes)) {
    if (passes == 0)
      from = a;
    if (a != from + 2 * passes)
      break;  // written in order, one halfword after the other: anything else is left to the real code
    if (!writes)
      after = flashWord(a);
    else if (!halfwordResult(a, v, &after))
      break;
    if (loopMode == 1 && writes && after != flashWord(a) && !flashProgram(a, v))
      break;
    h = (h ^ after) * 16777619u;
    loopNext(l, r);
    passes++;
  }
  if (!passes)
    return;
  loopRuns++;
  loopPasses += passes;
  if (loopMode == 2) {
    loopVerify = {true, l.head, l.exit, E->sp, r[0], from, passes, h};
    return;
  }
  E->r[0] = r[0];
  E->r[1] = r[1];
  E->r[2] = r[2];
  E->cycles += (uint64_t)passes * LOOP_PASS_CYCLES;
}

static void stepFlashLoops() {
  for (int i = 0; i < loopCount; i++) {
    if (loopVerify.active ? loops[i].head == loopVerify.head : E->pc == loops[i].head) {
      stepFlashLoop(loops[i]);
      return;
    }
  }
}

static bool atFlashLoop() {
  if (!loopMode)
    return false;
  if (loopVerify.active)
    return true;
  for (int i = 0; i < loopCount; i++) {
    if (E->pc == loops[i].head)
      return true;
  }
  return false;
}

static void stepFlashRoutines() {
  if (flashVerify.active && E->pc == flashVerify.ret && E->sp == flashVerify.sp) {
    (E->r[4] == flashVerify.r4 && flashHash(flashVerify.address, flashVerify.words) == flashVerify.hash) ? flashOk++ : flashBad++;
    flashVerify.active = false;
    return;
  }
  if (E->pc == flashOnePc && loopMode)
    noteHalfwordCaller(mem_read32(E, E->sp));
  if ((E->pc != flashOnePc && E->pc != flashBlockPc) || !flashMode || flashVerify.active)
    return;
  uint32_t r4, address, words, hash;
  if (!flashPredict(E->pc, &r4, &address, &words, &hash))
    return;
  flashCalls++;
  if (flashMode == 2) {
    flashVerify = {true, mem_read32(E, E->sp), E->sp + 4, r4, address, words, hash};
    return;
  }
  if (E->pc == flashOnePc) {
    const uint16_t v = (uint16_t)E->r[7];
    if (v != 0xFFFF && flashWord(address) == 0xFFFF && !flashProgram(address, v))
      return;
  } else {
    for (uint32_t k = 0; k < words; k++) {
      const uint16_t v = mem_read16(E, E->r[6] + (E->r[9] == 1 ? 0 : 2 * k));
      if (v == 0xFFFF)
        mem_write32(E, flashSkippedWords, mem_read32(E, flashSkippedWords) + 1);
      else
        flashProgram(address + 2 * k, v);
    }
  }
  E->r[4] = r4;
  E->pc = mem_read32(E, E->sp);  // ret
  E->sp += 4;
}

void emulationCycleFlashWrites() {
  flashMode = flashMode == 1 ? 2 : flashMode == 2 ? 0 : 1;
  loopMode = flashMode;
  flashVerify.active = loopVerify.active = false;
  flashOk = flashBad = loopOk = loopBad = 0;
  Serial.printf("[emu] flash writes: %s\n", flashMode == 1 ? "native" : flashMode == 2 ? "verify" : "off");
}

static void stepOnce(bool traced) {
  if (game.isIdlFamily && idleDetector.mode) {  // idle loop: advance whole ticks without executing
    E->cycles = E->last_tick + 1024;
    return;
  }
  if (psspin_step(E, 1024))  // the English P's link wait loops: the rest of the tick passes (core/psspin.h)
    return;
  if (nfcspin_step(E, TICK_CYCLES))  // the 4U's NFC polling loop went round and changed nothing: the rest of the tick passes (core/nfcspin.h)
    return;
  if (game.isIdlFamily && idleDetector.armed && E->pc == idleDetector.cand_pc)
    idle_visit(E, &idleDetector);
  // The 4U's wait on every key press and its wait for a tune's end: their rounds up to the next tick pass (core/keywait.h, core/tunewait.h)
  if (!lw.fast && (keywait_step(E, TICK_CYCLES) || tunewait_step(E, TICK_CYCLES)))
    return;
  if (traced) {
    const uint32_t c0 = esp_cpu_get_cycle_count();
    cpu_step(E);
    const uint32_t c1 = esp_cpu_get_cycle_count();
    lkprof_cyc[4] += c1 - c0;
    lkprof_n[4]++;
    if (lw.fast && linkff_step(E))
      fastForwards++;
    lkprof_cyc[3] += esp_cpu_get_cycle_count() - c1;
  } else {
    cpu_step(E);
    if (lw.fast && linkff_step(E))
      fastForwards++;
  }
  nfcspin_delay(E);
  if (E->pc == recsearch.pc || recsearch.verify.active)
    recsearch_step(E, lw.fast ? TICK_CYCLES_LINK : TICK_CYCLES);
  if (E->pc == flashOnePc || E->pc == flashBlockPc || flashVerify.active)
    stepFlashRoutines();
  if (loopCount && atFlashLoop())
    stepFlashLoops();
}

// Runs the CPU until emulated time catches up with the wall clock, or the slice is used up.
static void runCpu(double wall, uint32_t tickCycles, uint64_t sliceEnd) {
  bool hold = linkShouldHold();  // check BEFORE running: a held board must not run even one tick per loop() call
  if (lw.fast)
    tickCycles = TICK_CYCLES_LINK;  // switched on below by an earlier call in this pass
  while (!E->stopped && E->emu_secs < wall && !hold) {
    for (int i = 0; i < STEPS_PER_TIME_CHECK; i++) {
      // The fast IR ticks from the step a pulse starts, not from the next pass: lw.fast is worked out once per pass, which on
      // the link screen (0.2x) is milliseconds of game time, and the starter's first pulse came out at the slow tick, 1.6 ms
      // instead of 0.45. Its game dropped the message and tried again 0.3 s later, for ever (2026-11-20). Stays on until the
      // next pass decides.
      if (!lw.fast && E->link && (E->irg_tx_burst || E->irg_rx_have)) {
        lw.fast = true;
        tickCycles = TICK_CYCLES_LINK;
      }
      if (E->halted) {
        E->cycles += tickCycles - 16;  // idle: wake checks only need to happen once per tick
      } else {
        stepsRun++;
        if ((stepsRun & 63) == 0)
          samplePc();
      }
      stepOnce(linkTrace);
      if (E->cycles - E->last_tick >= tickCycles)
        tickPeripherals(&hold);
    }
    if ((uint64_t)esp_timer_get_time() > sliceEnd)
      break;
  }
}

// ==== the rest of the loop ============================================================================================

// Keys: the pet's own screen sleeps, and an attention call (hungry, sick, alarm) wakes it by pressing C for the owner.
static void wakeScreenOnAttentionCall() {
  static uint32_t toneSeen = 0, lastWake = 0, callMs = 0;
  static bool init = false;
  if (!init) {
    init = true;
    toneSeen = E->tone_ev_w;
  }
  if (E->tone_ev_w != toneSeen) {
    toneSeen = E->tone_ev_w;
    if (!panelOn() && !callMs)
      callMs = millis();
  }
  if (!callMs)
    return;
  // A key press ends the call, so give the game a moment to light its own screen first (Plus Color does). The game has lit it when its LCD
  // is out of sleep and on (displayUpdateWakePolicy); a press then would cut the call short with the key's beep.
  const bool gameLit = E->lcd.sleep_out && E->lcd.disp_on;
  if (panelOn() || gameLit) {
    callMs = 0;
  } else if (millis() - callMs > ATTENTION_SELF_WAKE_MS) {
    callMs = 0;
    if (millis() - lastWake > ATTENTION_WAKE_GAP_MS && millis() > 8000 && !buttonsInjecting()) {
      lastWake = millis();
      buttonsInject(KEY_C, 150);  // "back": harmless on the home screen; the first press after sleep only wakes the pet
      Serial.println("[screen] attention call: waking the pet's screen");
    }
  }
}

// The game's own BRIGHTNESS setting (the P's: Settings > DISPLAY, a bar of 1 to 7). The toy's backlight is 16-bit timer 2 as a PWM: its
// period is compare B (0x300792) and it is dark for compare A (0x300790) of that. The firmware sets A = period x (9 - level) / 10, so the
// backlight is lit for (level + 1) tenths: 80 % at 7 bars, 50 % at the default 4, 20 % at 1 bar (the P's, period 150: A = 30, 75, 120; on
// its BRIGHTNESS screen A makes it dimmer, B brighter). Nothing listened to it, so the setting did nothing on the board. The panel follows
// it as it follows the Meets / On's CONTRAST: the brightest step is the board's own Brightness setting, the others in proportion to how
// long the toy's backlight is lit (4 bars 62 %, 1 bar 25 %). The game stops the timer when its screen sleeps: the level is left as it was.
// The iD, iD Melody, iD L, 15th, Spacey, 4U and 4U+ have the same routine, the same default of 4 and the same seven-bar screen (read from
// their code on 28 November; the 4U's period is 244): they are followed too. Not the Plus Color and what is built on it: its own toy has
// no brightness setting (the owner), so the board's Brightness setting alone stays its brightness.
static void followGameBacklight() {
  if (!game.isIdlFamily)
    return;
  const uint8_t *io = E->ioram + (0x300790 - E->dev.io_base);
  const uint32_t dark = io[0] | (uint32_t)io[1] << 8, period = io[2] | (uint32_t)io[3] << 8;
  if ((io[6] & 0x05) != 0x05 || period < 2 || dark >= period)  // not running with its output on
    return;
  constexpr uint32_t BRIGHTEST_LIT_TENTHS = 8;  // 7 bars: lit for 8 tenths of the period
  const uint32_t level = (period - dark) * 2550u / (period * BRIGHTEST_LIT_TENTHS);
  static uint32_t told = 0;
  if (level != told) {
    told = level;
    Serial.printf("[game] backlight lit %u of %u: panel at %u of 255 of the Brightness setting\n", (unsigned)(period - dark), (unsigned)period,
                  (unsigned)constrain(level, 1u, 255u));
  }
  const uint8_t scale = (uint8_t)constrain(level, 1u, 255u);
  displayFollowGameBacklight(scale);
  // Kept for the game's next start (game.cpp gameApplyConfig), once it has stood for two seconds: a bar moved through several steps on
  // the BRIGHTNESS screen is written once, at the step it ends on.
  static uint32_t keptFor = 0, standingSince = 0;
  static uint8_t kept = 0, standing = 0;
  if (keptFor != game.hash) {
    keptFor = game.hash;
    kept = gameSavedBacklight();
    standing = kept;
  }
  if (scale != standing) {
    standing = scale;
    standingSince = millis();
  } else if (scale != kept && millis() - standingSince > 2000) {
    kept = scale;
    gameSaveSetting("gbl", scale);
    Serial.printf("[game] backlight level %u kept for the next start\n", (unsigned)scale);
  }
}

// The 4U: after a key press the game may run ahead of real time for a moment (4 December). The sound comes out 40 ms behind real
// time however far ahead the game is, so what the game works out early costs no delay; and the chime that goes with a press is then
// all there before the redraw that follows holds the game up (the door list: its redraw starts 70 ms after the press, under the
// chime's third note, and the device needs longer for it than the toy did). The lead is given back within a quarter of a second: a
// key pressed while the game is still ahead gets its beep that much later.
constexpr double KEY_LEAD_S = 0.08, KEY_LEAD_HOLD_S = 0.10, KEY_LEAD_GIVE_BACK = 0.5;  // up to 80 ms for 0.10 s, then back at half of real time
static uint64_t keyLeadFromUs = 0;
static bool keyLeadOn = true;
static uint32_t keyLeads = 0;
static double keyLead(uint64_t nowUs) {
  if (!keyLeadFromUs || !keyLeadOn || lw.open || E->link)
    return 0;
  const double since = (double)(nowUs - keyLeadFromUs) / 1e6;
  const double lead = since < KEY_LEAD_HOLD_S ? KEY_LEAD_S : KEY_LEAD_S - (since - KEY_LEAD_HOLD_S) * KEY_LEAD_GIVE_BACK;
  if (lead <= 0)
    keyLeadFromUs = 0;
  return lead > 0 ? lead : 0;
}
void emulationToggleKeyLead() {
  keyLeadOn = !keyLeadOn;
  Serial.print("[emu] 4U: the game may run ahead after a key press: ");
  Serial.println(keyLeadOn ? "on" : "off");
}

static void pollKeys(uint64_t nowUs) {
  uint8_t pressed;
  if (buttonsPoll(&pressed)) {
    Serial.print("[btn] mask=");
    Serial.println(buttonsHeld());
    eventLogKeys(buttonsHeld());
  }
  if (pressed && E->dev.nfc_pn512) {
    keyLeadFromUs = esp_timer_get_time();
    keyLeads++;
  }
  if (!game.isIdlFamily && (pressed & (KEY_A | KEY_C)))
    audioKeyPressed();
  inputUs += esp_timer_get_time() - nowUs;
}

// Game saves: the firmware's flash writes go to the card once they have been quiet for a while; the whole state is
// saved every five minutes.
static void saveWhenDue(uint32_t ms) {
  static uint64_t lastFlashOps = 0;
  static uint32_t lastFlashChangeMs = 0, lastSnapshotMs = 0;
  const uint64_t ops = E->flash_programs + E->flash_erases;
  if (ops != lastFlashOps) {
    lastFlashOps = ops;
    lastFlashChangeMs = ms;
  } else if (ms - lastFlashChangeMs > ROM_WRITE_QUIET_MS) {
    romPersistStep();
  }
  snapshotStep();
  if (ms - lastSnapshotMs > SNAPSHOT_INTERVAL_MS) {
    lastSnapshotMs = ms;
    snapshotBegin();
  }
}

static void printStats(uint32_t ms, uint64_t nowUs) {
  static uint32_t lastMs = 0;
  static uint64_t statStartUs = 0, lastSteps = 0, lastTick = 0, lastEmu = 0, lastInput = 0, lastRender = 0;
  static double statStartEmu = 0;
  if (ms - lastMs <= STATS_INTERVAL_MS)
    return;
  const double dt = (nowUs - statStartUs) / 1e6;
  consolePrintBootLog();
  Serial.printf(
      "[stat] emu %.2fs per wall %.2fs  %.2f Minstr/s  time%%: emu %.0f (tick %.0f) touch %.0f render %.0f  pc=%08x "
      "halted=%d maxgap=%ums%s\n",
      E->emu_secs - statStartEmu, dt, (stepsRun - lastSteps) / dt / 1e6, 100.0 * (emuUs - lastEmu) / (dt * 1e6),
      100.0 * (tickUs - lastTick) / (dt * 1e6), 100.0 * (inputUs - lastInput) / (dt * 1e6),
      100.0 * (renderUs - lastRender) / (dt * 1e6), (unsigned)E->pc, E->halted, (unsigned)(maxLoopGapUs / 1000),
      E->stopped ? " STOPPED" : "");
  Serial.printf("   idle visits=%u hits=%u idleticks=%u\n", (unsigned)idleDetector.visits, (unsigned)idleDetector.hits,
                (unsigned)idleDetector.ticks_idle);
  idleDetector.visits = idleDetector.hits = idleDetector.ticks_idle = 0;
  if (recsearch.calls) {
    Serial.printf("   record search mode %d passes %u records %u ok %u bad %u cycles off %u cycles/record %.1f\n", recsearch.mode,
                  (unsigned)recsearch.calls, (unsigned)recsearch.entries, (unsigned)recsearch.ok, (unsigned)recsearch.bad,
                  (unsigned)recsearch.cycles_off,
                  recsearch.verify_entries ? (double)recsearch.verify_cycles / recsearch.verify_entries : 0.0);
    recsearch.calls = recsearch.entries = 0;
  }
  if (nfcspin.wait_skips || nfcspin.ticks_skipped || nfcspin.delay_skips) {
    Serial.printf("   nfc spin: ticks passed %u, loops stilled %u (compared %u), answer waits %u, delays %u\n", (unsigned)nfcspin.ticks_skipped,
                  (unsigned)nfcspin.arms, (unsigned)nfcspin.shots, (unsigned)nfcspin.wait_skips, (unsigned)nfcspin.delay_skips);
    nfcspin.ticks_skipped = nfcspin.arms = nfcspin.shots = nfcspin.wait_skips = nfcspin.delay_skips = 0;
  }
  if (keywait.skipped) {
    Serial.printf("   key wait: %u skips, %u rounds passed\n", (unsigned)keywait.entered, (unsigned)keywait.skipped);
    keywait.entered = keywait.skipped = 0;
  }
  if (tunewait.skipped) {
    Serial.printf("   tune wait: %u skips, %u rounds passed\n", (unsigned)tunewait.entered, (unsigned)tunewait.skipped);
    tunewait.entered = tunewait.skipped = 0;
  }
  if (flashCalls) {
    Serial.printf("   flash writes mode %d calls %u words %u ok %u bad %u\n", flashMode, (unsigned)flashCalls, (unsigned)flashWords,
                  (unsigned)flashOk, (unsigned)flashBad);
    flashCalls = flashWords = 0;
  }
  if (loopRuns || loopOk || loopBad) {
    Serial.printf("   flash loops mode %d runs %u passes %u ok %u bad %u\n", loopMode, (unsigned)loopRuns, (unsigned)loopPasses,
                  (unsigned)loopOk, (unsigned)loopBad);
    loopRuns = loopPasses = 0;
  }
  maxLoopGapUs = 0;
  lastEmu = emuUs;
  lastInput = inputUs;
  lastRender = renderUs;
  printHotCode();
  if (E->stopped)
    Serial.println(E->stop_reason);
  lastSteps = stepsRun;
  lastTick = tickUs;
  statStartUs = nowUs;
  statStartEmu = E->emu_secs;
  lastMs = ms;
}

// The status line's maxgap: the longest stretch in which the game was not given the CPU.
static void noteGameTurn(uint64_t nowUs) {
  static uint64_t last = 0;
  if (last && nowUs - last > maxLoopGapUs)
    maxLoopGapUs = nowUs - last;
  last = nowUs;
}

void emulationLoop() {
  static uint64_t lastInputUs = 0, lastRenderUs = 0;
  uint64_t nowUs = esp_timer_get_time();
  noteGameTurn(nowUs);

  // pace: emulated time follows wall time
  double wall = (nowUs - emuT0Us) / 1e6;
  bool resync = E->emu_secs < wall - RESYNC_LAG_S;
  const uint64_t sliceEnd = nowUs + SLICE_US;
  const uint64_t emulationStart = nowUs;

  updateLinkWindow(&wall, &resync);
  if (resync) {
    emuT0Us = nowUs - (uint64_t)(E->emu_secs * 1e6);
    wall = E->emu_secs;
  }
  applyLinkTolerances();
  linkRadioTick();
  stopRadioWhenIdle(millis());
  traceLink(millis());

  // The picture goes to the panel on the other core while the game runs on (display.cpp). Nothing else may draw until it is out, so
  // the rest of this pass (keys, menus, the battery meter, the console) waits for it; the game does not. With a link window open
  // the game is not run past what this pass was allowed.
  if (nowUs - lastRenderUs > RENDER_INTERVAL_US) {
    lastRenderUs = nowUs;
    displayPushStart(pettingNeedsFullRedraw());
  }
  const uint32_t tickCycles = lw.fast ? TICK_CYCLES_LINK : TICK_CYCLES;
  runCpu(wall + keyLead(nowUs), tickCycles, sliceEnd);
  uint64_t waitedUs = 0;
  while (displayPushBusy()) {
    const uint64_t t = esp_timer_get_time();
    noteGameTurn(t);
    const double wallNow = lw.open ? wall : (t - emuT0Us) / 1e6 + keyLead(t), before = E->emu_secs;
    if (!E->stopped && before < wallNow)
      runCpu(wallNow, tickCycles, t + PUSH_WAIT_SLICE_US);
    if (E->emu_secs == before) {  // caught up, or held for the link partner: nothing to run
      delay(1);
      waitedUs += esp_timer_get_time() - t;
    }
  }
  {
    uint32_t longest;
    renderUs += displayPushTakeUs(&longest);
    if (longest > renderMaxUs)
      renderMaxUs = longest;
  }

  recordStalls(millis());
  if (queuedCall && E->halted && !E->pending_irq) {  // serial 'k'
    E->halted = 0;
    E->sp -= 4;
    mem_write32(E, E->sp, E->pc);
    E->r[6] = queuedCallArgument;
    E->pc = queuedCall;
    Serial.print("[call] running ");
    Serial.println(queuedCall, HEX);
    queuedCall = 0;
  }
  nowUs = esp_timer_get_time();
  emuUs += nowUs - emulationStart - waitedUs;

  if (nowUs - lastInputUs > INPUT_POLL_US) {
    batteryMeterTick();
    lastInputUs = nowUs;
    pollKeys(nowUs);
  }
  dlcMenuCheckDownloadScreen();  // the game's Download screen opens the download menu
  menuCheckHold();  // holding C opens the menu; the clock is re-anchored when it closes
  if (boardTimeResyncTake())
    applyBoardTime();
  // The game's own start-up code rewrites the chip clock (2008-01-01 on a cold start, its saved calendar after Load / Reset), after our
  // write: the calendar is compared with the board time (every second for the first minute, so its clock-setting screen already shows the real
  // time, then every 10 s) and written again when it is more than 90 s off. Nothing is written while "Manually select time" is ticked.
  static uint64_t nextCalendarCheckUs = 0, firstCheckUs = 0;
  if (!firstCheckUs)
    firstCheckUs = nowUs;
  if (nowUs > nextCalendarCheckUs) {
    nextCalendarCheckUs = nowUs + (nowUs - firstCheckUs < 60000000ULL ? 1000000ULL : 10000000ULL);
    if (calendarOffBoardTime())
      applyBoardTime();
  }
  wakeScreenOnAttentionCall();
  followGameBacklight();
  displayUpdateWakePolicy();
  pettingPoll();
  storePointPoll();
  const uint32_t ms = millis();
  saveWhenDue(ms);
  printStats(ms, nowUs);
  findFlashRoutines(ms);

  if (E->stopped) {
    static bool dumped = false;
    if (!dumped) {
      dumped = true;
      Serial.println(E->stop_reason);
      for (int i = 0; i < 16; i++)
        Serial.printf("r%d=%08x ", i, (unsigned)E->r[i]);
      Serial.printf("\nsp=%08x ttbr=%08x\n", (unsigned)E->sp, (unsigned)E->ttbr);
    }
    delay(50);
  }
}

// ==== setup, persistence, calls =======================================================================================

static uint64_t emuClockUs() {
  return (uint64_t)(E->emu_secs * 1e6);
}  // the link runs on emulated time (see core/link_esp.c)

// The calendar the game's chip registers hold, against the board time: true when the follow switch is on and they differ by over 90 s.
static bool calendarOffBoardTime() {
  if (!boardTimeFollowed())
    return false;
  BoardTime board;
  if (!boardRtcRead(&board) || !boardTimeFieldsOk(board))
    return false;
  auto reg = [](uint32_t address) { return E->ioram[address - E->dev.io_base]; };
  auto dec = [](uint8_t v) { return (v >> 4) * 10 + (v & 15); };
  BoardTime game = {(uint16_t)(2000 + dec(reg(0x301924))), (uint8_t)dec(reg(0x301920)), (uint8_t)dec(reg(0x30191C)),
                    (uint8_t)dec(reg(0x301918)), (uint8_t)dec(reg(0x301914)), (uint8_t)dec(reg(0x301910))};
  if (!boardTimeFieldsOk(game))
    return true;
  const int64_t difference = (int64_t)boardTimeToEpoch(board) - (int64_t)boardTimeToEpoch(game);
  return difference > 90 || difference < -90;
}

// The Epson chip's own RTC registers (BCD) take the board time. Called at the start (after the saved game is back) and when the owner
// changed the time or the follow switch. The calendar then runs on from there on the wall-clock deltas (rtc_wall_us).
static void applyBoardTime() {
  if (!boardTimeFollowed())
    return;
  BoardTime t;
  if (!boardRtcRead(&t) || !boardTimeFieldsOk(t))
    return;
  auto bcd = [](int v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); };
  auto set = [](uint32_t address, uint8_t value) { E->ioram[address - E->dev.io_base] = value; };
  set(0x301910, bcd(t.second));
  set(0x301914, bcd(t.minute));
  set(0x301918, bcd(t.hour));
  set(0x30191C, bcd(t.day));
  set(0x301920, bcd(t.month));
  set(0x301924, bcd(t.year % 100));
  set(0x301928, (uint8_t)((boardTimeToEpoch(t) / 86400 + 4) % 7));  // 0 = Sunday
  E->rtc_sec_frac = 0;
  Serial.printf("[rtc] game calendar set to the board time %04d-%02d-%02d %02d:%02d:%02d\n", t.year, t.month, t.day, t.hour, t.minute, t.second);
}

void emulationBegin() {
  E->auto_link = true;
  E->link = NULL;
  link_reset(&E->auto_link_storage);
  link_clock = emuClockUs;
  if (game.isTamago || game.isE0c6) {  // no Epson core, no infrared link: only the panel settings
    gameApplyConfig();
    return;
  }

  // UART IR byte ring for serial 'I' (whole handshake attempts)
  IrbEv *ring = (IrbEv *)heap_caps_calloc(16384, sizeof(IrbEv), MALLOC_CAP_SPIRAM);
  if (ring) {
    irb = ring;
    irb_mask = 16383;
    irb_n = 0;
  }
  // Keep the IR link driver's code in internal RAM: during a link it is fetched about a million times a second.
  if (!game.isIdlFamily && E->dev.ir_code_lo) {
    const uint32_t n = E->dev.ir_code_hi - E->dev.ir_code_lo;
    uint8_t *copy = (uint8_t *)heap_caps_malloc(n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (copy) {
      memcpy(copy, rom_ptr(E, E->dev.ir_code_lo - E->dev.rom_base), n);
      fetch_shadow = copy;
      fetch_shadow_lo = E->dev.ir_code_lo;
      fetch_shadow_n = n - 1;
      Serial.print("[link] driver code shadowed in internal RAM, bytes ");
      Serial.println(n);
    }
  }
  spinwaitInit();
  if (psspin_init(E))
    Serial.println("[spin] P's link wait loops are fast-forwarded");
  linkff_init(E);
  gameApplyConfig();
  if (E->dev.nfc_pn512) {
    if (!nfcSpinMemory)
      nfcSpinMemory = heap_caps_malloc(sizeof(NfcSpinShot), MALLOC_CAP_SPIRAM);
    const int loops = nfcspin_init(E, !strcmp(E->dev.name, "4u") ? NFC_DRIVER_4UP : NFC_DRIVER_4U, nfcSpinMemory);
    Serial.printf("[spin] NFC driver: %s, answer wait at %08x, %d polling loops\n", nfcspin.enabled ? "found" : "NOT FOUND (it runs as it is)",
                  (unsigned)nfcspin.wait_pc, loops);
    if (keywait_init(E))
      Serial.printf("[spin] 4U key waits are fast-forwarded (loops at %08x, %08x, %08x)\n", (unsigned)keywait.head[0], (unsigned)keywait.head[1],
                    (unsigned)keywait.head[2]);
    if (tunewait_init(E))
      Serial.printf("[spin] 4U tune wait is fast-forwarded (loop at %08x, flag %06x)\n", (unsigned)tunewait.head, (unsigned)tunewait.flag);
  } else {
    nfcspin.enabled = 0;
    memset(&keywait, 0, sizeof keywait);  // (their loop addresses are the last 4U's)
    memset(&tunewait, 0, sizeof tunewait);
  }
  findRecordSearch();
  hle_big_cyc = 0;
  if (!irlog)
    irlog = (uint16_t *)heap_caps_calloc(2048, 2, MALLOC_CAP_SPIRAM);  // IR pulse log, serial 'R'
  if (!irlog_t)
    irlog_t = (uint32_t *)heap_caps_calloc(1024, 4, MALLOC_CAP_SPIRAM);
  applyBoardTime();
}

bool emulationPersistStep() {
  return game.isE0c6 ? false : game.isTamago ? tamagoPersistStep() : game.isMeets ? meetsPersistStep() : romPersistStep();
}

void emulationQueueCall(uint32_t function, uint32_t argument) {
  queuedCall = function;
  queuedCallArgument = argument;
}
bool emulationCallPending() {
  return queuedCall != 0;
}

// ==== serial diagnostics ==============================================================================================

void emulationPsSpinToggle() {  // with the generic spin switch (serial 's'): the P's link loops run like the game wrote them again
  psspin_enabled = !psspin_enabled && psspin_init(E);
  Serial.println(psspin_enabled ? "[spin] P's link loops on" : "[spin] P's link loops off");
  if (E->dev.nfc_pn512 && nfcspin.wait_pc) {  // the 4U's NFC loops too: off, they run like the game wrote them (very slowly)
    nfcspin.enabled = !nfcspin.enabled;
    nfcspin.at = nfcspin.armed = nfcspin.in_irq = 0;
    Serial.println(nfcspin.enabled ? "[spin] 4U NFC loops skipped" : "[spin] 4U NFC loops run as they are");
  }
  if (keywait.count) {  // and the 4U's key waits
    keywait.enabled = !keywait.enabled;
    Serial.println(keywait.enabled ? "[spin] 4U key waits fast-forwarded" : "[spin] 4U key waits run as they are");
  }
  if (tunewait.found) {  // and its wait for a tune's end
    tunewait.enabled = !tunewait.enabled;
    Serial.println(tunewait.enabled ? "[spin] 4U tune wait fast-forwarded" : "[spin] 4U tune wait runs as it is");
  }
}

void emulationToggleLinkTrace() {
  stallCount = 0;
  irlog_n_tx = irlog_n_rx = 0;
  linkff_rxev_n = 0;
  irg_late_n = irg_late_max_us = 0;
  linkTrace = !linkTrace;
  Serial.println(linkTrace ? "[lk] trace on" : "[lk] trace off");
}

void emulationCycleIrShortcuts() {
  static int mode = 0;
  mode = (mode + 1) & 3;
  linkff_txhle = !(mode & 1);
  linkff_rxhle = !(mode & 2);
  Serial.printf("[link] IR shortcuts: tx %d rx %d\n", linkff_txhle, linkff_rxhle);
}

void emulationPrintIrByteLog() {
  const unsigned n = irb_n, capacity = irb_mask + 1, from = n > capacity ? n - capacity : 0;
  Serial.printf("[irb] begin total=%u\n", n);
  for (unsigned i = from; i < n; i++) {
    const IrbEv &v = irb[i & irb_mask];
    Serial.printf("[irb] %.4f %s %02x w=%lu\n", v.t,
                  v.k == 0   ? "TX"
                  : v.k == 1 ? "RX"
                  : v.k == 2 ? "DROP"
                             : "TRIG",
                  v.b, (unsigned long)v.w);
  }
  Serial.println("[irb] end");
}

void emulationPrintIrPulseLog() {
  for (int d = 0; d < 2 && irlog; d++) {  // the last 512 pulses sent / received
    const uint32_t n = d ? irlog_n_rx : irlog_n_tx, from = n > 512 ? n - 512 : 0;
    Serial.printf("[irl] %s %lu\n", d ? "rx" : "tx", (unsigned long)n);
    for (uint32_t k = from; k < n; k++) {
      const uint32_t q = (k & 511) * 2 + (d ? 1024 : 0);
      Serial.printf("[ir%c] %lu %u %u %lu\n", d ? 'r' : 't', (unsigned long)k, irlog[q], irlog[q + 1],
                    irlog_t ? (unsigned long)irlog_t[(d ? 512 : 0) + (k & 511)] : 0UL);
    }
  }
  for (uint32_t k = linkff_rxev_n > 32 ? linkff_rxev_n - 32 : 0; k < linkff_rxev_n; k++) {
    const LinkRxEv *v = &linkff_rxev[k & 31];
    Serial.printf("[rxe] %lu %02x %04x\n", (unsigned long)v->t, v->code, v->val);
  }
}

void emulationPrintLinkReport() {
  const LinkCounters lc = linkCounters();
  Serial.printf(
      "[link] up=%d mode=%d tx=%lu rx=%lu attached=%d net=%d ffN=%lu holds=%lu irtx=%lu irrx=%lu ovf=%u rdrop=%lu "
      "uart(tx=%lu rx=%lu over=%lu)",
      lc.up, (int)linkMode(), (unsigned long)lc.recordsOut, (unsigned long)lc.recordsIn, E->link != NULL,
      E->auto_link_storage.net, (unsigned long)fastForwards, (unsigned long)linkHolds, (unsigned long)E->irg_tx_events,
      (unsigned long)E->irg_rx_events, E->auto_link_storage.overflows, (unsigned long)lc.recordsDropped,
      (unsigned long)E->ir_tx_symbols, (unsigned long)E->ir_rx_symbols, (unsigned long)E->ir_overruns);
  Serial.printf(
      " aud(resync behind=%lu ahead=%lu, held=%lu smp, longest hold=%lu ms, tones held>50ms=%lu) render(max=%lu ms) "
      "tones(on=%lu smp, stretched by holds=%lu smp) i2s(blocks=%lu, slow>24ms=%lu, very slow>40ms=%lu, worst=%lu ms)",
      (unsigned long)audioStats.resyncBehind, (unsigned long)audioStats.resyncAhead,
      (unsigned long)audioStats.holdSamples, (unsigned long)(audioStats.holdMax * 1000 / 48000),
      (unsigned long)audioStats.noteStretch, (unsigned long)(renderMaxUs / 1000), (unsigned long)audioStats.onSamples,
      (unsigned long)audioStats.heldOn, (unsigned long)audioStats.blocks, (unsigned long)audioStats.gapLate,
      (unsigned long)audioStats.gapBad, (unsigned long)(audioStats.gapMax / 1000));
  Serial.printf(" rxlate=%lu(max %luus tickspan %lu cyc pc %08lx hz %lu)", (unsigned long)irg_late_n,
                (unsigned long)irg_late_max_us, (unsigned long)irg_late_span, (unsigned long)irg_late_pc,
                (unsigned long)irg_late_hz);
  Serial.println();
  Serial.printf("[aud] 4U: key presses that let the game run ahead=%lu, sounds that waited for the game=%lu (in all %lu ms, longest %lu ms), played out of the 40 ms in hand=%lu smp\n",
                (unsigned long)keyLeads, (unsigned long)audioStats.waits, (unsigned long)(audioStats.waitSamples / 48), (unsigned long)(audioStats.waitMax / 48),
                (unsigned long)audioStats.reserveSamples);
  if (E->link) {
    char text[400];
    link_elastic_dbg(E->link, text, sizeof text);
    Serial.print("[el] ");
    Serial.println(text);
  }
  for (uint32_t k = stallCount > 32 ? stallCount - 32 : 0; k < stallCount; k++) {
    const Stall &s = stalls[k & 31];
    Serial.printf("[stall] wall=%lu dur=%lums emu=%.2f win=%d holds=%u ahead=%dms heard=%dms pc=%08lx\n",
                  (unsigned long)s.wallMs, (unsigned long)s.durationMs, s.emu, s.window, s.holds, s.aheadMs, s.heardMs,
                  (unsigned long)s.pc);
  }
}
