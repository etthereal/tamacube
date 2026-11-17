// The Tamagotchi Pix as one C machine: the ARM core (arm_core.c), the chip's hardware and the picture unit.
// The host supplies the flash a page at a time, RAM pages, the time, the buttons and the camera's picture, and calls
// pix_frame() 60 times a second. There is one machine per program (the ARM core's state is global).
#ifndef PIX_MACHINE_H
#define PIX_MACHINE_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#ifdef _WIN32
#define PIX_API __declspec(dllexport)
#else
#define PIX_API
#endif

#define PIX_W 128
#define PIX_H 128
#define PIX_FLASH_BYTES 0x800000u
#define PIX_FLASH_PAGES 2048
#define PIX_BOOT_BYTES 0x10000u     // flash 0x1000..0x10FFF, run at address 0
#define PIX_CAM_W 320
#define PIX_CAM_H 240
#define PIX_TICKS_PER_SECOND (1u << 22)   // the toy's clock counts in 2^-22 s
#define PIX_FRAME_TICKS 55924u            // one frame: 55924 / 2^22 s (1/75 s rounded down to a tick)

enum {          // pix_buttons()
    PIX_BUTTON_A = 1, PIX_BUTTON_B = 2, PIX_BUTTON_C = 4,
    PIX_SHUTTER = 8,
};

typedef struct {
    void *ctx;
    // The n-th 4 KB page of the 8 MB flash image (n < 2048), writable: the toy's own writes and erases go into it and
    // pix_flash_dirty() reports them. It must stay valid until the host calls pix_flash_forget(n). 0 = cannot be read
    // (the access then fails as an access to nothing).
    uint8_t *(*flash_page)(void *ctx, uint32_t n);
    // A 4 KB page of RAM filled with zeros (0 = none left: the write that wanted it is lost). The toy gets one the
    // first time it writes something other than 0 into a page.
    uint8_t *(*ram_page)(void *ctx);
    void (*ram_free)(void *ctx, uint8_t *page);     // at power-up every RAM page is given back
    uint32_t audio_rate;                            // samples a second that pix_audio() gives (0 = 48000)
    // since 2026-11-11 16:00: the fields below (leave them 0 for the old behaviour).
    // The machine's state, pix_state_bytes() bytes aligned to 8, for a core built with PIX_STATE_PTR (then it is
    // required; pix_init() returns -2 without it). Ignored otherwise (the state is then the global M). The machine
    // clears it in pix_init(); the host keeps it for as long as the machine lives.
    void *state;
    // A zeroed 4 KB page for the toy's RAM at address addr (a multiple of 4096: 0x18000000.. fast RAM, 0x20000000 small
    // RAM, 0x30000000.. the 8 MB RAM). When set it is used instead of ram_page.
    uint8_t *(*ram_page_at)(void *ctx, uint32_t addr);
    // since 2026-11-12: for a host that draws pictures on another thread (pix_picture_begin). Called on the machine's
    // thread when the machine is about to change something a picture that was begun still reads: it must return only
    // when no pix_picture_finish565() is running or still to come for that picture. 0 = the host finishes every
    // picture before it lets the machine go on.
    void (*picture_wait)(void *ctx);
} PixHost;

// Starts the machine as from power-up. boot is the host's copy of the program RAM (PIX_BOOT_BYTES; the machine fills it
// from flash 0x1000 at every power-up, and the program writes into it). The code at 0x10000000 is read from flash pages
// 0x11..0x110 as it runs (a host that drops pages should keep those).
// seconds = the toy's clock (seconds since 1970 as wall time: the clock chip shows it as it is, there is no time zone).
PIX_API int pix_init(const PixHost *host, uint8_t *boot, int64_t seconds);
// One frame (1/60 s of the toy). 0 = fine; else the core stopped (an ARM_STOP_* reason, see arm_core.h).
PIX_API int pix_frame(void);
PIX_API void pix_buttons(unsigned mask);            // PIX_BUTTON_* | PIX_SHUTTER, held until changed
// What the camera sees: 320 x 240 pixels as the sensor sends them, Y Cb Y Cr (2 bytes a pixel, 153600 bytes). The
// machine keeps the pointer. 0 = a camera that sends nothing.
PIX_API void pix_set_camera(const uint8_t *yuyv);
PIX_API void pix_camera_from_rgb565(uint8_t *yuyv, const uint16_t *rgb, int w, int h);   // a helper (integer BT.601)
PIX_API void pix_set_adc(int channel, int level);  // a 10-bit reading of the analogue converter (channel 0 = battery; default 0x3FF)

