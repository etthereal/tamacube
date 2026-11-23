#include "spinwait.h"

#include "../core/delayloop.h"
#include "app.h"
#include "game.h"

// How a loop waits.
enum LoopKind : uint8_t {
  LOOP_FLAG_R5 = 0,   // ld.w r4,[r5] ; cmp r4,0 ; jreq head           (iD L, Plus Color main loops)
  LOOP_FLAG = 1,      // ld.w r4,[rN] ; cmp r4,0 ; jreq head           (Plus Color link code)
  LOOP_COUNTER = 2,   // ld.w r5,[r4] ; cmp r5,r6 ; jrule head         (timer-counter wait; the ISR bumps the counter)
  LOOP_RAM_COPY = 3,  // the link code copies its timing helper into RAM: the same loop as LOOP_FLAG, checked when hit
  LOOP_KEY_OR_TIMER = 4  // minigame wait "until a key ([r0]) or the timer-done bit 5 of [r0+1]" (Card Nigatchi reveal)
};

struct SpinLoop {
  uint32_t head;  // address of the first instruction
  uint8_t kind;
  uint32_t helper;  // LOOP_KEY_OR_TIMER: the small flag helper the loop calls
};
constexpr int MAX_LOOPS = 16;
static SpinLoop loops[MAX_LOOPS];
static int loopCount = 0;
static bool disabled = false;

// iD L (Japanese / English) loop heads.
static const uint32_t IDL_JP[] = {0x024d93ee, 0x024de1a4};
static const uint32_t IDL_EN[] = {0x024d95c2, 0x024de336};
// Plus Color v040 (builds 11-14, 10-20, 10-22).
static const uint32_t PLUS_COLOR_HEADS[] = {0x00c3e052, 0x00c3dfc2, 0x00c3e002};
// Hexagontchi: the same loops, its code about 0x13000 higher.
static const uint32_t HEXAGONTCHI_HEADS[] = {0x00c515a8};

constexpr uint32_t VECTOR_IDL_JP = 0x024CA8FE, VECTOR_IDL_EN = 0x024CAA72, VECTOR_PLUS_COLOR = 0x00C2F0EC, VECTOR_HEXAGONTCHI = 0x00C4215E;
constexpr uint32_t VECTOR_IDL_15 = 0x024BD18A, VECTOR_SPACEY = 0x024C14F6, VECTOR_MELODY = 0x00C939EA;
constexpr uint32_t HEAD_IDL_15 = 0x024D0CD6, HEAD_SPACEY = 0x024D5AF0, HEAD_MELODY = 0x00CA007C;
constexpr uint32_t PLUS_COLOR_LINK_CODE_LO = 0x00c30000, PLUS_COLOR_LINK_CODE_HI = 0x00c40000;
constexpr uint32_t HEXAGONTCHI_LINK_CODE_LO = 0x00c40000, HEXAGONTCHI_LINK_CODE_HI = 0x00c50000;
constexpr uint32_t RAM_HELPER_A = 0x1e, RAM_HELPER_B = 0x28;
constexpr uint32_t IDLE_CYCLES_FLAG = 1020;          // 340 iterations of 3 cycles
constexpr uint32_t IDLE_CYCLES_KEY_OR_TIMER = 1008;  // 56 iterations of 18 cycles
// The delay loop of nops that holds the iD L 15th's title screen (core/delayloop.h) sits 0x96 bytes after its main loop.
constexpr uint32_t DELAY_LOOP_SEARCH_BYTES = 0x400;
constexpr uint32_t DELAY_LOOP_CYCLES = 1020;  // per tick: 15 rounds of 68

static void add(uint32_t head, uint8_t kind, uint32_t helper = 0) {
  loops[loopCount++] = {head, kind, helper};
}

static bool matches(uint32_t address, const uint8_t *pattern, int length) {
  for (int k = 0; k < length; k++) {
    if (mem_read8(E, address + k) != pattern[k])
      return false;
  }
  return true;
}

