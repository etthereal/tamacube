/* The Smart's 16 MB flash image lives on the SD card; the emulator reads it a 4 KB page (2048 words) at a time through this cache (pages are loaded on first use by fl_load in smart216.ino). */
#ifndef SMART_FLASH_H
#define SMART_FLASH_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
extern uint16_t **fl_tbl;  /* 4096 entries, on the heap: the translated code needs the linker's internal RAM segment */
extern uint8_t *fl_dirty; extern volatile uint8_t fl_any_dirty;
uint16_t *fl_load(uint32_t page);
#ifdef __cplusplus
}
#endif
static inline uint16_t fl_rd(uint32_t w) { uint16_t *p = fl_tbl[w >> 11]; if (__builtin_expect(!p, 0)) p = fl_load(w >> 11); return p[w & 2047]; }
static inline void fl_wr(uint32_t w, uint16_t v) { uint16_t *p = fl_tbl[w >> 11]; if (__builtin_expect(!p, 0)) p = fl_load(w >> 11); fl_dirty[w >> 11] = 1; fl_any_dirty = 1; p[w & 2047] = v; }
#define FL_RD(w) fl_rd(w)
#define FL_WR(w, v) fl_wr((w), (v))
#endif
