// A host for the C machine on the PC (not part of the core): the flash is the caller's 8 MB buffer, RAM pages come
// from malloc. Used by pixc.py through the DLL. Built with PIX_STATE_PTR it also gives the machine's state from malloc.
#include <stdlib.h>
#include <string.h>
#include "pix_machine.h"

static uint8_t *flash;
static uint8_t boot[PIX_BOOT_BYTES];
static uint32_t pages_out, fast_pages_out;

static uint8_t *flash_page(void *ctx, uint32_t n) { (void)ctx; return n < PIX_FLASH_PAGES ? flash + (n << 12) : 0; }
static uint8_t *ram_page_at(void *ctx, uint32_t addr) {
    (void)ctx;
    uint8_t *p = calloc(1, 4096);
    if (p) { pages_out++; if (addr >> 24 == 0x18) fast_pages_out++; }
    return p;
}
static void ram_free(void *ctx, uint8_t *p) { (void)ctx; free(p); pages_out--; }

// A picture in two steps, the second as late as it may be (a test of pix_picture_begin: on the board the second step
// runs on another thread). pixpc_lazy_begin() after a frame; the machine then runs on; pixpc_lazy_take(out) draws the
// picture if the machine has not already had to wait for it (picture_wait, which draws it there and then) and gives it.
// It returns how many times in all a picture had to be drawn early.
static uint16_t lazy_picture[128 * 128];       // pix_picture565: 128 x 128
static int lazy_pending;
static uint32_t lazy_early;
static void lazy_wait(void *ctx) {
    (void)ctx;
    if (lazy_pending) { pix_picture_finish565(lazy_picture); lazy_pending = 0; lazy_early++; }
}
PIX_API void pixpc_lazy_begin(void) { lazy_wait(0); pix_picture_begin(); lazy_pending = 1; }
PIX_API uint32_t pixpc_lazy_take(uint16_t *out) {
    if (lazy_pending) { pix_picture_finish565(lazy_picture); lazy_pending = 0; }
    memcpy(out, lazy_picture, sizeof lazy_picture);
    return lazy_early;
}

PIX_API int pixpc_start(uint8_t *flash8mb, int64_t seconds, uint32_t audio_rate) {
    static PixHost h;
    h.ctx = 0; h.flash_page = flash_page; h.ram_page_at = ram_page_at; h.ram_free = ram_free; h.audio_rate = audio_rate;
    h.picture_wait = lazy_wait;
#ifdef PIX_STATE_PTR
    static void *state;
    if (!state) state = calloc(1, pix_state_bytes());
    h.state = state;
#endif
    flash = flash8mb;
    return pix_init(&h, boot, seconds);
}

PIX_API uint32_t pixpc_pages_out(void) { return pages_out; }
PIX_API uint32_t pixpc_fast_pages_out(void) { return fast_pages_out; }    // given out for 0x18000000 since the start (not less those given back)
