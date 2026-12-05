/* TamaTown Tama-Go (GeneralPlus GPLB5X, 6502 core) emulation core.
 * Platform independent: used by the PC test harness (tools/dev/tamago/tamago_pc.c) and by the ESP32 firmware (src/app/tamago.cpp).
 * Memory map (from the firmware's own behaviour and asterick/tamago's notes):
 *   0000-05FF RAM (1536 bytes, mirrored every 6 pages up to 0FFF)   1000-2FFF display RAM (512 bytes, mirrored)
 *   3000-3FFF peripheral registers (page 30 repeated)               4000-BFFF 32 KB ROM window, bank = register 3000, 20 banks
 *   C000-FFFF first 16 KB of the ROM image; reads of FFFE/FFFF return the vector of the highest pending interrupt
 * The LCD is 48 x 31 pixels, two bits each, plus ten icons; the figure is a serial ROM that the firmware reads over the SPI pins. */
#ifndef TAMAGO_CORE_H
#define TAMAGO_CORE_H
#include <stdint.h>
#include <stddef.h>

#define TG_ROM_SIZE   0xA0000u      /* the Tama-Go: 20 banks of 32 KB */
#define TG_ROM_MAX    0xC0000u      /* the biggest image of any model (the Friends) */

/* Where a ROM keeps its fixed 16 KB (CPU C000-FFFF) and its first 32 KB bank (CPU 4000-BFFF). */
typedef enum { TG_MODEL_TAMAGO = 0, TG_MODEL_FRIENDS = 1 } TgModel;
#define TG_RAM_SIZE   0x600u
#define TG_DRAM_SIZE  0x200u
#define TG_LCD_W      48
#define TG_LCD_H      31
#define TG_ICONS      10
/* 8 MHz: the sound table is fixed (it does not follow the boot-time clock measurement), and at 8 MHz the notes are where they belong
 * (the key beep is A5 880 Hz / C#6, at 4 MHz everything sounded an octave low); the measurement's own scaling (1000 / measured) is exactly
 * 1 at 8 MHz, and the Friends' frame count only gives the 32 Hz frame at 8 MHz. */
#ifndef TG_CLOCK_HZ
#define TG_CLOCK_HZ   8000000u
#endif

/* keys: bit set = pressed */
#define TG_KEY_A      1
#define TG_KEY_B      2
#define TG_KEY_C      4
#define TG_KEY_RESET  8

