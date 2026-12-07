// A small C face for the E0C6S46/48 core (TamaLIB, see cpu.c), so the app code never includes its headers: they define short type names
// and macros (LCD_WIDTH ...) that clash with the rest of the firmware. 32 x 16 dot LCD, 8 icons, one buzzer, three keys.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*E0c6Sound)(uint32_t freq_dhz, int enable);  // the buzzer: frequency in 0.1 Hz, on / off

#define E0C6_LCD_W 32
#define E0C6_LCD_H 16
#define E0C6_ICONS 8
#define E0C6_TICK_HZ 32768  // the core's own clock: every timer runs from it

// `program`: the ROM as 12-bit words (up to 8192) that must stay valid. The buzzer callback may be NULL.
void e0c6g_init(const uint16_t *program, E0c6Sound sound);
void e0c6g_reset(void);
// Runs instructions until `ticks` 32768 Hz ticks have passed (a little more: whole instructions). Returns the ticks actually run.
uint32_t e0c6g_run(uint32_t ticks);
// Every tick run so far: the toy's own clock. Right inside the buzzer callback too, while a run is under way.
uint64_t e0c6g_ticks(void);
void e0c6g_key(int key, int down);  // 0 left, 1 middle, 2 right
int e0c6g_min_tap_ms(void);         // how long a quick tap must stay down for this game (80 ms; Tamaotch 180 ms)
// Fast menus (off by default: the toy's own speed throughout): a key going down is answered sooner by a short burst of a faster
// processor, while a mini-game or tune the program plays through keeps the toy's pace. The timers always keep the toy's time
// (e0c6_glue.c).
void e0c6g_set_fast_menus(int on);
// The knock sensor behind the screen of the Angel, Morino, Genjintchi, Umino and Tamaotch (the toy's fourth input, K03).
int e0c6g_has_sensor(void);         // this game has one
void e0c6g_sensor(int knocking);    // while 1 the sensor chatters as it does when the toy is tapped; 0: at rest
const uint8_t *e0c6g_lcd(void);     // 16 rows of 32 dots, 1 = dark (with the English words in, where e0c6g_has_english)
int e0c6g_has_english(void);        // this game's Japanese words have English ones (e0c6_text.h: the Umino)
void e0c6g_set_english(int on);     // 1 (the default): show them; 0: the game's own Japanese
const uint8_t *e0c6g_icons(void);   // 8 icons, 1 = on
int e0c6g_icon_set(void);           // whose icons are on the glass: the index into E0C6_ICON_SETS (app/e0c6_icons.h), or -1 for none of them
int e0c6g_crashed(void);            // an op-code the core does not know stopped it
uint32_t e0c6g_crash_pc(void);
uint32_t e0c6g_state_size(void);
void e0c6g_state_save(uint8_t *out);
int e0c6g_state_load(const uint8_t *in, uint32_t size);  // 1 = accepted
// The game's RAM, one 4-bit nibble per address (0 .. 0x2FF; the P1 chip stops at 0x27F). Out-of-range reads give 0, writes are ignored.
int e0c6g_ram_get(int nibble_addr);
// The game's time of day in its RAM (only ROMs whose clock fields are known; see the table in e0c6_glue.c).
int e0c6g_clock_known(void);
int e0c6g_clock_pulse(int *window_s);  // a nibble that changes while the clock runs (-1: none), and how long it may stay still
int e0c6g_clock_get(int *hour, int *minute, int *second);  // 1: exact seconds, 2: only tens of seconds, 0: nonsense in RAM
void e0c6g_clock_set(int hour, int minute, int second);
// The game's own sound setting back on (P1, P2, Angel, Morino; nothing for the others). Called after a start or a resume.
void e0c6g_sound_on(void);
void e0c6g_ram_set(int nibble_addr, int value);

#ifdef __cplusplus
}
#endif
