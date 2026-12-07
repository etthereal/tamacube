#include "e0c6_glue.h"

#include "cpu.h"
#include "hal.h"
#include "hw.h"

static uint8_t lcd[LCD_HEIGHT][LCD_WIDTH];
static uint8_t icons[ICON_NUM];
static E0c6Sound onSound;
static uint32_t buzzerDhz;
static uint8_t buzzerOn;
static int crashed;
static uint32_t crashPc;
static uint32_t errorsShown;

static void *h_malloc(u32_t n) { (void)n; return NULL; }
static void h_free(void *p) { (void)p; }
static void h_halt(void) {}
static bool_t h_log_on(log_level_t level) { (void)level; return 0; }
static void h_log(log_level_t level, char *fmt, ...) { (void)level; (void)fmt; errorsShown++; }
static void h_sleep(timestamp_t t) { (void)t; }
static timestamp_t h_timestamp(void) { return 0; }
static void h_update(void) {}
static void h_matrix(u8_t x, u8_t y, bool_t v) {
	if (x < LCD_WIDTH && y < LCD_HEIGHT) {
		lcd[y][x] = v;
	}
}
static void h_icon(u8_t i, bool_t v) {
	if (i < ICON_NUM) {
		icons[i] = v;
	}
}
static void h_frequency(u32_t dhz) {
	buzzerDhz = dhz;
	if (buzzerOn && onSound) {
		onSound(dhz, 1);
	}
}
static void h_play(bool_t en) {
	buzzerOn = en;
	if (onSound) {
		onSound(buzzerDhz, en);
	}
}
static int h_handler(void) { return 0; }

hal_t *g_hal;
static void clockSelect(const uint16_t *program);
static void textSelect(const uint16_t *program);
static const uint16_t *program_words;  /* the ROM: which game this is (e0c6g_sound_on) */
static hal_t hal = {h_malloc, h_free, h_halt, h_log_on, h_log, h_sleep, h_timestamp, h_update, h_matrix, h_icon, h_frequency, h_play, h_handler};

void e0c6g_init(const uint16_t *program, E0c6Sound sound) {
	g_hal = &hal;
	onSound = sound;
	crashed = 0;
	buzzerOn = 0;
	for (int y = 0; y < LCD_HEIGHT; y++) {
		for (int x = 0; x < LCD_WIDTH; x++) {
			lcd[y][x] = 0;
		}
	}
	for (int i = 0; i < ICON_NUM; i++) {
		icons[i] = 0;
	}
	program_words = program;
	hw_select_device(program);
	clockSelect(program);
	textSelect(program);
	cpu_init(program, NULL, 1000000);
	hw_init();
	cpu_set_speed(0);  // as fast as it is asked: the app paces the ticks against the wall clock
}

void e0c6g_reset(void) {
	crashed = 0;
	buzzerOn = 0;
	for (int y = 0; y < LCD_HEIGHT; y++) {
		for (int x = 0; x < LCD_WIDTH; x++) {
			lcd[y][x] = 0;
		}
	}
	for (int i = 0; i < ICON_NUM; i++) {
		icons[i] = 0;
	}
	cpu_reset();
	hw_init();
}

/* ---- the sensor behind the screen ---------------------------------------------------------------------------------------------
 * Angel, Morino, Genjintchi, Umino and Tamaotch have a fourth input, K03: a knock sensor (the real toys are tapped on the case; it is
 * "screenFrame" in BrickEmuPy's descriptions of them). A knock is not a level: the sensor chatters, and the games look for that. Tamaotch
 * reads the port 16 times a millisecond apart, every other tick, and wants to see K03 change (its code at 0x8EF); held low it never
 * counts. Measured on the PC, 26 November: K03 held low for 0.4 s changes nothing in the Angel, the Morino or Tamaotch, K03 flipped
 * every 2 ms changes their memory every time and gives Tamaotch its sensor event (8 in its key cell 0x124); every 5 ms only sometimes.
 * So while the board says "knock" (a finger on its touch screen, app/e0c6.cpp) K03 flips every 1.2 to 2.2 ms of the toy's time. The
 * gaps are uneven on purpose: flipped every 64 ticks exactly, K03 was in step with the games' own 256 Hz timer, which then read the
 * same level every time (the Angel noticed 0 of 8 knocks, the Morino 2). */