#ifdef __cplusplus
extern "C" {
#endif

typedef struct TamaGo TamaGo;

/* The figure is read through this (so the firmware can stream a 4 MB figure from the SD card): copies n bytes at offset into buf. */
typedef void (*tg_figure_read_fn)(void *user, uint32_t offset, uint8_t *buf, uint32_t n);

struct TamaGo {
    /* CPU */
    uint8_t  a, x, y, s;
    uint16_t pc;
    uint8_t  c, z, i, d, v, n;          /* flags, 0 or 1 */
    uint64_t cycles;                    /* CPU cycles run since reset */
    uint64_t instr;
    int      stop;                      /* set by a hook to end tg_run early (set batch_end as well) */
    int      crashed;                   /* an opcode the core does not know: the opcode and pc are kept here */
    uint8_t  crash_op; uint16_t crash_pc;
    /* memory */
    const uint8_t *rom;                 /* rom_len bytes, must stay valid */
    uint32_t rom_len, fixed_base, bank_base, bank0_base;   /* size; file offset of CPU C000; file offset of bank 0 + 4000 (bank_base) and of bank 0 itself (bank0_base) */
    uint8_t  bank_count;                /* bank register value is taken modulo this */
    uint8_t  model;
    uint8_t  ram[TG_RAM_SIZE];
    uint8_t  dram[TG_DRAM_SIZE];
    uint8_t  reg[0x100];                /* registers 3000-30FF */
    uint8_t  bank;
    /* devices */
    uint8_t  keys;                      /* TG_KEY_* bits */
    uint8_t  eeprom[4096];              /* the I2C EEPROM that holds the Tamagotchi's saved state */
    int      eeprom_dirty;
    struct { int state, last_clk, last_data, output, bits, rd, addr, addr_bytes; } ee;
    int      figure_in;                 /* a figure is on the stage */
    int      figure_cd;                 /* value of the two cart-detect pins (bits 5,6 of port A) while a figure is in */
    tg_figure_read_fn figure_read; void *figure_user; uint32_t figure_size;
    /* the SPI engine (registers 30B0-30BA) talking to the figure: chip select is port B bit 4 (low = selected) */
    struct { int cs; int phase; uint32_t addr; uint8_t rx[256]; int rx_head, rx_tail; uint32_t reads; } spi;
    /* timing: timer 0 counts CPU cycles, timer 1 counts the 32768 Hz crystal; both 16 bit, enabled by register 3031 (bit 5 / bit 1) */
    uint32_t t0, t0pre, t1, t1pre; uint64_t t1_acc; int nmi_pending;
    int sleeping; uint8_t wake_req;                    /* CPU stopped by writing 07 to register 3001; woken by a key, a figure or an interrupt */
    uint64_t tbh_next, tbl_next, fp_next;             /* when the next time-base high / low / frame pulse is due, in CPU cycles */
    uint64_t t2k_next, t8k_next;                      /* the CPU-clock / 2048 and / 8192 ticks (IRQ 3 and 4; the Friends counts frames with the first) */
    uint32_t pc_hist[16]; int pc_hist_n;
    uint32_t reg_seen[8];               /* bit per register that has been touched (debug) */
    uint16_t pa_seen[64]; int pa_seen_n;
    int      trace_regs;                /* print register accesses the model does not know yet */
    void   (*on_sound)(TamaGo *t, uint8_t value);       /* the game wrote the sound register (3060); the CPU cycle count and timer 0 reload are in t */
    void   (*log)(const char *fmt, ...);
    /* ---- not saved (the saved state ends here, so older saves still load): fast paths, filled in by the core ---- */
    const uint8_t *fixed;               /* CPU C000-FFFF (16 KB); the app may point it at a copy in fast memory (tg_set_fixed_copy) */
    const uint8_t *win;                 /* CPU 4000-BFFF for the current bank, or NULL when the bank runs past the end of the ROM */
    uint32_t bank_switches;             /* statistics */
    uint8_t *win_buf;                   /* optional 32 KB copy of the window in fast memory (tg_set_window_buffer), filled 1 KB at a time */
    uint32_t win_valid;                 /* which 1 KB pieces of win_buf hold the current bank */
    const uint8_t *rmap[256];           /* per 256-byte CPU page: where reads come from, NULL = the slow path (registers, vectors, a window piece not copied yet) */
    uint8_t *wmap[256];                 /* ... and where writes go (RAM and display RAM only) */
    uint64_t tsync;                     /* the CPU cycle the timers were last brought up to (they are counted lazily) */
    int      batch_end;                 /* set to stop the instruction loop at the end of the current instruction */
    uint16_t idle_pc;                   /* the game's wait-for-the-next-frame loop (0 = this ROM does not have it): see run_batch */
    uint16_t idle_ret;                  /* the return address its last JSR pushes */
    uint8_t  idle_zp, idle_add[5];      /* the five random bytes it stirs ($zp..$zp+4) and what it adds to each */
    /* the infrared link at packet level (Tama-Go bank 3), see tg_link_* below */
    uint8_t  link_on, link_tx_ready, link_tx_seen, link_rx_pending;
    uint8_t  link_tx[32], link_rx[32];
    uint32_t link_polls;                /* receive requests the game made ($60C4 on the Tama-Go, $A606 on the Friends) */
    uint64_t link_poll_cycle;           /* the CPU cycle of the last one */
    uint8_t  link_txq[128], link_rxq[128];   /* the Friends' link goes byte by byte: bytes the game sent, bytes waiting for its receiver */
    uint8_t  link_txq_head, link_txq_tail, link_rxq_head, link_rxq_tail;
    /* EEPROM bytes the game read and wrote since tg_reset: [0] in the first TG_BOOT_CYCLES, [1] after them (tg_boot_choice reads these) */
    uint32_t ee_reads[2], ee_writes[2];
};

/* What the toy did about its own saved game after a reset (the reset button's DOWNLOAD / RESET question), told from its EEPROM traffic alone,
 * so no ROM address is involved. Measured on the PC with both ROMs (logs/tamago_restart_1205, 5 December 2026):
 *   a toy with a game of its own reads its EEPROM in the first 0.16 s (11 bytes the Tama-Go, 210 the Friends), writes at most one byte and
 *     then waits at its start screen without touching the EEPROM again, for as long as it is left there;
 *   DOWNLOAD reads the EEPROM (1,163 bytes the Tama-Go, 24 the Friends) and writes nothing;
 *   RESET clears the whole EEPROM at once (about 4,200 bytes written, no second question);
 *   a toy with no game of its own does that same clearing by itself, starting 0.08 to 0.34 s after the reset.
 * A key can only pick RESET once the start screen is up, so the caller keeps the keys from the toy for the first TG_BOOT_CYCLES. */
#define TG_BOOT_CYCLES (TG_CLOCK_HZ / 2)
typedef enum {
    TG_BOOT_WAITING = 0,   /* nothing decided yet: the toy is starting, or waits at its start screen */
    TG_BOOT_NO_SAVE,       /* the toy found no game of its own and started a new one without asking */
    TG_BOOT_DOWNLOAD,      /* DOWNLOAD was picked */
    TG_BOOT_NEW_GAME       /* RESET was picked */
} TgBoot;
TgBoot tg_boot_choice(const TamaGo *t);

void tg_init(TamaGo *t, const uint8_t *rom);          /* rom: TG_ROM_SIZE bytes (the Tama-Go layout) */
void tg_set_model(TamaGo *t, TgModel model, const uint8_t *rom, uint32_t rom_len);   /* picks the memory layout, resets */
void tg_reset(TamaGo *t);                             /* power-on reset (keeps the EEPROM) */
void tg_run(TamaGo *t, uint32_t cycles);              /* run about this many CPU cycles */
void tg_set_keys(TamaGo *t, uint8_t keys);
void tg_insert_figure(TamaGo *t, tg_figure_read_fn rd, void *user, uint32_t size, int cd);
void tg_remove_figure(TamaGo *t);
/* 48 x 31 pixels, one byte each: 0 (light) .. 3 (dark) */
void tg_render(const TamaGo *t, uint8_t *px);
/* the ten icons round the picture, 0..3 each */
void tg_icons(const TamaGo *t, uint8_t *ic);
uint8_t tg_peek(TamaGo *t, uint16_t addr);            /* a read without side effects (debug) */
/* Point CPU C000-FFFF at a copy of those 16 KB in faster memory (NULL: back to the ROM image). The copy must stay valid. */
void tg_set_fixed_copy(TamaGo *t, const uint8_t *copy16k);
const uint8_t *tg_fixed_source(const TamaGo *t);      /* the 16 KB a copy is made from */
/* Give the core 32 KB of fast memory for the banked window (NULL: read the ROM image directly). Also empties it, so a copy of the struct
 * that shares the buffer must call this again before it runs. */
void tg_set_window_buffer(TamaGo *t, uint8_t *buf32k);
/* Rebuild the page maps; needed after the struct was copied (they point into the struct itself). tg_set_window_buffer calls it. */
void tg_remap(TamaGo *t);

/* The infrared link, at the level of the game's own packets instead of the infrared signal (as the Paradise's T7Emu does it): the Tama-Go
 * sends 32 bytes (the packet from $0220, its sum in the last byte) by flashing the LED, and asks its receiver for 32 bytes at $60C4. Turned on
 * with tg_link_enable; tg_link_take returns the packet the game just sent (1) or nothing (0); tg_link_give hands the receiver a packet the
 * next time the game asks; tg_link_polling says whether the game asked in the last `cycles` CPU cycles (it is on its connection screen). */
void tg_link_enable(TamaGo *t, int on);
int tg_link_take(TamaGo *t, uint8_t *out32);
void tg_link_give(TamaGo *t, const uint8_t *pkt32);
int tg_link_polling(const TamaGo *t, uint64_t cycles);
/* The Friends sends and receives its infrared link one byte at a time (`JSR $A548` sends the byte in A, `JSR $A606` arms the receiver; the game's own
 * state machine above them does the framing and the checksums): tg_link_take_byte returns the next byte the game sent (-1: none), tg_link_give_byte queues
 * a byte for its receiver (0 when the queue is full). */
int tg_link_take_byte(TamaGo *t);
int tg_link_give_byte(TamaGo *t, uint8_t b);

/* Saved state (CPU, RAM, registers, timers, EEPROM): the pointers (rom, figure reader, callbacks) are not part of it. */
uint32_t tg_state_size(void);
void tg_state_save(const TamaGo *t, uint8_t *out);               /* out: tg_state_size() bytes */
int tg_state_load(TamaGo *t, const uint8_t *in, uint32_t n);     /* 1 when the state was taken */

#ifdef __cplusplus
}
#endif
#endif