PIX_API int pix_power(void);                        // 1 = on, 0 = the toy switched itself off (it wakes by itself)
PIX_API void pix_picture565(uint16_t *out);         // 128 x 128, RGB565 (black while off)
PIX_API void pix_picture888(uint8_t *out);          // 128 x 128 x 3, R G B
// since 12 Nov: the same picture in two steps, for a host that draws on another thread. pix_picture_begin(), on the
// machine's thread: takes what the picture is made of as it is now (a copy of the picture unit's memory and registers, and
// the list of the program's memory pages it reads). pix_picture_finish565(out), on any thread, once: draws it. Between
// the two the machine may run: before it changes a page on that list it calls PixHost.picture_wait. pix_picture_same()
// speaks of the picture begun. pix_picture565() is the two steps in one.
PIX_API void pix_picture_begin(void);
PIX_API void pix_picture_finish565(uint16_t *out);
// since 11 Nov: 1 = pix_picture565 / pix_picture888 would give exactly the picture they gave last time (nothing it was
// made from has been written since, the power is the same), so the host may keep that one; 0 = make a new one. Exact,
// not a guess: README "The C machine" (the renderer). 0 after a state load until a picture has been made.
PIX_API int pix_picture_same(void);
// The sound: signed 16-bit mono samples at the host's audio_rate, up to the CPU's time now; returns how many were
// written (at most max; the rest wait for the next call). While the toy is switched off a frame gives
// audio_rate / 60 samples of silence (as sound_test.py records it). Samples not taken within about a second are dropped,
// oldest first (PIX_STAT_AUDIO_DROPPED), so a host that stops taking them costs no memory.
PIX_API int pix_audio(int16_t *out, int max);

// The clock: the time the toy's world is at, in 2^-22 s since 1970. It moves on PIX_FRAME_TICKS per pix_frame(),
// also while the toy is off.
PIX_API int64_t pix_clock(void);
PIX_API void pix_set_clock(int64_t ticks);
// The clock chip: its 16 registers, and the difference between its time and pix_clock() (set when the toy sets the time).
// Keep both across runs of the host to keep the toy's time and alarm.
PIX_API void pix_rtc_get(uint8_t *regs16, int64_t *offset_ticks);
PIX_API void pix_rtc_set(const uint8_t *regs16, int64_t offset_ticks);

// Flash pages the toy changed: the first changed page at or after `from`, or -1. pix_flash_clean(n) once the host has
// written it back.
PIX_API int pix_flash_dirty(int from);
PIX_API void pix_flash_clean(int n);
PIX_API void pix_flash_forget(int n);              // the host drops page n: the machine asks for it again when it needs it