static uint8_t sensor_on, sensor_low;
static uint32_t sensor_flipped_at, sensor_gap = 53, sensor_noise = 0xACE1u;

int e0c6g_has_sensor(void) {
	if (!program_words) {
		return 0;
	}
	const uint16_t w0 = program_words[0], w1 = program_words[1];
	return (w0 == 0xFC4 && w1 == 0xFC5)     /* Angel, Morino */
		|| (w0 == 0x581 && w1 == 0xB70) /* Genjintchi (and Mothra, which has the same first words and no sensor: K03 does nothing there) */
		|| (w0 == 0xE0F && w1 == 0xE80) /* Umino */
		|| (w0 == 0xE50 && w1 == 0x002); /* Tamaotch */
}

void e0c6g_sensor(int knocking) {
	if (!knocking && (sensor_on || sensor_low)) {
		cpu_set_input_pin(PIN_K03, PIN_STATE_HIGH);  /* at rest */
		sensor_low = 0;
	}
	sensor_on = knocking ? 1 : 0;
}

/* The toy's own time, for the app's sound events: every tick run through e0c6g_run since the start, read from inside the buzzer
 * callback too (the core's own counter is 32 bits and comes back with a saved game, so it is not used as it is). */
static uint64_t ticks_done;
static uint32_t run_from;
static uint8_t in_run;

uint64_t e0c6g_ticks(void) {
	return ticks_done + (in_run ? (uint32_t)(*cpu_get_state()->tick_counter - run_from) : 0u);
}

/* Fast menus (e0c6g_set_fast_menus; off: the toy's own speed throughout). The Angel's program runs in passes: read the keys, work, draw, halt until the next timer tick. A pass is about 0.4 s
 * of its 32768 Hz processor (0.35 to 0.63 s after a key, 1.0 s to open the clock) and ends in two halts some 15 ms apart, so a key is
 * answered 0.3 to 0.65 s after it goes down. With fast menus a key going down lets the processor run eight times as fast until two
 * passes have ended (the one the key fell into, and the one after, which answers a key that came too late for the first), then it
 * is the toy's again. What the program plays through without a halt (the Angel's mini-game: stretches of two and three seconds) must
 * keep the toy's pace: no burst starts when the program has already worked LONG_WORK without a halt, and a burst that runs into such
 * a stretch ends there, so at most 0.7 s of one is hurried, once, after a key. BURST_TICKS is a last limit. The price: after a key the
 * pet's own animation is up to two passes ahead. A program that never halts (the P1 and P2) gets no burst at all.
 * Work is counted in ticks of the toy's time, eight for one while a burst runs (step counts will not do: the Angel switches to its
 * 1 MHz clock for moments, thousands of instructions in a few milliseconds).
 *
 * It was first a faster processor for the whole game (2 x, 4 x): every pass was shorter, so the pet's animation and the mini-game
 * ran faster too (the owner on a board, 2 December 2026: "The game is unplayable on the angel at 2x, 4x speed. Is it possible to
 * make only the menuing faster...?"). 1.5 x throughout was offered beside this for a try and taken out on the owner's word ("its
 * not needed"). The timers are never touched: the clock keeps the toy's time. Nothing of this is part of a saved game. */
#define BURST_PERCENT 800u
#define BURST_TICKS 4915u    /* 150 ms */
#define PASS_WORK 3277u      /* 100 ms of work without a halt: a pass, not the 14 ms between its two closing halts */
#define LONG_WORK 22938u     /* 0.7 s of work without a halt: longer than a pass that answers a key (0.63 s at most) */
static uint8_t fastMenus, burstOn, burstPasses, wasHalted, keysHeld;
static uint32_t burstStart, workSinceHalt = LONG_WORK, workSeenAt;

