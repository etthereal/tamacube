// The C machine: memory map, power, the frame, and the host interface (pix_machine.h).
//
// Memory (4 KB pages; "sparse" = a page exists only once something other than 0 was written into it):
//   0x00000000  64 KB   program RAM: the host's copy of flash 0x1000..0x10FFF (refilled at every power-up)
//   0x00010000 192 KB   the rest of the program RAM (to 0x3FFFF), sparse: see README "The C machine" (the Fridge)
//   0x08000000  64 KB   the mask ROM stand-in (pixpc.mask_rom), read only
//   0x10000000   1 MB   flash cache window: flash 0x11000..0x110FFF through flash_page(), read only (README "The C machine")
//   0x18000000 256 KB   fast RAM, sparse
//   0x20000000   4 KB   small RAM, sparse
//   0x30000000   8 MB   RAM, sparse
//   0x60000000   8 MB   the flash, through the host's flash_page()
#include <string.h>
#include "pix_internal.h"

#ifdef PIX_STATE_PTR
PixState *pix_state_mem;
#else
PixState M;
#endif
PixHost H;
static int started;                 // pix_init() has run (there may be RAM pages to give back)
static int qr_host;                 // pix_qr_host(): a host setting, kept across pix_init, not machine state

uint32_t pix_state_bytes(void) { return (uint32_t)sizeof(PixState); }

#define IDLE_LOOP 0x6258u           // the FreeRTOS idle task of the Pix Party firmware (also used for an unknown ROM)
#define FLASH_ID 0x00c84017u        // what the mask ROM's flash routine reports (pixpc.FLASH_ID)

// The firmwares this machine knows, by rom_id (CRC-32 of flash 0x1000..0x20FFF; README "A second ROM"): the FreeRTOS idle
// task's loop, the loops that only wait for something an interrupt changes (README "Waiting loops": the start-up's wait
// for the logo melody to end, and the main loop's wait for the next game step), and the natives read from that firmware.
static const uint32_t party_points[] = {0xC92, 0x9BA};
static const uint32_t v3_points[] = {0xC8A, 0x9BA};     // v3: the same two loops (README "A second ROM")
// deleted: FreeRTOS's uxDeletedTasksWaitingCleanUp, which the idle loop's first instruction (bl 0x6204 / 0x62E4) works
// off; while it is not 0 the idle loop runs (arm_idle_unless).
typedef struct { uint32_t id, idle_loop; const uint32_t *points; unsigned npoints; int (*natives)(void); uint32_t deleted; } RomInfo;
static const RomInfo roms[] = {
    {PIX_ROM_ID_PARTY, 0x6258u, party_points, 2, arm_natives_pix_party, 0x300012e8u},
    {PIX_ROM_ID_V3, 0x6338u, v3_points, 2, arm_natives_pix_v3, 0x300011e4u},
};
static const RomInfo *rom_info(void) {
    for (unsigned i = 0; i < sizeof roms / sizeof roms[0]; i++) if (roms[i].id == M.rom_id) return &roms[i];
    return 0;
}

void idle_apply(void) {
    const RomInfo *r = rom_info();
    arm_idle_clear();
    arm_idle_unless(r ? r->deleted : 0);
    if (!r) return;
    if (M.idle_skips)
        for (unsigned i = 0; i < r->npoints; i++) arm_idle_add(r->points[i]);
    if (M.natives) r->natives();
    if (qr_host) arm_natives_qr(r->id == PIX_ROM_ID_V3);      // the host's QR hook, with or without the natives
}

// ---------------------------------------------------------------- pages

static uint8_t *flash_pg(uint32_t n) {
    if (n >= PIX_FLASH_PAGES) return 0;
    if (!M.pg_flash[n] && H.flash_page) { M.n_flash_cb++; M.pg_flash[n] = H.flash_page(H.ctx, n); if (M.pg_flash[n]) M.flash_loaded++; }
    return M.pg_flash[n];
}

// The slot of a sparse page, or 0.
uint8_t **ram_slot(uint32_t page) {
    uint32_t i;
    if ((i = page - PIX_BOOT_BYTES) < 0x40000u - PIX_BOOT_BYTES) return &M.pg_prog[i >> 12];
    if ((i = page - 0x18000000u) < 0x40000u) return &M.pg_fast[i >> 12];
    if ((i = page - 0x20000000u) < 0x1000u) return &M.pg_small[0];
    if ((i = page - 0x30000000u) < 0x800000u) return &M.pg_ram[i >> 12];
    return 0;
}

