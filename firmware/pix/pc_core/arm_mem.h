// What arm_core.c asks of the machine when it is built with ARM_PAGED_MEM (pix_cpu.c): memory in 4 KB pages.
#ifndef ARM_MEM_H
#define ARM_MEM_H
#include <stdint.h>

enum {
    ARMMEM_NONE = 0,    // not memory: hardware registers, or nothing
    ARMMEM_RO,          // read only (the mask ROM)
    ARMMEM_RAM,
    ARMMEM_FLASH,       // NOR flash: a write can only clear bits
    ARMMEM_ZERO,        // RAM page that does not exist yet: reads 0; the first write of something other than 0 creates it
    ARMMEM_RAM_NOTE,    // since 11 Nov: RAM whose next write the machine wants to hear of (armmem_noted), then plain RAM again
};

// The page at `page` (a multiple of 4096): its memory, or 0 (then *kind says why). *area tells pieces of memory apart:
// an access that runs from one page into the next is one access only within an area.
uint8_t *armmem_lookup(uint32_t page, int *kind, int *area);
void armmem_alloc(uint32_t page);           // the ARMMEM_ZERO page at `page` exists from now on
// since 12 Nov (set L3): when `page` is an ARMMEM_ZERO page the machine never makes (pix_drop_cache_ram), does what n
// calls of armmem_alloc would do (they only count) and returns 1; otherwise does nothing and returns 0. n = 0 only asks.
int armmem_dropped(uint32_t page, uint32_t n);
void armmem_flash_written(uint32_t addr);   // the program or the host wrote into the flash there
void arm_tlb_flush(void);                   // forget all page pointers (the machine moved or dropped pages)
// since 11 Nov: an ARMMEM_RAM_NOTE page is being written (by the program or the host's arm_write), before the write; the
// core then forgets its pointer, so the machine's next answer for the page counts. arm_tlb_drop forgets one page's pointer.
void armmem_noted(uint32_t page);
void arm_tlb_drop(uint32_t page);

#endif
