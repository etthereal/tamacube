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

uint32_t e0c6g_run(uint32_t ticks) {
	state_t *s = cpu_get_state();
	const uint32_t start = *s->tick_counter;
	while ((uint32_t)(*s->tick_counter - start) < ticks) {
		if (cpu_step()) {
			crashed = 1;
			crashPc = *s->pc;
			break;
		}
	}
	return *s->tick_counter - start;
}

void e0c6g_key(int key, int down) {
	hw_set_button(key == 0 ? BTN_LEFT : key == 1 ? BTN_MIDDLE : BTN_RIGHT, down ? BTN_STATE_PRESSED : BTN_STATE_RELEASED);
}

const uint8_t *e0c6g_lcd(void) { return &lcd[0][0]; }
const uint8_t *e0c6g_icons(void) { return icons; }
int e0c6g_is_digimon(void) { return hw_is_digimon(); }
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
	/* Nothing is held when a game comes back. A save made on the way out through the menu has C down (holding C opens the menu),
	 * and the app, which starts with no key down, never let it go: the Digital Monster saw every key with C held (20 November). */
	for (int key = 0; key < 3; key++) {
		e0c6g_key(key, 0);
	}
	return 1;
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
