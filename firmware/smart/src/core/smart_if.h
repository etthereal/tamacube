#ifndef SMART_IF_H
#define SMART_IF_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
int sm_boot(double hz);
void sm_input(unsigned mask);
void sm_run(uint64_t target_cycles);
uint64_t sm_cycles(void);
uint64_t sm_instr(void);
int sm_audio_pop(int16_t *out, int max);
void sm_set_audio_rate(double hz);
const uint8_t *sm_picture(void);
void sm_picture565(uint16_t *out);
void sm_set_render_lock(void (*lock)(int take));   /* a lock around renders: the display task and the camera's read-back share the picture chip's line buffer */
int sm_frame_snap_request(void);                   /* the frame snapshot: the display draws what the game had at a frame interrupt, */
int sm_frame_snap_ready(void);                     /* not live memory the game may be half-way through rewriting */
void sm_picture565_snap(uint16_t *out);
int sm_peek(int a);
void sm_shake(int on);
void sm_set_flash_words(uint32_t n);
void sm_prof(uint32_t *o);
uint32_t sm_chip_restarts(uint32_t *why);  /* times the game restarted its own chip; why[6]: its sp, the 4 stack words above it, its state word */
int sm_halted(void);               /* the emulated chip is stopped until its next tick: sm_run() only moves its clock */
uint32_t sm_pc(void);
double sm_cpu_hz(void);
uint64_t sm_frame_cycles(void);   /* emulated cycles per frame: the game takes one step a frame */
void sm_set_frame_hz(double hz);   /* frames (game steps) a second: 34.6 like the toy, 60 for the menu's "Fast" */
int sm_sleeping(void);             /* the game has gone to sleep (screen off); it still checks on the pet twice a second, and wakes for an alert or the button */
uint64_t sm_cycles_to_tick(void);  /* emulated cycles to that next check */
double sm_chip_counter(void);
uint16_t sm_mem(uint32_t a);        /* diagnostics: a word of the address space as the picture chip sees it */
uint16_t sm_io(int a);
void sm_chip_set_counter(double v);
void sm_chip_regs(uint16_t *out);  /* the clock chip's 256 registers: keep them across restarts with its counter (the game checks a marker there) */
void sm_chip_set_regs(const uint16_t *in);
double sm_rtc_counter(void);        /* the I2C real-time clock's seconds counter (the game's date): read / set it to keep it across restarts */
void sm_rtc_set_counter(double v);
void sm_rtc_regs(uint8_t *out);     /* its 256 registers */
void sm_rtc_set_regs(const uint8_t *in);
int sm_iolog_start(unsigned n);     /* diagnostics: log the next n flash-chip commands and DMA transfers ... */
int sm_iolog_take(char *kind, unsigned *b, uint32_t *x, uint32_t *y, uint32_t *z, uint32_t *pc);   /* ... oldest first (0: none) */
size_t sm_state_size(void);                          /* the machine's state, to go on after a restart: bytes */
void sm_state_save(uint8_t *out);
int sm_state_load(const uint8_t *in, size_t n);      /* right after sm_boot(); 0 = loaded, else nothing changed */
void sm_card_insert(uint8_t *(*page)(uint32_t n), uint32_t bytes);   /* the TamaSma Card slot: a card of `bytes` whose n-th 4 KB page(n) returns (good until the next call; 0 = unreadable); (0, 0) takes it out */
int sm_card_in(void);
void sm_card_stats(uint32_t *o);                     /* o[0] bytes the game has read from the card, o[1] writes it made, since it went in */
void sm_poke(int a, uint16_t v);
uint64_t sm_exec(uint32_t pc, uint32_t n);
uint32_t sm_bench_rd(uint32_t n);
uint32_t sm_bench_run(uint32_t n);
int sm_tr_info(uint64_t *o);
void sm_idle_stats(uint64_t *o);
void sm_rate_stats(uint64_t *o);   /* frame interrupts, frames the game waited for, sound beats, beat base, beat register, touch reads */
void sm_prof2(uint32_t *o);
#ifdef __cplusplus
}
#endif
#endif
