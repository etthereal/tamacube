#include "toyram.h"

#include "core.h"

constexpr size_t INTERNAL_KEPT_FREE = 56 * 1024;  // the card, the codec, the tasks and the menu's small buffers need it
constexpr uint32_t FAST_RAM = 0x18000000u, FAST_RAM_BYTES = 0x40000u;

struct Pool {
  uint8_t *block = nullptr;
  uint16_t *freeList = nullptr;  // indexes of the free pages, a stack
  int pages = 0, freeCount = 0;

  bool begin(int n, uint32_t caps) {
    block = (uint8_t *)heap_caps_malloc((size_t)n * PIX_PAGE_BYTES, caps);
    freeList = (uint16_t *)heap_caps_malloc((size_t)n * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    if (!block || !freeList) {
      free(block);
      free(freeList);
      block = nullptr;
      freeList = nullptr;
      return false;
    }
    pages = freeCount = n;
    for (int i = 0; i < n; i++)
      freeList[i] = (uint16_t)(n - 1 - i);  // page 0 first
    return true;
  }
  uint8_t *take() {
    if (!freeCount)
      return nullptr;
    uint8_t *p = block + (size_t)freeList[--freeCount] * PIX_PAGE_BYTES;
    memset(p, 0, PIX_PAGE_BYTES);  // the core wants it filled with zeros
    return p;
  }
  bool owns(const uint8_t *p) const {
    return block && p >= block && p < block + (size_t)pages * PIX_PAGE_BYTES;
  }
  void give(uint8_t *p) {
    if (freeCount < pages)
      freeList[freeCount++] = (uint16_t)((p - block) / PIX_PAGE_BYTES);
  }
};

static Pool psram, internal;

bool toyRamBegin(int psramPages) {
  return psram.begin(psramPages, MALLOC_CAP_SPIRAM);
}

void toyRamAddInternal(int internalPagesMax) {
  const size_t freeNow = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  int n = 0;
  if (freeNow > INTERNAL_KEPT_FREE)
    n = (int)min<size_t>((freeNow - INTERNAL_KEPT_FREE) / PIX_PAGE_BYTES, largest / PIX_PAGE_BYTES);
  n = min(n, internalPagesMax);
  while (n > 0 && !internal.begin(n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT))
    n--;
  Serial.printf("[pix] toy RAM: %d pages in PSRAM, %d in internal RAM for its fast RAM\n", psram.pages, internal.pages);
}

uint8_t *toyRamPageAt(void *, uint32_t addr) {
  uint8_t *p = nullptr;
  if (addr - FAST_RAM < FAST_RAM_BYTES)
    p = internal.take();
  return p ? p : psram.take();
}

void toyRamFree(void *, uint8_t *page) {
  if (internal.owns(page))
    internal.give(page);
  else if (psram.owns(page))
    psram.give(page);  // anything else is not ours: never put it on a list
}

int toyRamPages() {
  return psram.pages;
}
int toyRamUsed() {
  return psram.pages - psram.freeCount;
}
int toyRamInternalPages() {
  return internal.pages;
}
int toyRamInternalUsed() {
  return internal.pages - internal.freeCount;
}