// ---- the picture-skip test (pix_picture_same): the RAM pages the last picture read are noted; the first write into one
// (armmem_noted), a new page among them, a flash write or anything that replaces memory wholesale makes the picture stale.
// The picture unit's own memory is the exception: the firmware rewrites it every frame, mostly with what was there, so a
// write there only says "compare": pix_picture_same compares the pages written since (4 KB each) with a copy, and a new
// picture copies only the pages written since the last copy (all of them when writes went unwatched).
// Not part of the state: a loaded machine starts stale.
#define NOTE_PAGES (64 + 64 + 1 + 2048 + 7)
#define NOTE_PPU 2177
static uint32_t note_bits[(NOTE_PAGES + 31) / 32];
static int notes_on, pic_stale = 1, copy_valid;
static uint32_t ppu_dirty, ppu_since_copy;    // picture unit pages written since the picture / since the copy (bit per page)
static int note_ix(uint32_t page) {
    uint32_t i;
    if (page < 0x40000u) return (int)(page >> 12);
    if ((i = page - 0x18000000u) < 0x40000u) return 64 + (int)(i >> 12);
    if (page == 0x20000000u) return 128;
    if ((i = page - 0x30000000u) < 0x800000u) return 129 + (int)(i >> 12);
    if ((i = page - 0x40051000u) < PPU_BYTES) return NOTE_PPU + (int)(i >> 12);
    return -1;
}
static int noted(uint32_t page) { int i = note_ix(page); return i >= 0 && (note_bits[i >> 5] >> (i & 31) & 1); }
// A picture in two steps (pix_picture_begin / pix_picture_finish565): between them the picture is "in flight", and what it
// reads may not change. The picture unit's memory and registers it has as a copy; the program's pages it reads are all
// noted by its first step, so the first write into one comes through pic_changed() like every other change to what a
// picture is made of, and that waits for the drawing (PixHost.picture_wait) before the notes go and the write is made.
static volatile int pic_inflight;           // begun, and the host has not been asked to wait for it since
static volatile int pic_drawing;            // inside the second step (on whichever thread)
static uint32_t pic_missed, pic_waits;
void pic_wait(void) {
    if (!pic_inflight) return;
    if (H.picture_wait) { pic_waits++; H.picture_wait(H.ctx); }
    pic_inflight = 0;
}
void pic_changed(void) {                    // the picture held is stale; the notes go (the next picture makes new ones)
    pic_wait();
    pic_stale = 1; copy_valid = 0;
    if (notes_on) { notes_on = 0; memset(note_bits, 0, sizeof note_bits); }
}
void armmem_noted(uint32_t page) {
    int i = note_ix(page);
    if (i >= NOTE_PPU) { note_bits[i >> 5] &= ~(1u << (i & 31)); ppu_dirty |= 1u << (i - NOTE_PPU); ppu_since_copy |= 1u << (i - NOTE_PPU); return; }
    pic_changed();
}
void pic_note(uint32_t page) {              // the picture being made reads this page
    int i = note_ix(page);
    if (i < 0 || (note_bits[i >> 5] >> (i & 31) & 1)) return;
    if (pic_drawing) { pic_missed++; return; }      // the first step notes everything: this would be its mistake
    note_bits[i >> 5] |= 1u << (i & 31);
    arm_tlb_drop(page);                     // a pointer the core keeps for writing would miss the note
}
void pic_notes_start(void) {
    memset(note_bits, 0, sizeof note_bits); notes_on = 1; pic_stale = 0;
    if (!copy_valid) memcpy(M.pic_ppu, M.ppu, PPU_BYTES);
    else for (uint32_t i = 0; i < PPU_BYTES / 4096; i++) if (ppu_since_copy >> i & 1) memcpy(M.pic_ppu + 4096 * i, M.ppu + 4096 * i, 4096);
    copy_valid = 1; ppu_dirty = ppu_since_copy = 0;
}
int pic_is_stale(void) {
    if (pic_stale) return 1;
    if (ppu_dirty) {
        for (uint32_t i = 0; i < PPU_BYTES / 4096; i++)
            if ((ppu_dirty >> i & 1) && memcmp(M.pic_ppu + 4096 * i, M.ppu + 4096 * i, 4096)) {
                pic_stale = 1;      // not pic_changed(): a picture in flight has its copy of this memory, and the notes on
                return 1;           // the program's pages must stay until it is drawn. The copy stays good too: every page
            }                       // of this memory written since it is in ppu_since_copy, and the next picture copies those
        for (uint32_t i = 0; i < PPU_BYTES / 4096; i++)  // the same after all: listen again
            if (ppu_dirty >> i & 1) pic_note(0x40051000u + 4096 * i);
        ppu_since_copy &= ~ppu_dirty; ppu_dirty = 0;
    }
    return 0;
}