static void burst_end(void) {
	if (burstOn) {
		burstOn = 0;
		cpu_set_osc1_percent(100);
	}
}

void e0c6g_set_fast_menus(int on) {
	fastMenus = on != 0;
	burstOn = 0;
	cpu_set_osc1_percent(100);
}

uint32_t e0c6g_run(uint32_t ticks) {
	state_t *s = cpu_get_state();
	const uint32_t start = *s->tick_counter;
	run_from = start;
	in_run = 1;
	while ((uint32_t)(*s->tick_counter - start) < ticks) {
		{
			const uint32_t now = *s->tick_counter;
			const uint8_t halted = *s->cpu_halted ? 1 : 0;
			const uint32_t worked = (uint32_t)(now - workSeenAt) * (burstOn ? BURST_PERCENT / 100u : 1u);
			workSeenAt = now;
			if (halted) {
				if (!wasHalted && burstOn && workSinceHalt >= PASS_WORK && ++burstPasses >= 2)
					burst_end();
				workSinceHalt = 0;
			} else if (workSinceHalt < 0x40000000u) {
				workSinceHalt += worked;
			}
			wasHalted = halted;
			if (burstOn && ((uint32_t)(now - burstStart) >= BURST_TICKS || workSinceHalt >= LONG_WORK))
				burst_end();
		}
		if (sensor_on && (uint32_t)(*s->tick_counter - sensor_flipped_at) >= sensor_gap) {
			sensor_flipped_at = *s->tick_counter;
			sensor_noise = (sensor_noise >> 1) ^ ((0u - (sensor_noise & 1u)) & 0xB400u);  /* a 16-bit shift register: 40 to 71 ticks */
			sensor_gap = 40 + (sensor_noise & 31);
			sensor_low ^= 1;
			cpu_set_input_pin(PIN_K03, sensor_low ? PIN_STATE_LOW : PIN_STATE_HIGH);
		}
		if (cpu_step()) {
			crashed = 1;
			crashPc = *s->pc;
			break;
		}
	}
	const uint32_t ran = *s->tick_counter - start;
	in_run = 0;
	ticks_done += ran;
	return ran;
}

void e0c6g_key(int key, int down) {
	const uint8_t bit = (uint8_t)(1u << (key & 3));
	if (down && !(keysHeld & bit) && fastMenus && (burstOn || workSinceHalt < LONG_WORK)) {
		burstOn = 1;  /* (a second key inside a burst starts it afresh) */
		burstPasses = 0;
		burstStart = *cpu_get_state()->tick_counter;
		cpu_set_osc1_percent(BURST_PERCENT);
	}
	keysHeld = down ? (uint8_t)(keysHeld | bit) : (uint8_t)(keysHeld & ~bit);
	hw_set_button(key == 0 ? BTN_LEFT : key == 1 ? BTN_MIDDLE : BTN_RIGHT, down ? BTN_STATE_PRESSED : BTN_STATE_RELEASED);
}

/* ---- English words in place of the Japanese ------------------------------------------------------------------------------------
 * The owner, 1 December: the Japanese classic games' few words in English, kept in the firmware (the Umino first, then the Angel,
 * the Japanese P1, the P2, Genjintchi, the Morino, Mothra and Tamaotch). Its ROM cannot hold them itself: the game draws every
 * word from one table of 16 letter pictures (page 0x14, picked by a nibble), all 16 are kana, and the English needs 23 of them; the
 * ROM has 20 unused words. So the picture is changed instead, never the game: wherever a whole Japanese word stands exactly as the game
 * draws it (e0c6_text.h, cut from its own screens), the English is drawn there, in the English P1's own lettering. The game's memory,
 * its saves and the ROM file on the card are untouched. */
#include "e0c6_text.h"
static const E0c6Word *words;
static int wordCount, englishOn = 1;
static uint8_t shown[LCD_HEIGHT][LCD_WIDTH];

