// Saving and loading the machine's state as a stream (pix_machine.h, "since 2026-11-11 15:00").
//
// Layout: header (8 words: magic, layout, ROM, bytes of PixState, bytes of the ARM core's state, sample rate, RAM pages,
// 0), the ARM core's state, PixState as it is in memory, the program RAM (64 KB), then per RAM page that holds something
// other than zeros its address and its 4096 bytes, then a CRC-32 of all that. PixState holds pointers (host pages,
// the program RAM buffer, the camera picture); on load they are kept as the running machine has them, never taken from
// the stream, as are the host's settings (sample rate, pix_drop_cache_ram, the window probe) and the flash bookkeeping.
#include <stddef.h>
#include <string.h>
#include "pix_internal.h"

// a layout number: what must be equal for a state to fit this build
#define LAYOUT (4u << 24 ^ (uint32_t)sizeof(PixState) ^ (uint32_t)sizeof(void *) << 20)   // 3: the photo (JPEG encoder, panel read-back); 4: the album (JPEG decoder)

uint32_t crc32_update(uint32_t crc, const void *data, uint32_t n) {
    static const uint32_t t[16] = {0x00000000, 0x1DB71064, 0x3B6E20C8, 0x26D930AC, 0x76DC4190, 0x6B6B51F4, 0x4DB26158,
                                   0x5005713C, 0xEDB88320, 0xF00F9344, 0xD6D6A3E8, 0xCB61B38C, 0x9B64C2B0, 0x86D3D2D4,
                                   0xA00AE278, 0xBDBDF21C};
    const uint8_t *p = (const uint8_t *)data;
    crc = ~crc;
    while (n--) { crc ^= *p++; crc = (crc >> 4) ^ t[crc & 15]; crc = (crc >> 4) ^ t[crc & 15]; }
    return ~crc;
}

static int page_zero(const uint8_t *p) {
    for (int i = 0; i < 4096; i++) if (p[i]) return 0;
    return 1;
}

// Every RAM page with something in it, in address order: calls f(address, page) and counts them.
static uint32_t pages(int (*f)(uint32_t a, uint8_t *p, void *ctx), void *ctx, int *err) {
    static const struct { uint32_t base, n; } areas[4] = {{0x00010000u, 48}, {0x18000000u, 64}, {0x20000000u, 1}, {0x30000000u, 2048}};
    uint32_t k = 0;
    for (int i = 0; i < 4; i++)
        for (uint32_t j = 0; j < areas[i].n; j++) {
            uint32_t a = areas[i].base + (j << 12);
            uint8_t **s = ram_slot(a);
            if (!s || !*s || page_zero(*s)) continue;
            k++;
            if (f && !*err) *err = f(a, *s, ctx);
        }
    return k;
}

uint32_t pix_state_size(void) {
    int err = 0;
    return 32 + arm_state_size() + (uint32_t)sizeof(PixState) + PIX_BOOT_BYTES + pages(0, 0, &err) * 4100 + 4;
}

typedef struct { int (*write)(void *, const void *, uint32_t); void *ctx; uint32_t crc; } Out;

static int put(Out *o, const void *d, uint32_t n) {
    o->crc = crc32_update(o->crc, d, n);
    return o->write(o->ctx, d, n);
}

static int put_page(uint32_t a, uint8_t *p, void *ctx) {
    Out *o = (Out *)ctx;
    int e = put(o, &a, 4);
    return e ? e : put(o, p, 4096);
}

int pix_state_save(int (*write)(void *ctx, const void *data, uint32_t n), void *ctx) {
    Out o = {write, ctx, 0};
    int err = 0;
    uint32_t head[8] = {PIX_STATE_MAGIC, LAYOUT, M.rom_id, (uint32_t)sizeof(PixState), arm_state_size(), M.audio_rate,
                        pages(0, 0, &err), 0};
    uint8_t cpu[1536];
    if (arm_state_size() > sizeof cpu) return -1;
    arm_state_get(cpu);
    if ((err = put(&o, head, sizeof head)) || (err = put(&o, cpu, arm_state_size()))) return err;
    for (uint32_t i = 0; i < sizeof(PixState); i += 4096) {
        uint32_t k = sizeof(PixState) - i < 4096 ? (uint32_t)sizeof(PixState) - i : 4096;
        if ((err = put(&o, (uint8_t *)&M + i, k))) return err;
    }
    if ((err = put(&o, M.boot, PIX_BOOT_BYTES))) return err;
    pages(put_page, &o, &err);
    if (err) return err;
    uint32_t crc = o.crc;
    return write(ctx, &crc, 4);
}