// Numbers: see pix_machine.c (PIX_STAT_*).
PIX_API uint64_t pix_stat(int which);
enum {
    PIX_STAT_CYCLES, PIX_STAT_IDLE_CYCLES, PIX_STAT_RAM_PAGES, PIX_STAT_RAM_PAGES_PEAK, PIX_STAT_POWER_OFFS,
    PIX_STAT_ERASES, PIX_STAT_CAMERA_FRAMES, PIX_STAT_SCALER_FRAMES, PIX_STAT_IO_SLOTS, PIX_STAT_IO_LOST,
    PIX_STAT_FLASH_PAGES_LOADED, PIX_STAT_FRAMES, PIX_STAT_RAM_PAGES_LOST, PIX_STAT_INSTRUCTIONS,
    PIX_STAT_CACHE_RAM_DROPPED, PIX_STAT_STATE_BYTES, PIX_STAT_NOTES, PIX_STAT_AUDIO_DROPPED, PIX_STAT_AUDIO_SPLIT,
    PIX_STAT_PHOTOS,        // since 12 Nov: pictures the JPEG encoder finished since power-up (pixhw.JpegEncoder.encoded)
    PIX_STAT_PICTURE_MISSES,    // pages a picture's drawing read that its first step had not noted (must stay 0)
    PIX_STAT_PICTURE_WAITS,     // times the machine had to wait for a picture begun earlier (picture_wait calls)
    PIX_STAT_DECODES,           // since 13 Nov: pictures the JPEG decoder finished since power-up (pixhw.JpegDecoder.decoded)
    PIX_STAT_DECODE_STRIPS,     // strips it wrote since power-up (pixhw.JpegDecoder.strips)
};
// Diagnostics. pix_access_counts(out[38]): accesses to the button word (0x4001A000), the shutter word (0x45000300) and
// the power word (0x4001C000), out[((word * 2 + write) * 3 + size 1/2/4) * 2 + aligned to its size]; out[36] hardware
// accesses not aligned to their size, out[37] those of them that span two words. pix_window_probe(a): window pages at
// 0x10000000.. from address a on are not memory (an access there stops the run with ARM_STOP_BUS); 0 = off.
PIX_API void pix_access_counts(uint32_t *out);
PIX_API void pix_window_probe(uint32_t from);
// The firmware copies flash 0x11000..0x110FFF into the top megabyte of RAM (0x30700000) at every start: the RAM behind
// the flash cache, which this machine does not use (0x10000000 reads the flash itself). 1 = do not keep that copy (saves
// 256 pages; that RAM then reads 0). The reference keeps it; see README "The C machine" for what was checked.
PIX_API void pix_drop_cache_ram(int drop);
// The camera's frames a second, 1 to 30 (anything else: 30, the default). A host setting, kept across pix_init() and not part of
// the saved state. For a host whose camera is a still picture: each camera frame costs the machine its 240 lines, 120
// interrupts and the scaler's work, and the toy shows every second frame.
PIX_API void pix_camera_fps(int fps);
// since 13 Nov: the host's QR hook (README "Download codes", "The host's hook"), a deliberate host intervention, off by
// default. On: the toy's code reader (CONNECT > DOWNLOAD, PLAYDATE > INVITE, GIFTS > RECEIVE) neither makes its picture
// nor runs its decoder; each call of the decoder takes the payload given with pix_qr_give(), as if read from a code, or
// finds nothing. Everything after (the game's checks, its screens, the save) is the toy's own code. Off: the machine as
// before. The setting is kept across pix_init() and is not part of the saved state; it works with or without
// pix_natives(); the verify build (ARM_NATIVE_VERIFY) ignores it.
PIX_API void pix_qr_host(int on);
// A payload (at most 0x7F bytes: a catalogue code's 53, qr_catalog.csv payload_hex) for the next decoder call; one waits
// at a time, another replaces it. 0, or 1 if n is too large. Not state: kept until taken, replaced or the toy's power-up
// (pix_init or switching on drops it); a state load keeps it.
PIX_API int pix_qr_give(const uint8_t *payload, uint32_t n);
PIX_API int pix_qr_waiting(void);                   // 1 while a given payload has not been taken
PIX_API uint32_t pix_io(uint32_t addr);             // diagnostics: a hardware register as last written
PIX_API int pix_ram_pages(uint32_t *out, int max);  // diagnostics: addresses of the RAM pages that exist