static uint32_t programHash(void);
static void textSelect(const uint16_t *program) {
	(void)program;
	words = 0;
	wordCount = 0;
	/* By the checksum of the whole program: the Japanese P1 and the English one start alike, and only the Japanese one has words to change */
	const uint32_t h = programHash();
	for (int i = 0; i < E0C6_ENGLISH_GAME_COUNT; i++) {
		if (E0C6_ENGLISH_GAMES[i].hash == h) {
			words = E0C6_ENGLISH_GAMES[i].words;
			wordCount = E0C6_ENGLISH_GAMES[i].count;
		}
	}
}

int e0c6g_has_english(void) { return wordCount > 0; }
void e0c6g_set_english(int on) { englishOn = on != 0; }

const uint8_t *e0c6g_lcd(void) {
	if (!wordCount || !englishOn) {
		return &lcd[0][0];
	}
	for (int y = 0; y < LCD_HEIGHT; y++) {
		for (int x = 0; x < LCD_WIDTH; x++) {
			shown[y][x] = lcd[y][x];
		}
	}
	for (int half = 0; half < 2; half++) {  /* the top 8 rows, then the bottom 8: each word stands in one of them */
		uint8_t column[LCD_WIDTH];
		for (int x = 0; x < LCD_WIDTH; x++) {
			uint8_t v = 0;
			for (int r = 0; r < 8; r++) {
				v |= (uint8_t)((lcd[half * 8 + r][x] ? 1 : 0) << r);
			}
			column[x] = v;
		}
		for (int i = 0; i < wordCount; i++) {
			const E0c6Word *w = &words[i];
			int same = w->x + w->n <= LCD_WIDTH;
			for (int c = 0; same && c < w->n; c++) {
				same = column[w->x + c] == w->jp[c];
			}
			if (!same) {
				continue;
			}
			for (int c = 0; c < w->n; c++) {
				for (int r = 0; r < 8; r++) {
					shown[half * 8 + r][w->x + c] = (w->en[c] >> r) & 1;
				}
			}
		}
	}
	return &shown[0][0];
}
const uint8_t *e0c6g_icons(void) { return icons; }
int e0c6g_crashed(void) { return crashed; }
uint32_t e0c6g_crash_pc(void) { return crashPc; }
uint32_t e0c6g_state_size(void) { return cpu_state_size(); }
void e0c6g_state_save(uint8_t *out) { cpu_state_save(out); }
int e0c6g_state_load(const uint8_t *in, uint32_t size) {
	for (int y = 0; y < LCD_HEIGHT; y++) {
		for (int x = 0; x < LCD_WIDTH; x++) {
			lcd[y][x] = 0;
		}
	}
	for (int i = 0; i < ICON_NUM; i++) {
		icons[i] = 0;
	}
	if (cpu_state_load(in, size) != 0) {  // the load pushes the display memory to the LCD again
		return 0;
	}
	burst_end();  /* (a fast-menus burst under way belongs to the game that was running) */
	keysHeld = 0;
	wasHalted = 0;
	workSinceHalt = LONG_WORK;  /* "no halt seen yet": no burst before the program has halted once */
	workSeenAt = *cpu_get_state()->tick_counter;
	/* Nothing is held when a game comes back. A save made on the way out through the menu has C down (holding C opens the menu),
	 * and the app, which starts with no key down, never let it go: the Digital Monster saw every key with C held (20 November). */
	for (int key = 0; key < 3; key++) {
		e0c6g_key(key, 0);
	}
	sensor_on = 1;  /* (so that the next line puts K03 at rest whatever the save held) */
	e0c6g_sensor(0);
	hw_release_test_pads();  /* a save from before 27 November holds K10-K13 low: the test pads shorted, a debug mode on */
	return 1;
}

/* Which toy's glass this is, for the icons printed on it (app/e0c6_icons.h, in that order): 0 the P1 and P2, 1 the Angel, 2 the Morino,
 * 3 Genjintchi, 4 Umino, 5 Tamaotch, 6 Mothra; -1 for a toy without icons of its own there (anything unknown). The Angel and the
 * Morino share their first four words: the fifth tells them apart. Mothra starts with Genjintchi's first words and showed its
 * icons until 27 November 2026 (the owner: "they share with genjitchi and they're incorrect"); no Mothra ROM was at hand to pick a
 * word of its own from, so Genjintchi is known by a checksum of its whole program and whatever else starts that way is Mothra. */
