// Inside the C machine: its state (one struct, no pointers but the host's pages) and what its parts share.
#ifndef PIX_INTERNAL_H
#define PIX_INTERNAL_H
#include <stdint.h>
#include "pix_machine.h"
#include "arm_core.h"
#include "arm_mem.h"

#define IO_SLOTS 2048                       // hardware registers remembered (open addressing, key 0 = free)
#define CAM_BYTES (PIX_CAM_W * PIX_CAM_H * 2)
#define CAM_FPS 30                          // as pixhw.py: guesses
#define CAM_LINES 250
#define FPS 75
#define PPU_BYTES 0x7000                    // the picture unit's memory, 0x40051000..0x40057FFF

typedef struct { uint32_t ctrl, stat, rx; int dev; int phase; } I2C;            // dev: -1 none, else DEV_*
enum { DEV_RTC, DEV_SENSOR };
enum { PH_IDLE, PH_ADDRESS, PH_WRITE, PH_READ };

typedef struct {
    uint8_t regs[16];
    int ptr, first, setting;
    int has_timer_from;
    int64_t timer_from;                     // ticks
    int has_alarm_checked;
    int64_t alarm_checked;                  // minute number
    int64_t offset;                         // ticks: the chip's time minus the clock
} Rtc;

typedef struct { uint8_t regs[256]; int ptr, first; } Sensor;

typedef struct {
    uint32_t ptr, line, frames;
    int has_frame_at, has_started;
    uint64_t frame_at, started;
} Capture;

typedef struct {
    uint8_t inp[CAM_BYTES];                 // input received this frame (only this much is kept; see pix_hw.c)
    uint64_t inp_len;                       // bytes received this frame
    uint32_t out_line, frames;
    int pending;
    uint32_t pend_dst, pend_n;
    int m3_in, m3_out;                      // mode 3 (pixhw.Scaler._mode3): input taken / output waiting
    uint32_t m3_src, m3_src_n, m3_dst, m3_dst_n, m3_strips;
} Scaler;

// The JPEG encoder at 0x40027000 (pixhw.JpegEncoder). fifo: output made but not yet written, at most one MCU's (4
// blocks of at most 209 bytes, doubled by byte stuffing) or the end.
#define JPEG_FIFO 2048
typedef struct {
    uint8_t table[128];                     // quantization, zigzag order: 64 for Y, 64 for Cb and Cr
    uint32_t recip[128];                    // ceil(2^32 / (8 x table)), made when needed (recip_ok)
    uint32_t tpos;
    int recip_ok;
    int32_t dc[3];
    uint32_t bits, nbits;
    uint32_t fifo_len, fifo_pos;
    int inp, out, finished, done;
    uint32_t in_addr, in_len, pos;          // channel 8's input and how much of it is encoded
    uint32_t out_addr, out_len, written;    // channel 9's buffer and how much is written into it
    uint32_t mcus, encoded;
    uint8_t fifo[JPEG_FIFO];
} JpegEnc;

// The JPEG decoder at 0x40028000 (pixhw.JpegDecoder). buf: entropy-coded input taken and not yet read (buf[bp..blen)).
#define JDEC_IN 4096
typedef struct {
    uint8_t table[128];                     // quantization, zigzag order: 64 for Y, 64 for Cb and Cr
    uint32_t tpos;
    uint32_t bp, blen;
    uint32_t cur, nb;                       // the byte being read and its bits left
    int32_t dc[3];
    int marker, inp, out, done, error;      // marker: the data ran into a marker; inp: channel 10 waits for room
    uint32_t in_addr, in_len;               // channel 10's transfer
    uint32_t out_addr, out_len, mx;         // channel 11's strip and its MCUs made
    uint32_t decoded, strips;               // pictures finished, strips written (since power-up)
    uint8_t buf[JDEC_IN];
} JpegDec;

typedef struct { int running; uint64_t t0, base; } Timer;

typedef struct {
    uint32_t cmd, nargs, x0, y0, x1, y1, x, y, half, has_half, on, frames, pixels;
    uint8_t args[16];
    int rd, rd_k;                           // reading back after 0x2E (pixhw.Panel.read): byte of the pixel, -1 = the dummy
    uint32_t rd_x, rd_y;
    int row_y;                              // the picture's row held in row (-1 = none)
    uint16_t row[PIX_W];
} Panel;

// The speaker (pixhw.Speaker): changes of the PWM output of timer 6 channel 1, turned into samples when the host asks.
// A state is a square wave: period P and switch point S in CPU cycles, Z = the cycle at which its count was 0; the pin is
// high from S to P in each period. on = 0: silent.
typedef struct { uint64_t t, P, S, Z; int on; } SndEvent;
#define SND_EVENTS 512
typedef struct {
    int on; uint64_t P, S, Z;               // the last state recorded (Speaker.state)
    int cur_on; uint64_t cP, cS, cZ;        // the state at the next sample (Speaker.cur)
    uint64_t pos;                           // where the next sample starts, in cycles x rate (Speaker.at x RATE)
    SndEvent ev[SND_EVENTS];
    uint32_t head, count;
    uint64_t silence;                       // samples of silence owed for frames the toy was switched off
    uint32_t sil_acc;
    uint32_t notes;
    uint64_t dropped, multi;                // samples skipped because nobody took them; samples with a change inside
} Sound;

// A sprite as the renderer decodes it (scratch for pix_ppu.c, kept here so that it lives where the state lives).
typedef struct {
    int on, left, top, bw, bh, w, h, bpp, affine, flipx, flipy, half, blend, palbase;
    int pa, pb, pc, pd;
    int64_t ox, oy;
    uint32_t data, size;
} PpuSprite;