// The Plus Color loops are found by their code bytes in every build: the main loop among `heads`, the link driver's from `linkLo`
// to `linkHi`. `ramHelpers`: the two link helpers the Plus Color runs from RAM (the Hexagontchi's have not been looked for).
static void findPlusColorLoops(const uint32_t *heads, int headCount, uint32_t linkLo, uint32_t linkHi, bool ramHelpers) {
  static const uint8_t mainLoop[8] = {0x54, 0x30, 0x04, 0x68, 0xfe, 0x18, 0x40, 0x06};
  static const uint8_t flagLoop[6] = {0x84, 0x30, 0x04, 0x68, 0xfe, 0x18};
  static const uint8_t counterLoop[6] = {0x45, 0x30, 0x65, 0x2a, 0xfe, 0x16};
  static const uint16_t keyOrTimerLoop[6] = {0x2404, 0xA544, 0x6804, 0x1904, 0x6C04, 0x3404};

  for (int i = 0; i < headCount; i++) {
    if (matches(heads[i], mainLoop, 8))
      add(heads[i], LOOP_FLAG_R5);  // keep only the heads whose code really is that loop
  }
  for (uint32_t a = linkLo; a < linkHi && loopCount < MAX_LOOPS; a += 2) {
    if (matches(a, flagLoop, 6)) {
      add(a, LOOP_FLAG);
    } else if (matches(a, counterLoop, 6)) {
      add(a, LOOP_COUNTER);
    }
    bool isKeyOrTimer = true;
    for (int k = 0; k < 6 && isKeyOrTimer; k++) {
      if ((mem_read8(E, a + 2 * k) | (mem_read8(E, a + 2 * k + 1) << 8)) != keyOrTimerLoop[k])
        isKeyOrTimer = false;
    }
    if (isKeyOrTimer && loopCount < MAX_LOOPS - 1) {
      // the helper it calls: "ext imm13 ; scall imm8" at head+14, target = op address + 2 * signed 21-bit
      const uint16_t ext = mem_read8(E, a + 14) | (mem_read8(E, a + 15) << 8);
      const uint16_t op = mem_read8(E, a + 16) | (mem_read8(E, a + 17) << 8);
      const int32_t displacement = ((int32_t)((((uint32_t)(ext & 0x1FFF) << 8) | (op & 0xFF)) << 11)) >> 11;
      add(a, LOOP_KEY_OR_TIMER, a + 16 + 2 * displacement);
    }
  }
  if (ramHelpers && loopCount < MAX_LOOPS - 1)
    add(RAM_HELPER_A, LOOP_RAM_COPY);
  if (ramHelpers && loopCount < MAX_LOOPS - 1)
    add(RAM_HELPER_B, LOOP_RAM_COPY);
}

void spinwaitInit() {
  const uint32_t vector = mem_read32(E, E->ttbr);
  loopCount = 0;
  if (vector == VECTOR_IDL_JP) {
    for (uint32_t head : IDL_JP)
      add(head, LOOP_FLAG_R5);
  } else if (vector == VECTOR_IDL_EN) {
    for (uint32_t head : IDL_EN)
      add(head, LOOP_FLAG_R5);
  } else if (vector == VECTOR_PLUS_COLOR) {
    findPlusColorLoops(PLUS_COLOR_HEADS, 3, PLUS_COLOR_LINK_CODE_LO, PLUS_COLOR_LINK_CODE_HI, true);
  } else if (vector == VECTOR_HEXAGONTCHI) {
    findPlusColorLoops(HEXAGONTCHI_HEADS, 1, HEXAGONTCHI_LINK_CODE_LO, HEXAGONTCHI_LINK_CODE_HI, false);
  } else {
    static const uint8_t mainLoop[8] = {0x54, 0x30, 0x04, 0x68, 0xfe, 0x18, 0x40, 0x06};
    const uint32_t head = vector == VECTOR_IDL_15 ? HEAD_IDL_15 : vector == VECTOR_SPACEY ? HEAD_SPACEY : vector == VECTOR_MELODY ? HEAD_MELODY : 0;
    if (head && matches(head, mainLoop, 8)) {
      add(head, LOOP_FLAG_R5);
      // Only for games timed at one cycle per instruction: the skip counts a round as its number of instructions.
      if (!GAME_CONFIGS[game.configRow].timing[0] && delayloop_find(E, head, head + DELAY_LOOP_SEARCH_BYTES))
        Serial.printf("[spin] delay loop at %08x: %u cycles a round\n", (unsigned)delayloop.head, (unsigned)delayloop.round_cycles);
    }
  }
}