#define GENJINTCHI_PROGRAM_HASH 0x03A7B016u   /* FNV-1a over the 8192 twelve-bit words (TamagotchiGenjintch.bin, 16384 bytes) */
static uint32_t programHash(void) {
	uint32_t h = 2166136261u;
	for (int i = 0; i < 8192; i++) {
		h = (h ^ (uint32_t)(program_words[i] & 0xFFF)) * 16777619u;
	}
	return h;
}

int e0c6g_icon_set(void) {
	if (!program_words) {
		return -1;
	}
	const uint16_t w0 = program_words[0], w1 = program_words[1];
	if (w0 == 0xFA2 && w1 == 0xC87) {
		return 0;
	}
	if (w0 == 0xFC4 && w1 == 0xFC5) {
		return program_words[4] == 0x5C8 ? 1 : program_words[4] == 0x5CA ? 2 : -1;
	}
	if (w0 == 0x581 && w1 == 0xB70) {
		return programHash() == GENJINTCHI_PROGRAM_HASH ? 3 : 6;
	}
	if (w0 == 0xE0F && w1 == 0xE80) {
		return 4;
	}
	if (w0 == 0xE50 && w1 == 0x002) {
		return 5;
	}
	return -1;
}

/* How long a quick tap has to stay down for this game to count it. The P1 family reads its keys every 27 ms; Tamaotch only counts a key
 * it has seen at three of its 51 ms ticks, so a tap of 80 ms never counted: its A did not mark the clock as set and C would not
 * confirm it. With 180 ms, 15 of 20 single presses count (the rest meet the game's own half-second repeat), measured 26 November. */
int e0c6g_min_tap_ms(void) {
	const int tamaotch = program_words && program_words[0] == 0xE50 && program_words[1] == 0x002;
	return tamaotch ? 180 : 80;
}

int e0c6g_ram_get(int n) {
	if (n < 0 || n >= MEM_RAM_SIZE) {
		return 0;
	}
	return GET_RAM_MEMORY(cpu_get_state()->memory, n);
}

void e0c6g_ram_set(int n, int v) {
	if (n < 0 || n >= MEM_RAM_SIZE) {
		return;
	}
	SET_RAM_MEMORY(cpu_get_state()->memory, n, v);
}

/* ---- the game's own clock in RAM ------------------------------------------------------------------------------------------------
 * Where each ROM keeps its time of day (found by watching which RAM nibbles count like a clock, tools/e0c6-test/clockscan.py), keyed
 * by the ROM's first two words. A nibble address of -1 means the game has no such field. Only ROMs whose clock was checked by writing
 * test times (rolling over midnight and noon correctly) are listed. Not listed: the Digimon V1-V3 (their hour field counts hours
 * since the start, it never wraps at 24), Umino (its two hour fields do not wrap together after a write), Yasashii (its clock runs at
 * 60 times here) and Tamaotch (no clock counters found). */
enum { HK_BIN24, HK_12PM };
typedef struct {
	uint16_t w0, w1;
	int16_t secU, secT, minU, minT, hour;
	uint8_t kind;
} ClockLayout;
static const ClockLayout clockLayouts[] = {
	{0x0FA2, 0x0C87, -1, 0x011, 0x012, 0x013, 0x014, HK_BIN24},    /* Tamagotchi P1 (two dumps), P2: hour = 16 * [015] + [014] */
	{0x0FC4, 0x0FC5, -1, 0x011, 0x012, 0x013, 0x014, HK_BIN24},    /* Angel, Morino: the same block */
	{0x0581, 0x0B70, 0x01A, 0x01B, 0x01C, 0x01D, 0x01E, HK_12PM},  /* Genjintchi, Mothra: hour 1..12 at [01E], pm flag at [01F] */
};
static const ClockLayout *clock_layout;

