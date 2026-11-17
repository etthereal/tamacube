/* common prologue of the generated smart_tr_N.c files (separate translation units: the compiler handles several moderate files far better than one 5 MB file) */
#pragma GCC optimize ("Os")
#include <stdint.h>
#include "unsp_core.h"
#ifdef ESP_PLATFORM
#include <esp_attr.h>
#define TR_STR2(x) #x
#define TR_STR(x) TR_STR2(x)
#define TR_HOT __attribute__((section(".iram_hot." TR_STR(__COUNTER__))))      /* the translated functions live in internal instruction RAM (own section: see smart216/hot.ld): the flash cache is far too small for them */
#endif
#ifndef TR_HOT
#define TR_HOT
#endif
#ifdef ESP_PLATFORM
#define TR_COUNT(n)                                        /* the instruction count is only a statistic: on the board the code is smaller and faster without it */
#else
#define TR_COUNT(n) c->instr += (n)
#endif
#ifdef ESP_PLATFORM
#define SM_RAMSPLIT
#endif
#include "smart_ram.h"
#ifdef UNSP_TRVERIFY
uint16_t tr_rd_log(UnspCore *c, uint32_t a); void tr_wr_log(UnspCore *c, uint32_t a, uint16_t v);
#define TR_RD(c, a) tr_rd_log(c, a)
#define TR_WR(c, a, v) tr_wr_log(c, a, v)
#elif defined(ESP_PLATFORM)
#define TR_MEM_CALLS
uint16_t tr_mem_rd(UnspCore *c, uint32_t a); void tr_mem_wr(UnspCore *c, uint32_t a, uint16_t v);
#else
#define TR_RD(c, a) (((a) < RAM_FAST_N) ? RAM_FAST_RD(a) : (c)->rd((c), (a)))
#define TR_WR(c, a, v) do { if ((a) < RAM_FAST_N) RAM_FAST_WR(a, v); else (c)->wr((c), (a), (v)); } while (0)
#endif
#include "unsp_tr.h"
#include "smart_tr_head.h"
