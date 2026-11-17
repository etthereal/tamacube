// What the board sets around the Pix core (tools/pix/pc_core, built unchanged through the wrappers that tools/build.py writes into
// src/core). C only: included first by every wrapper, never by the app's C++.
#ifndef PIX_CORE_BOARD_H
#define PIX_CORE_BOARD_H

#include <string.h>

// The core is an interpreter: worth more than the size the rest of the app is built for (-Os). The ESP32 build also turns jump tables
// off (-fno-jump-tables -fno-tree-switch-conversion, so that code running while the flash cache is off never reads a table from flash):
// every switch in the decoder was a chain of compares. The core runs on the loop task only, never from an interrupt, and the
// interpreter's tables are put in internal RAM anyway (hot.ld), so they are switched back on here.
#pragma GCC optimize("O2", "jump-tables", "tree-switch-conversion")

// The ESP32 build compiles with -fno-builtin-memcpy -fno-builtin-memset: every memcpy is a call. The core reads and writes the toy's
// memory with memcpy(&v, p, 4) (the portable unaligned load), so every emulated load and store, and more, was a long call into the ROM's
// memcpy (61 call sites in the interpreter, 11 November 2026 build). The builtins are always available under their own names; with a
// constant size the compiler inlines them as a few byte loads. Defined after <string.h> is in, so its declarations stay as they are.
#define memcpy(d, s, n) __builtin_memcpy((d), (s), (n))
#define memset(d, c, n) __builtin_memset((d), (c), (n))

// The machine's state (about 272 KB here) lives in memory the host gives (PixHost.state, in PSRAM: pix.ino), not in a global that
// would have to be internal RAM. The core's own switch for this (pix_internal.h, README "The C machine").
#define PIX_STATE_PTR 1

// The picture unit's two palette tables (pix_ppu.c: 4096 entries each since 8-bit sprites have their 256-colour banks, 32 KB) also
// come from the host: pix.ino points pix_pal_mem at PSRAM before the core starts.
#define PIX_PAL_PTR 1

// The native routines' write log (arm_core.c `nat_log`) was once 96 KB and was redirected to PSRAM from here; it is 16 entries now
// and stays the core's own static in internal RAM (a redirect made every native call read and write PSRAM). pix.ino still calls
// pix_board_nat_log_alloc(): core_board_fallback.c answers it.

// Each native routine's own running time (arm_core.c ARM_NATIVE_HOST_TIME, read by pix.ino's stats through arm_native_host): the
// CPU's cycle counter, 240 a microsecond at full clock. Two reads a native call.
static inline unsigned pix_board_ccount(void) {
  unsigned c;
  __asm__ __volatile__("rsr %0, ccount" : "=a"(c));
  return c;
}
#define ARM_NATIVE_HOST_TIME pix_board_ccount()

// The natives the core marks ARM_COLD (they run around a photo, not every frame: colour reading, the octree, the panel read-back,
// 22 KB of code) stay in flash: hot.ld puts everything of pix_cpu.c into internal RAM except this one section, and with both ROMs'
// natives in it internal RAM was down to 22 KB free (13 November). Their literals go with them (.literal.pixcold).
#define ARM_COLD __attribute__((section(".text.pixcold")))

// pix_cpu.c builds the ARM core with ARM_NO_DEBUG unless PIX_ARM_DEBUG is defined: no instruction trace (16 KB of internal RAM and a
// store per instruction) and no breakpoint check. Nothing in the app uses arm_trace or breakpoints, so it stays off.

#endif