static void clockSelect(const uint16_t *program) {
	clock_layout = NULL;
	for (unsigned i = 0; i < sizeof clockLayouts / sizeof clockLayouts[0]; i++) {
		if (program[0] == clockLayouts[i].w0 && program[1] == clockLayouts[i].w1) {
			clock_layout = &clockLayouts[i];
		}
	}
}

int e0c6g_clock_known(void) { return clock_layout != NULL; }

/* The nibble that moves at the slowest steady rate we can watch to tell that the clock is running (an unset game keeps its clock
 * still), and how many seconds without a change still count as running. */
int e0c6g_clock_pulse(int *window_s) {
	if (!clock_layout) {
		return -1;
	}
	*window_s = clock_layout->secT >= 0 ? 30 : 150;
	return e0c6g_ram_get(clock_layout->secT >= 0 ? clock_layout->secT : clock_layout->minU);
}

/* Time of day of the game: returns 1 when the seconds are exact, 2 when only the tens of seconds are known, 0 on nonsense. */
int e0c6g_clock_get(int *hour, int *minute, int *second) {
	const ClockLayout *c = clock_layout;
	if (!c) {
		return 0;
	}
	const int mu = e0c6g_ram_get(c->minU), mt = e0c6g_ram_get(c->minT);
	int h = -1;
	switch (c->kind) {
	case HK_BIN24: h = e0c6g_ram_get(c->hour) + 16 * e0c6g_ram_get(c->hour + 1); break;
	case HK_12PM: {
		const int h12 = e0c6g_ram_get(c->hour);
		h = (h12 >= 1 && h12 <= 12) ? h12 % 12 + 12 * (e0c6g_ram_get(c->hour + 1) & 1) : -1;
		break;
	}
	}
	const int st = c->secT >= 0 ? e0c6g_ram_get(c->secT) : 0;
	const int su = c->secU >= 0 ? e0c6g_ram_get(c->secU) : 0;
	if (h < 0 || h > 23 || mu > 9 || mt > 5 || st > 5 || su > 9) {
		return 0;
	}
	*hour = h;
	*minute = mt * 10 + mu;
	*second = st * 10 + (c->secU >= 0 ? su : 5);
	return c->secU >= 0 ? 1 : 2;
}

/* The games' own sound setting: the nibble their code checks before it starts a sound (0 = muted). Found 20 November by setting each
 * RAM nibble in a running game and counting the beeps of its keys; the P1 reads it at 0x0C0. The owner's P1 and P2 saves were all
 * muted. Not found for Genjintchi, Mothra, Umino, Yasashii or the Digimon (which have none, or keep it elsewhere). */
static const struct { uint16_t word0, word1, nibble; } soundSwitches[] = {
	{0x0FA2, 0x0C87, 0x07B},  /* Tamagotchi P1 (two dumps), P2 */
	{0x0FC4, 0x0FC5, 0x07B},  /* Angel, Morino */
};

void e0c6g_sound_on(void) {
	for (unsigned i = 0; i < sizeof soundSwitches / sizeof soundSwitches[0]; i++) {
		if (program_words[0] == soundSwitches[i].word0 && program_words[1] == soundSwitches[i].word1) {
			e0c6g_ram_set(soundSwitches[i].nibble, 0xF);
		}
	}
}

void e0c6g_clock_set(int hour, int minute, int second) {
	const ClockLayout *c = clock_layout;
	if (!c) {
		return;
	}
	e0c6g_ram_set(c->minU, minute % 10);
	e0c6g_ram_set(c->minT, minute / 10);
	if (c->secT >= 0) {
		e0c6g_ram_set(c->secT, second / 10);
	}
	if (c->secU >= 0) {
		e0c6g_ram_set(c->secU, second % 10);
	}
	switch (c->kind) {
	case HK_BIN24:
		e0c6g_ram_set(c->hour, hour & 15);
		e0c6g_ram_set(c->hour + 1, hour >> 4);
		break;
	case HK_12PM:
		e0c6g_ram_set(c->hour, hour % 12 == 0 ? 12 : hour % 12);
		e0c6g_ram_set(c->hour + 1, hour >= 12);
		break;
	}
}