uint8_t *armmem_lookup(uint32_t page, int *kind, int *area) {
    uint32_t i;
    M.n_lookup++;
    *kind = ARMMEM_NONE; *area = page >> 24;
    switch (page >> 24) {
    case 0x00:
        if (page < PIX_BOOT_BYTES) { *kind = notes_on && noted(page) ? ARMMEM_RAM_NOTE : ARMMEM_RAM; return M.boot + page; }
        break;                      // 0x10000..0x3FFFF: the rest of the program RAM, sparse
    case 0x08:
        if ((i = page - 0x08000000u) >= 0x10000u) return 0;
        *kind = ARMMEM_RO;
        i >>= 12;
        return i == 1 ? M.mrom_1 : i == 6 ? M.mrom_6 : i == 15 ? M.mrom_f : M.mrom_bkpt;
    case 0x10:
        if ((i = page - 0x10000000u) >= 0x100000u || (M.window_probe && page >= M.window_probe)) return 0;
        {
            uint8_t *p = flash_pg((0x11000u + i) >> 12);
            if (p) *kind = ARMMEM_RO;
            return p;
        }
    case 0x40:                      // the picture unit's memory (0x40051000..0x40057FFF): plain memory, as pixhw.Ram
        if ((i = page - 0x40051000u) < PPU_BYTES) { *kind = notes_on && noted(page) ? ARMMEM_RAM_NOTE : ARMMEM_RAM; return M.ppu + i; }
        return 0;
    case 0x60:
        if ((i = page - 0x60000000u) >= PIX_FLASH_BYTES) return 0;
        {
            uint8_t *p = flash_pg(i >> 12);
            if (p) *kind = ARMMEM_FLASH;
            return p;
        }
    }
    uint8_t **s = ram_slot(page);
    if (!s) return 0;
    *kind = *s ? (notes_on && noted(page) ? ARMMEM_RAM_NOTE : ARMMEM_RAM) : ARMMEM_ZERO;
    return *s;
}

void armmem_alloc(uint32_t page) {
    uint8_t **s = ram_slot(page);
    if (!s || *s) return;
    if (notes_on && noted(page)) pic_changed();     // a page of zeros the picture read is about to hold something else
    if (M.drop_cache_ram && page - 0x30700000u < 0x100000u) { M.cache_ram_writes++; return; }
    M.n_ram_cb++;
    *s = H.ram_page_at ? H.ram_page_at(H.ctx, page) : H.ram_page ? H.ram_page(H.ctx) : 0;
    if (!*s) { M.ram_pages_lost++; return; }
    if (++M.ram_pages > M.ram_pages_peak) M.ram_pages_peak = M.ram_pages;
}

int armmem_dropped(uint32_t page, uint32_t n) {
    uint8_t **s = ram_slot(page);
    if (!s || *s || !(M.drop_cache_ram && page - 0x30700000u < 0x100000u)) return 0;
    if (!n) return 1;                               // (n = 0: only asks)
    if (notes_on && noted(page)) pic_changed();     // (as the first of the n calls; the others find the notes gone)
    M.cache_ram_writes += n;
    return 1;
}

void armmem_flash_written(uint32_t addr) {
    uint32_t n = (addr - 0x60000000u) >> 12;
    if (n < PIX_FLASH_PAGES) M.flash_dirty[n >> 3] |= (uint8_t)(1 << (n & 7));
    pic_changed();                          // the picture may come from the flash (window or direct)
}

