/* The Smart emulator for the ESP32-S3: the same machine model as the Windows player (smart_pc / smart_lib), with the ROM behind a page cache. */
#pragma GCC optimize ("O3")
#include <esp_attr.h>
#define UNSP_IRAM                                          /* the interpreter (32 KB) stays in flash: only the translated code runs from internal instruction RAM */
#define UNSP_HOT IRAM_ATTR
#define UNSP_INL inline __attribute__((always_inline))
#define UNSP_FAST                                          /* predecoded fast interpreter loop (unsp_fast.h) */#define UNSP_FAST_ATTR __attribute__((section(".iram_hot.fast")))      /* in internal instruction RAM, in the section of its own (see hot.ld) */
#define UNSP_FAST_ALLOC(n) sm_alloc(n)
#define UNSP_TR                                            /* the ahead-of-time translated firmware code (smart_tr_gen.h) */
#include <stdint.h>
#include <stddef.h>
#include <esp_cpu.h>
#define SM_NOW() esp_cpu_get_cycle_count()
#include <esp_timer.h>
#define SM_NOWSEC(c) ((double)esp_timer_get_time() * 1e-6)       /* the game's clock chip follows the wall clock: the egg hatches after a real minute even when the emulation runs slow */
#define SM_RAMSPLIT                                        /* only the real RAM stretches are allocated (36 KB, not 128 KB) */
#define SM_FAST
#define SM_NO_MAIN
#define SM_NO_FILE
#define EXPORT
#define AUDIO_RING (1 << 13)
extern void *sm_alloc(size_t n);
#define SM_ALLOC(n) sm_alloc(n)
#include "smart_flash.h"
#include "smart_lib.h"
/* RAM below the I/O block is handled inline (no call): the interpreter's memory accesses are mostly there */
#define UNSP_RD(c, a) (((a) < RAM_FAST_N) ? RAM_FAST_RD(a) : (((a) >= 0x9000u) ? fl_rd((a) - 0x9000u) : rd((c), (a))))      /* RAM and the flash image (code and tables) are read inline; only the I/O blocks call */
#define UNSP_WR(c, a, v) do { if ((a) < RAM_FAST_N) RAM_FAST_WR(a, v); else wr((c), (a), (v)); } while (0)
#include "unsp_core_impl.h"

/* the translated code's memory accesses (smart_tr_chunk.h) */
IRAM_ATTR uint16_t tr_mem_rd(UnspCore *c, uint32_t a) { a &= 0x3fffffu; return a < RAM_FAST_N ? RAM_FAST_RD(a) : c->rd(c, a); }
IRAM_ATTR void tr_mem_wr(UnspCore *c, uint32_t a, uint16_t v) { a &= 0x3fffffu; if (a < RAM_FAST_N) RAM_FAST_WR(a, v); else c->wr(c, a, v); }