// LOOP_KEY_OR_TIMER: run until the loop head, then skip if neither a key nor the timer bit is set.
static bool skipKeyOrTimer(const SpinLoop &loop) {
  const bool inLoop =
      (E->pc >= loop.head && E->pc < loop.head + 0x18) || (E->pc >= loop.helper && E->pc < loop.helper + 0x10);
  if (!inLoop)
    return false;
  for (int k = 0; k < 24 && E->pc != loop.head; k++)
    cpu_step(E);
  if (E->pc != loop.head || (E->pending_irq && E->f_ie))
    return true;
  const uint32_t r0 = E->r[0];
  if (!(r0 - 0x84000 < 0x1000))
    return true;
  if (mem_read8(E, r0) == 0 && !(mem_read8(E, r0 + 1) & 0x20))
    E->cycles += IDLE_CYCLES_KEY_OR_TIMER;
  return true;
}

void spinwaitSkip(bool linkFast) {
  if (!loopCount || disabled)
    return;
  if (delayloop_tick(E, DELAY_LOOP_CYCLES))
    return;
  for (int i = 0; i < loopCount; i++) {
    const SpinLoop &loop = loops[i];
    uint8_t kind = loop.kind;
    if (linkFast && kind >= LOOP_FLAG && kind <= LOOP_RAM_COPY)
      continue;  // linkff handles those while data moves
    if (kind == LOOP_KEY_OR_TIMER) {
      if (!skipKeyOrTimer(loop))
        continue;
      return;
    }
    if (E->pc < loop.head || E->pc > loop.head + 4)
      continue;
    for (int k = 0; k < 3 && E->pc != loop.head; k++)
      cpu_step(E);  // finish the current iteration
    if (E->pc != loop.head || (E->pending_irq && E->f_ie))
      return;
    if (kind == LOOP_RAM_COPY) {  // only if the code at that RAM address really is the loop
      static const uint8_t tail[4] = {0x04, 0x68, 0xfe, 0x18};
      if (mem_read8(E, loop.head) >> 4 == 0 || (mem_read8(E, loop.head) & 15) != 4 ||
          mem_read8(E, loop.head + 1) != 0x30)
        return;
      for (int k = 0; k < 4; k++) {
        if (mem_read8(E, loop.head + 2 + k) != tail[k])
          return;
      }
      kind = LOOP_FLAG;
    }
    const uint32_t flagAddress = kind == LOOP_FLAG      ? E->r[mem_read8(E, loop.head) >> 4]
                                 : kind == LOOP_COUNTER ? E->r[4]
                                                        : E->r[5];
    if (!(flagAddress < 0x8000 || flagAddress - 0x84000 < 0x1000))
      return;
    const uint32_t value = mem_read32(E, flagAddress);
    const bool waiting = kind == LOOP_COUNTER ? (value <= E->r[6]) : (value == 0);
    if (waiting)
      E->cycles += IDLE_CYCLES_FLAG;
    return;
  }
}

void spinwaitToggle() {
  disabled = !disabled;
  Serial.println(disabled ? "[spin] off" : "[spin] on");
}