void flash_erase(uint32_t at, uint32_t n) {     // pixhw.FlashCtl: fills with 0xFF (as much as is inside the flash)
    for (uint32_t a = at; a < at + n && a < PIX_FLASH_BYTES; a = (a & ~0xfffu) + 0x1000) {
        uint8_t *p = flash_pg(a >> 12);
        uint32_t end = (a & ~0xfffu) + 0x1000;
        if (end > at + n) end = at + n;
        if (p) memset(p + (a & 0xfff), 0xff, end - a);
        armmem_flash_written(0x60000000u + a);
    }
}

static int area_of(uint32_t a, uint32_t *end) {     // 1 and where the piece of memory holding a ends, or 0
    static const uint32_t map[7][2] = {{0x00000000u, 0x40000u}, {0x08000000u, 0x10000u}, {0x10000000u, 0x100000u},
                                       {0x18000000u, 0x40000u}, {0x20000000u, 0x1000u}, {0x30000000u, 0x800000u},
                                       {0x60000000u, PIX_FLASH_BYTES}};
    for (int i = 0; i < 7; i++)
        if (a - map[i][0] < map[i][1]) { *end = map[i][0] + map[i][1]; return 1; }
    return 0;
}

int mem_mapped(uint32_t a, uint32_t n) {
    if (!n) return 1;
    uint32_t end;
    if (!area_of(a, &end)) return 0;
    if (end && (uint64_t)a + n > end) return 0;
    return 1;
}

int mem_read(uint32_t a, uint8_t *out, uint32_t n) { return arm_read(a, out, n); }

// ---------------------------------------------------------------- power

static void load_code(void) {
    for (uint32_t i = 0; i < PIX_BOOT_BYTES; i += 4096) {
        uint8_t *p = flash_pg((0x1000 + i) >> 12);
        if (p) memcpy(M.boot + i, p, 4096); else memset(M.boot + i, 0, 4096);
    }
}

static void free_pages(uint8_t **pg, int n) {
    pic_changed();
    for (int i = 0; i < n; i++)
        if (pg[i]) { if (H.ram_free) H.ram_free(H.ctx, pg[i]); pg[i] = 0; }
}

void ram_free_all(void) {
    free_pages(M.pg_prog, 48); free_pages(M.pg_fast, 64); free_pages(M.pg_small, 1); free_pages(M.pg_ram, 2048);
    M.ram_pages = 0;
    arm_tlb_flush();
}

uint8_t *flash_page_of(uint32_t n) { return flash_pg(n); }

// The chip as it is when power comes on: RAM empty, code loaded from the flash as it is now, CPU at reset. The flash,
// the clock and the clock chip, the inputs and the counts carry over (pixhw.power_on).
static void power_up(void) {
    M.cycles_before += arm_cycles();
    arm_init();
    arm_qr_drop();                  // a payload given for the code reader does not outlive the toy's power
    free_pages(M.pg_prog, 48); free_pages(M.pg_fast, 64); free_pages(M.pg_small, 1); free_pages(M.pg_ram, 2048);
    M.ram_pages = 0;
    load_code();
    arm_tlb_flush();
    hw_reset();
    snd_reset();
    arm_set_mmio(hw_mmio_rd, hw_mmio_wr);
    arm_idle_at(rom_info() ? rom_info()->idle_loop : IDLE_LOOP);
    idle_apply();
    arm_reset(0);
}

static void mask_rom(void) {    // pixpc.mask_rom: BKPT everywhere but three things the firmware uses
    for (int i = 0; i < 4096; i += 2) { M.mrom_bkpt[i] = 0x00; M.mrom_bkpt[i + 1] = 0xbe; }
    memcpy(M.mrom_1, M.mrom_bkpt, 4096); memcpy(M.mrom_6, M.mrom_bkpt, 4096); memcpy(M.mrom_f, M.mrom_bkpt, 4096);
    static const uint8_t chipid[4] = {0xd9, 0x48, 0xd6, 0x99};                  // 0xFFF8: 0x99D648D9
    memcpy(M.mrom_f + 0xff8, chipid, 4);
    const uint8_t flash[8] = {0x00, 0x48, 0x70, 0x47, FLASH_ID & 0xff, (FLASH_ID >> 8) & 0xff, (FLASH_ID >> 16) & 0xff, FLASH_ID >> 24};
    memcpy(M.mrom_6 + 0x03c, flash, 8);                                         // 0x603C: ldr r0, [pc]; bx lr; .word id
    static const uint8_t fatal[4] = {0x00, 0x20, 0x70, 0x47};                   // 0x1490: movs r0, #0; bx lr
    memcpy(M.mrom_1 + 0x490, fatal, 4);
}