// ---------------------------------------------------------------- loading

typedef struct { int (*read)(void *, void *, uint32_t); void *ctx; uint32_t crc; } In;

static int get(In *in, void *d, uint32_t n) {
    if (in->read(in->ctx, d, n)) return 1;
    in->crc = crc32_update(in->crc, d, n);
    return 0;
}

// Parts of PixState that belong to the running machine and its host, not to the stream.
#define KEEP(f) {offsetof(PixState, f), sizeof(((PixState *)0)->f)}
static const struct { size_t off, n; } keep[] = {
    KEEP(boot), KEEP(pg_prog), KEEP(pg_fast), KEEP(pg_small), KEEP(pg_ram), KEEP(pg_flash), KEEP(flash_dirty), KEEP(ram_pages),
    KEEP(ram_pages_lost), KEEP(flash_loaded), KEEP(drop_cache_ram), KEEP(cache_ram_writes), KEEP(window_probe), KEEP(camera),
    KEEP(audio_rate), KEEP(rom_id), KEEP(idle_skips), KEEP(natives), KEEP(pic_ppu),
};

static int kept(size_t at) {
    for (size_t i = 0; i < sizeof keep / sizeof keep[0]; i++) if (at - keep[i].off < keep[i].n) return 1;
    return 0;
}

int pix_state_load(int (*read)(void *ctx, void *data, uint32_t n), void *ctx) {
    In in = {read, ctx, 0};
    pic_changed();
    uint32_t head[8];
    uint8_t cpu[1536], buf[512];
    if (get(&in, head, sizeof head)) return -1;
    if (head[0] != PIX_STATE_MAGIC) return -2;
    if (head[1] != LAYOUT || head[3] != sizeof(PixState) || head[4] != arm_state_size() || head[4] > sizeof cpu) return -3;
    if (head[2] != M.rom_id) return -4;
    if (!head[5]) return -3;
    // from here on the machine changes
    if (get(&in, cpu, head[4])) return 1;
    ram_free_all();
    uint8_t *m = (uint8_t *)&M;
    for (size_t i = 0; i < sizeof(PixState); i += sizeof buf) {
        uint32_t k = sizeof(PixState) - i < sizeof buf ? (uint32_t)(sizeof(PixState) - i) : (uint32_t)sizeof buf;
        if (get(&in, buf, k)) return 1;
        for (uint32_t j = 0; j < k; j++) if (!kept(i + j)) m[i + j] = buf[j];
    }
    if (get(&in, M.boot, PIX_BOOT_BYTES)) return 1;
    for (uint32_t i = 0; i < head[6]; i++) {
        uint32_t a;
        if (get(&in, &a, 4)) return 1;
        uint8_t **s = ram_slot(a);
        if ((a & 0xfff) || !s || *s) return 2;
        armmem_alloc(a);
        uint8_t *p = *s;
        if (!p && !(M.drop_cache_ram && a - 0x30700000u < 0x100000u)) return 3;
        for (uint32_t j = 0; j < 4096; j += sizeof buf) {
            if (get(&in, buf, sizeof buf)) return 1;
            if (p) memcpy(p + j, buf, sizeof buf);
        }
    }
    uint32_t want = in.crc, crc;
    if (read(ctx, &crc, 4)) return 1;
    if (crc != want) return 4;
    // the sound's position counts cycles x sample rate: to the host's rate
    if (head[5] != M.audio_rate) {
        uint64_t r0 = head[5], r1 = M.audio_rate;
        M.snd.pos = M.snd.pos / r0 * r1 + M.snd.pos % r0 * r1 / r0;
        M.snd.silence = M.snd.silence * r1 / r0;
    }
    arm_state_set(cpu);
    idle_apply();
    arm_tlb_flush();
    return 0;
}
