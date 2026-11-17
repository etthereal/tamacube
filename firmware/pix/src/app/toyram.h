// The toy's RAM: 4 KB pages handed to the core (PixHost.ram_page_at / ram_free). The core asks for a page the first time the toy writes
// something other than 0 into one; at every power-up of the toy all of them come back.
// Two pools, each one block taken at start-up (not a malloc per page: thousands of small blocks would cut the heap up):
//  * internal RAM, for the toy's fast RAM (0x18000000..0x1803FFFF: its stacks and sprite data, about 35 pages in use and 8 to 24% of
//    its data accesses on the core's checked path): as many pages as fit while INTERNAL_KEPT_FREE stays free for the rest of the board;
//  * PSRAM for everything else, and for fast-RAM pages once the internal pool is used up.
// When the PSRAM pool is used up the core loses the write that wanted a page (PIX_STAT_RAM_PAGES_LOST): the app then stops the toy with
// a message rather than let it run on wrong memory.
#pragma once
#include <Arduino.h>

bool toyRamBegin(int psramPages);           // takes the PSRAM block; false: no memory for it
void toyRamAddInternal(int maxPages);       // then the internal one, last of all at start-up (everything else needs internal RAM first)
uint8_t *toyRamPageAt(void *ctx, uint32_t addr);
void toyRamFree(void *ctx, uint8_t *page);
int toyRamPages();          // the PSRAM pool's size in pages
int toyRamUsed();           // pages in use from it
int toyRamInternalPages();  // the internal pool's size
int toyRamInternalUsed();