// ---------------------------------------------------------------- the frame (pixhw.frame)

#define DISP 0x40050000u

// The picture unit's blanking: up for the last sixteenth of each frame (reads of +0xB4 bit 1 see it besides the flag that
// write 1 clears; pixhw.Display). Not machine state: it is only up inside run_frame.
int hw_disp_blank;
static int run_frame(void) {
    uint32_t n = hw_cpu_hz() / FPS;
    if (!(io_get(DISP + 0xb0) & 2)) io_set(DISP + 0xb4, io_get(DISP + 0xb4) & ~2u);
    hw_disp_blank = 0;
    int why = hw_capture_run(n - n / 16);
    io_set(DISP + 0xb4, io_get(DISP + 0xb4) | 2);   // with the interrupt off the firmware polls the flag: it is up for
    hw_disp_blank = 1;
    if (io_get(DISP + 0xb0) & 2) arm_irq(4, 1);     // the last sixteenth of the frame and drops by itself
    why = why ? why : hw_capture_run(n / 16);
    hw_disp_blank = 0;
    return why;
}

int pix_frame(void) {
    M.clock += PIX_FRAME_TICKS;
    M.frames++;
    if (!M.power_on) {
        if (!(M.down || M.shutter || hw_rtc_interrupt())) { snd_frame_off(); return 0; }
        power_up();
    }
    int why = run_frame();
    snd_trim();
    return M.power_on ? why : 0;        // the stop that switching off causes is not an error
}

// ---------------------------------------------------------------- the host interface

int pix_init(const PixHost *host, uint8_t *boot, int64_t seconds) {
    if (!host || !host->flash_page || !boot) return -1;
#ifdef PIX_STATE_PTR
    if (!host->state || ((uintptr_t)host->state & 7)) return -2;
#endif
    if (started) { free_pages(M.pg_prog, 48); free_pages(M.pg_fast, 64); free_pages(M.pg_small, 1); free_pages(M.pg_ram, 2048); }
#ifdef PIX_STATE_PTR
    pix_state_mem = (PixState *)host->state;
#endif
    memset(&M, 0, sizeof M);
    H = *host;
    started = 1;
    M.boot = boot;
    M.audio_rate = host->audio_rate ? host->audio_rate : 48000;
    M.idle_skips = 1;
    M.natives = 1;
    for (uint32_t n = 1; n <= 0x20; n++) { uint8_t *p = flash_pg(n); if (p) M.rom_id = crc32_update(M.rom_id, p, 4096); }
    mask_rom();
    for (int i = 0; i < 8; i++) M.adc_level[i] = 0x3ff;
    M.clock = seconds * (int64_t)PIX_TICKS_PER_SECOND;
    arm_init();         // so that power_up() counts no cycles from an earlier machine
    power_up();
    M.cycles_before = 0;
    return 0;
}

uint64_t pix_count(int which) {
    switch (which) {
    case PIX_COUNT_LOOKUP: return M.n_lookup;
    case PIX_COUNT_FLASH_PAGE: return M.n_flash_cb;
    case PIX_COUNT_RAM_PAGE: return M.n_ram_cb;
    }
    return arm_count(which);
}

void pix_natives(int on) { M.natives = on != 0; idle_apply(); }

void pix_idle_skips(int on) { M.idle_skips = on != 0; idle_apply(); }
int pix_idle_points(uint32_t *out, int max) {
    int n = 0;
    const RomInfo *r = rom_info();
    if (M.idle_skips && r)
        for (unsigned i = 0; i < r->npoints; i++) { if (n < max) out[n] = r->points[i]; n++; }
    return n;
}
uint32_t pix_rom_id(void) { return M.rom_id; }
int pix_rom(void) { return M.rom_id == PIX_ROM_ID_PARTY ? PIX_ROM_PARTY : M.rom_id == PIX_ROM_ID_V3 ? PIX_ROM_V3 : PIX_ROM_UNKNOWN; }
uint32_t pix_idle_loop(void) { return rom_info() ? rom_info()->idle_loop : IDLE_LOOP; }

void pix_drop_cache_ram(int drop) { M.drop_cache_ram = drop != 0; }
void pix_camera_fps(int fps) { hw_camera_fps(fps); }
void pix_qr_host(int on) { qr_host = on != 0; idle_apply(); }
int pix_qr_give(const uint8_t *payload, uint32_t n) { return arm_qr_give(payload, n); }
int pix_qr_waiting(void) { return arm_qr_waiting(); }