// since 2026-11-11 15:00: machine state save / load, wake-up time.
// The machine's state between two pix_frame() calls, as a stream: the CPU, every hardware block (clock chip, camera
// interface, scaler, sound queue, power state, the clock), the program RAM and every RAM page that holds something other
// than zeros (address and contents). Not the flash, nor which flash pages are dirty: the host writes its dirty pages back
// before it saves (the core does not need that, but a state is only right with the flash as it was when it was saved).
// The stream starts with a header that names the layout (PIX_STATE_MAGIC) and the ROM (a CRC-32 of flash 0x1000..0x20FFF),
// and ends with a CRC-32 of everything before it.
// write / read return 0 when all n bytes went or came; anything else stops the save / load with that error.
// pix_state_size(): the bytes pix_state_save() will write now (it scans the RAM pages for zeros).
// pix_state_load(): call it right after pix_init() (same host, same flash). 0 = loaded. Negative = refused before
// anything changed (-1 read error in the header, -2 not a state, -3 other layout or build, -4 other ROM). Positive = the
// stream broke after loading began (1 read error, 2 bad page record, 3 out of RAM pages, 4 checksum): the machine is then
// not usable and the host must pix_init() again.
// The host's audio_rate may differ from the saved one: the sound position is converted (exact when both divide the clock).
#define PIX_STATE_MAGIC 0x31535850u     // "PXS1": changes whenever the layout changes
PIX_API uint32_t pix_state_size(void);
PIX_API int pix_state_save(int (*write)(void *ctx, const void *data, uint32_t n), void *ctx);
PIX_API int pix_state_load(int (*read)(void *ctx, void *data, uint32_t n), void *ctx);
// While pix_power() is 0: how many more pix_frame() calls until the clock chip switches the toy on by itself (1 = the
// next call does), from its countdown or its alarm as they are set now; -1 = never (neither is armed); 0 while it is on.
// A button or the shutter switches it on at the next call regardless.
PIX_API int64_t pix_wake_frames(void);
// since 2026-11-11 16:00: the bytes of the machine's state (what PixHost.state must hold with PIX_STATE_PTR).
PIX_API uint32_t pix_state_bytes(void);
// since 2026-11-12: waiting loops of this firmware (known by its ROM identity) that the CPU skips to the next tick, as it
// does the FreeRTOS idle loop: on (1, the default) or off. pix_idle_points(): the loop addresses in use (none for an unknown ROM).
PIX_API void pix_idle_skips(int on);
PIX_API int pix_idle_points(uint32_t *out, int max);
// since 2026-11-12 (2): counts of the ways out of the CPU's fast path since the program started, for measuring: which =
// one of ARM_COUNT_* (arm_core.h: slow-path entries by cause, instruction-page changes and their cache hits, page lookups,
// cache evictions, hardware reads and writes, exceptions, ticks, idle skips, guarded-point visits) or PIX_COUNT_* below.
enum { PIX_COUNT_LOOKUP = 100, PIX_COUNT_FLASH_PAGE, PIX_COUNT_RAM_PAGE };
PIX_API uint64_t pix_count(int which);
// since 12 Nov: routines of this firmware done in C (exactly: the machine is the same cycle for cycle with or without
// them; arm_core.c "native routines"), on (default, for this ROM only) or off. arm_native_stats() counts them.
PIX_API void pix_natives(int on);
// since 13 Nov: which firmware the flash holds (README "A second ROM"). pix_rom_id(): the CRC-32 of flash 0x1000..0x20FFF
// that names it (state files carry it); pix_rom(): one of the PIX_ROM_* below; idle points and natives exist only for a
// known ROM. pix_idle_loop(): the address of its FreeRTOS idle loop, which the CPU always skips to the next interrupt.
#define PIX_ROM_ID_PARTY 0x58dbbbd0u    // the Pix Party (roms/pix_party.bin)
#define PIX_ROM_ID_V3    0x81450a54u    // the earlier Pix, firmware of March 2022 (roms/pix_v3.bin)
enum { PIX_ROM_UNKNOWN = 0, PIX_ROM_PARTY = 1, PIX_ROM_V3 = 2 };
PIX_API uint32_t pix_rom_id(void);
PIX_API int pix_rom(void);
PIX_API uint32_t pix_idle_loop(void);

#ifdef __cplusplus
}
#endif
#endif