typedef struct {
    // memory: pages (0 = not there); see pix_machine.c for the map
    uint8_t *boot;
    uint8_t *pg_prog[48], *pg_fast[64], *pg_small[1], *pg_ram[2048], *pg_flash[PIX_FLASH_PAGES];
    uint8_t mrom_bkpt[4096], mrom_1[4096], mrom_6[4096], mrom_f[4096];
    uint8_t flash_dirty[PIX_FLASH_PAGES / 8];
    uint32_t ram_pages, ram_pages_peak, ram_pages_lost, flash_loaded;
    int drop_cache_ram;                     // pix_drop_cache_ram()
    uint32_t cache_ram_writes;              // writes it dropped (that would have created a page)
    int idle_skips;                         // pix_idle_skips()
    int natives;                            // pix_natives()
    uint64_t n_lookup, n_flash_cb, n_ram_cb;  // pix_count()
    uint32_t window_probe;                  // diagnostics: window pages from this address on are not memory (0 = off)

    // hardware registers that only remember what is written, for every block (key = address)
    uint32_t io_key[IO_SLOTS], io_val[IO_SLOTS];
    uint32_t io_used, io_lost;
    uint8_t ppu[PPU_BYTES];

    int power_on;
    uint32_t power_offs, erases;
    unsigned down, shutter;
    uint16_t adc_level[8];
    I2C i2c[3];
    Rtc rtc;
    Sensor sensor;
    Panel panel;
    Capture cap;
    Scaler sc;
    JpegEnc jpeg;
    JpegDec jdec;
    Timer timer[8];
    const uint8_t *camera;
    Sound snd;
    uint32_t audio_rate;
    uint32_t hook_count[3][2][3][2];        // diagnostics: button, shutter, power word x read/write x 1/2/4 bytes x aligned to size
    uint32_t mmio_unaligned, mmio_straddle; // hardware accesses not aligned to their size; of those, across two words

    uint32_t rom_id;                        // CRC-32 of flash 0x1000..0x20FFF (state files name their ROM with it)
    int64_t clock;                          // ticks of 2^-22 s since 1970
    uint64_t frames, cycles_before;         // frames run; CPU cycles of the earlier power periods
    PpuSprite spr[256];                     // the renderer's scratch
    uint8_t pic_ppu[PPU_BYTES];             // pix_picture_same: the picture unit's memory as the last picture read it
} PixState;

// With PIX_STATE_PTR the state is in memory the host gives (PixHost.state, pix_state_bytes() of it), not a global.
#ifdef PIX_STATE_PTR
extern PixState *pix_state_mem;
#define M (*pix_state_mem)
#else
extern PixState M;
#endif
extern PixHost H;

// pix_hw.c
void hw_reset(void);                         // the hardware as at power-up (the clock chip, inputs and counts carry over)
uint32_t hw_mmio_rd(uint32_t a, uint32_t size);
void hw_mmio_wr(uint32_t a, uint32_t size, uint32_t v);
int hw_rtc_interrupt(void);
int hw_capture_run(uint64_t cycles);
uint32_t hw_cpu_hz(void);
uint32_t io_get(uint32_t a);
void io_set(uint32_t a, uint32_t v);
void io_clear(void);
void hw_test_yuv(uint16_t *out, int exact);
void hw_camera_fps(int fps);

// pix_ppu.c
void ppu_prepare(void);                     // a picture in two steps (pix_ppu.c)
void ppu_render(uint16_t *out565, uint8_t *out888);
void pic_wait(void);                        // waits for a picture begun and not yet drawn (pix_machine.c)
void ppu_row565(int py, uint16_t *out);      // row py of the picture in RGB565 (the panel's memory read back)

// pix_audio.c
void snd_reset(void);                        // power-up: a new speaker
void snd_timer6_write(uint32_t off, uint32_t v, int was_running);
void snd_frame_off(void);                    // a frame with the toy switched off: silence
void snd_trim(void);                         // keeps what waits for the host bounded

// pix_machine.c
int mem_read(uint32_t a, uint8_t *out, uint32_t n);         // 0 = all of it is memory (as arm_read)
int mem_mapped(uint32_t a, uint32_t n);                      // 1 = all of it is memory
void pic_changed(void);                                       // the picture-skip test: what the last picture read changed
void pic_notes_start(void);                                   // a picture is being made: notes from here
void pic_note(uint32_t page);                                 // it reads this page
int pic_is_stale(void);
int mem_byte(uint32_t a);                                     // a byte of memory (0 where there is none)
uint8_t **ram_slot(uint32_t page);                           // the slot of a sparse RAM page, or 0
void ram_free_all(void);
uint8_t *flash_page_of(uint32_t n);
int arm_natives_pix_v3(void);                // arm_core.c: the natives of the earlier Pix (README "A second ROM")
// arm_core.c: the host's QR hook (README "Download codes", "The host's hook"); the payload is kept there, not machine state
int arm_natives_qr(int v3);                 // appends the hook's two entries for the Party (0) or v3 (1)
int arm_qr_give(const uint8_t *p, uint32_t n);
int arm_qr_waiting(void);
void arm_qr_drop(void);
void idle_apply(void);                       // sets the ARM core's guarded idle points as M.idle_skips and the ROM say
uint32_t crc32_update(uint32_t crc, const void *data, uint32_t n);   // pix_state.c

#endif