void pix_buttons(unsigned mask) { M.down = mask & 7; M.shutter = (mask & PIX_SHUTTER) != 0; }
void pix_set_camera(const uint8_t *yuyv) { M.camera = yuyv; }
void pix_set_adc(int channel, int level) { if (channel >= 0 && channel < 8) M.adc_level[channel] = (uint16_t)(level & 0x3ff); }
int pix_power(void) { return M.power_on; }
int64_t pix_clock(void) { return M.clock; }
void pix_set_clock(int64_t ticks) { M.clock = ticks; }

void pix_rtc_get(uint8_t *regs16, int64_t *offset) {
    if (regs16) memcpy(regs16, M.rtc.regs, 16);
    if (offset) *offset = M.rtc.offset;
}
void pix_rtc_set(const uint8_t *regs16, int64_t offset) {   // as play_pix.py does on start: the countdown restarts now
    if (regs16) memcpy(M.rtc.regs, regs16, 16);
    M.rtc.offset = offset;
    M.rtc.has_timer_from = 1; M.rtc.timer_from = M.clock;
    M.rtc.has_alarm_checked = 0;
}

int pix_flash_dirty(int from) {
    for (int n = from < 0 ? 0 : from; n < PIX_FLASH_PAGES; n++)
        if (M.flash_dirty[n >> 3] & (1 << (n & 7))) return n;
    return -1;
}
void pix_flash_clean(int n) { if (n >= 0 && n < PIX_FLASH_PAGES) M.flash_dirty[n >> 3] &= (uint8_t)~(1 << (n & 7)); }
void pix_flash_forget(int n) {
    if (n < 0 || n >= PIX_FLASH_PAGES) return;
    pic_changed();
    M.pg_flash[n] = 0;
    arm_tlb_flush();
}


// what the last picture was made from, besides memory (pix_picture_same)
static const uint16_t PIC_REGS[6] = {0x00, 0x10, 0x4c, 0x6c, 0x70, 0x74};
static uint32_t pic_regs[6];
static int pic_power = -1;
static void pic_made(void) {
    pic_power = M.power_on;
    for (int i = 0; i < 6; i++) pic_regs[i] = io_get(DISP + PIC_REGS[i]);
}
int pix_picture_same(void) {
    if (pic_is_stale() || pic_power != M.power_on) return 0;
    for (int i = 0; i < 6; i++) if (pic_regs[i] != io_get(DISP + PIC_REGS[i])) return 0;
    return 1;
}

static int pic_begun_on;
void pix_picture_begin(void) {
    pic_wait();                 // one picture at a time
    pic_notes_start();
    pic_begun_on = M.power_on;
    if (pic_begun_on) ppu_prepare();
    pic_made();
    pic_inflight = 1;
}
static void pic_finish(uint16_t *out565, uint8_t *out888) {
    pic_drawing = 1;
    if (pic_begun_on) ppu_render(out565, out888);
    else if (out565) memset(out565, 0, PIX_W * PIX_H * 2);
    else memset(out888, 0, PIX_W * PIX_H * 3);
    pic_drawing = 0;
}
void pix_picture_finish565(uint16_t *out) { pic_finish(out, 0); }
void pix_picture888(uint8_t *out) { pix_picture_begin(); pic_finish(0, out); pic_inflight = 0; }
void pix_picture565(uint16_t *out) { pix_picture_begin(); pic_finish(out, 0); pic_inflight = 0; }

void pix_camera_from_rgb565(uint8_t *yuyv, const uint16_t *rgb, int w, int h) {
    // nearest-neighbour stretch to 320 x 240 and full-range BT.601 in 1/256ths (close to pixhw.yuyv, not bit-exact)
    for (int y = 0; y < PIX_CAM_H; y++)
        for (int x = 0; x < PIX_CAM_W; x += 2) {
            int Y[2], cb = 0, cr = 0;
            for (int k = 0; k < 2; k++) {
                uint16_t v = rgb[(y * h / PIX_CAM_H) * w + (x + k) * w / PIX_CAM_W];
                int r = (v >> 11) * 255 / 31, g = (v >> 5 & 63) * 255 / 63, b = (v & 31) * 255 / 31;
                int yy = (77 * r + 150 * g + 29 * b + 128) >> 8;
                Y[k] = yy;
                cb += 128 * 256 + 144 * (b - yy); cr += 128 * 256 + 183 * (r - yy);
            }
            uint8_t *o = yuyv + (y * PIX_CAM_W + x) * 2;
            cb = (cb / 2 + 128) >> 8; cr = (cr / 2 + 128) >> 8;
            o[0] = (uint8_t)Y[0]; o[1] = (uint8_t)(cb < 0 ? 0 : cb > 255 ? 255 : cb);
            o[2] = (uint8_t)Y[1]; o[3] = (uint8_t)(cr < 0 ? 0 : cr > 255 ? 255 : cr);
        }
}

uint64_t pix_stat(int which) {
    switch (which) {
    case PIX_STAT_CYCLES: return M.cycles_before + arm_cycles();
    case PIX_STAT_IDLE_CYCLES: return arm_idle_cycles();
    case PIX_STAT_RAM_PAGES: return M.ram_pages;
    case PIX_STAT_RAM_PAGES_PEAK: return M.ram_pages_peak;
    case PIX_STAT_POWER_OFFS: return M.power_offs;
    case PIX_STAT_ERASES: return M.erases;
    case PIX_STAT_CAMERA_FRAMES: return M.cap.frames;
    case PIX_STAT_SCALER_FRAMES: return M.sc.frames;
    case PIX_STAT_IO_SLOTS: return M.io_used;
    case PIX_STAT_IO_LOST: return M.io_lost;
    case PIX_STAT_FLASH_PAGES_LOADED: return M.flash_loaded;
    case PIX_STAT_FRAMES: return M.frames;
    case PIX_STAT_RAM_PAGES_LOST: return M.ram_pages_lost;
    case PIX_STAT_INSTRUCTIONS: return M.cycles_before + arm_cycles() - arm_idle_cycles();
    case PIX_STAT_CACHE_RAM_DROPPED: return M.cache_ram_writes;
    case PIX_STAT_STATE_BYTES: return sizeof M;
    case PIX_STAT_NOTES: return M.snd.notes;
    case PIX_STAT_AUDIO_DROPPED: return M.snd.dropped;
    case PIX_STAT_AUDIO_SPLIT: return M.snd.multi;
    case PIX_STAT_PHOTOS: return M.jpeg.encoded;
    case PIX_STAT_PICTURE_MISSES: return pic_missed;
    case PIX_STAT_PICTURE_WAITS: return pic_waits;
    case PIX_STAT_DECODES: return M.jdec.decoded;
    case PIX_STAT_DECODE_STRIPS: return M.jdec.strips;
    }
    return 0;
}

uint32_t pix_io(uint32_t addr) { return io_get(addr); }

int pix_ram_pages(uint32_t *out, int max) {
    int k = 0;
    for (uint32_t i = 0; i < 48; i++) if (M.pg_prog[i]) { if (k < max) out[k] = PIX_BOOT_BYTES + (i << 12); k++; }
    for (uint32_t i = 0; i < 64; i++) if (M.pg_fast[i]) { if (k < max) out[k] = 0x18000000u + (i << 12); k++; }
    if (M.pg_small[0]) { if (k < max) out[k] = 0x20000000u; k++; }
    for (uint32_t i = 0; i < 2048; i++) if (M.pg_ram[i]) { if (k < max) out[k] = 0x30000000u + (i << 12); k++; }
    return k;
}

PIX_API void pix_test_yuv(uint16_t *out) { hw_test_yuv(out, 0); }
PIX_API void pix_test_yuv_exact(uint16_t *out) { hw_test_yuv(out, 1); }     // the float32 arithmetic step by step

PIX_API uint32_t pix_test_mmio(int write, uint32_t a, uint32_t size, uint32_t v) {     // tests: a hardware access as the CPU makes it
    if (write) { hw_mmio_wr(a, size, v); return 0; }
    return hw_mmio_rd(a, size);
}

void pix_window_probe(uint32_t from) { M.window_probe = from; arm_tlb_flush(); pic_changed(); }
void pix_access_counts(uint32_t *out) {
    memcpy(out, M.hook_count, sizeof M.hook_count);
    out[36] = M.mmio_unaligned; out[37] = M.mmio_straddle;
}
