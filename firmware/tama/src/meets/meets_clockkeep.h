/* The Meets / On's clock chip, kept running while the app is not (2026-11-23).
 *
 * On the toy the clock chip sits on the battery: it counts on while the toy sleeps, is reset or has its program changed, and the game
 * takes its time from it. Here the chip is part of the core, and the core started from nothing each time the app did: the game found a
 * chip that had lost its power, set a placeholder (00:00) and at CONTINUE the date and time of its last save, to the minute. With the
 * board's clock followed that was put right twice at every start; with "Manually select time" nothing put it right, and every restart
 * of the app (a flash, another game, power off) set the game's clock back to its last save.
 *
 * So the host keeps a record of the chip (its registers, its count and the real time that count was read at: MeetsChipRecord, stored by
 * the host per game) and:
 *  - at the start gives the core the chip as the record has it, moved on by the real time since (meets_chip_restore). A toy that was
 *    asleep then starts as the real one does after a sleep: straight from its saved state with the right time, no CONTINUE screen.
 *  - A toy that was awake starts like one whose reset button was pressed: the firmware sets the chip to its default (within the first
 *    seconds: "cold") and at CONTINUE to its saved time. That second set is not the player's doing (the time-setting screen was not
 *    open): the kept time is put back, chip and SoC clock moved together (meets_chip_keep). A set made on the time-setting screen
 *    (a new game, or the player changing the time) is the player's: the record takes the new time.
 *  - Time the core did not count (the board's menu open, a tick the loop dropped) shows as the chip behind the record without any set:
 *    chip and SoC clock are moved up to it.
 *  - When the host itself moves the game's clock (the board's clock followed) or the board's clock is changed, it says so
 *    (meets_chip_rebase): the record takes the chip as it is now.
 * `epoch`: real seconds from the board's clock (any fixed origin), 0 while that clock is not set: nothing is done then.
 * Shared by the firmware (app/meets.cpp) and the PC test.
 */
#ifndef MEETS_CLOCKKEEP_H
#define MEETS_CLOCKKEEP_H

#include <stdint.h>
#include <string.h>

#include "meets_core.h"

#define MEETS_CHIP_MAGIC      0x4B43484Du   /* "MHCK" */
#define MEETS_CHIP_REGS       256           /* all of them: above its clock the chip has battery-backed bytes, and the firmware's "I was asleep" is there */
#define MEETS_CHIP_COLD_TICKS 3000u         /* a chip set this soon after the start: the firmware's default for a chip without power */
#define MEETS_CHIP_SCREEN_TICKS 5000u       /* the time-setting screen open this recently: a set is the player's */
#define MEETS_CHIP_MAX_BEHIND (14u * 86400u)  /* more real time than this since the record: taken as it is all the same, but lost time is not made up beyond it */

typedef struct MeetsChipRecord {
    uint32_t magic;
    uint32_t epoch;                 /* the real time ... */
    uint32_t chip;                  /* ... at which the chip's count was this */
    uint32_t alarm;
    uint8_t  alarm_set;
    uint8_t  regs[MEETS_CHIP_REGS];
} MeetsChipRecord;

typedef struct MeetsChipKeep {
    MeetsChipRecord rec;
    uint8_t  have;                  /* rec is good */
    uint8_t  cold;                  /* the firmware has set its default: the chip does not hold the game's time until the next set */
    uint8_t  dirty;                 /* rec changed: the host stores it (and clears this) */
    uint8_t  screen_seen;
    uint32_t sets_seen, screen_tick, start_tick;
    uint32_t put_back, made_up, taken;   /* statistics: times the kept time was put back after the firmware's own; seconds made up; times a new time was taken */
} MeetsChipKeep;

static inline uint32_t meets_chip_kept(const MeetsChipKeep *k, uint32_t epoch) { return k->rec.chip + (epoch - k->rec.epoch); }

static inline void meets_chip_take(MeetsChipKeep *k, const MeetsCore *c, uint32_t epoch)
{
    k->rec.magic = MEETS_CHIP_MAGIC; k->rec.epoch = epoch; k->rec.chip = c->ext_time;
    k->rec.alarm = c->ext_alarm; k->rec.alarm_set = (uint8_t)(c->ext_alarm_set != 0);
    memcpy(k->rec.regs, c->ext, MEETS_CHIP_REGS);
    k->have = 1; k->dirty = 1;
}
/* The chip's registers alone, for the record's next storing (a toy asleep or awake when the app stops makes the difference at the start). */
static inline void meets_chip_note_regs(MeetsChipKeep *k, const MeetsCore *c)
{
    if (!k->have || k->cold) return;
    if (k->rec.alarm_set != (uint8_t)(c->ext_alarm_set != 0) || memcmp(k->rec.regs, c->ext, MEETS_CHIP_REGS)) {
        k->rec.alarm = c->ext_alarm; k->rec.alarm_set = (uint8_t)(c->ext_alarm_set != 0);
        memcpy(k->rec.regs, c->ext, MEETS_CHIP_REGS);
        k->dirty = 1;
    }
}
/* Moves the chip and the SoC clock together by `d` seconds (the alarm with them, so the next wake-up stays as far away). */
static inline void meets_chip_shift(MeetsCore *c, int32_t d)
{
    c->ext_time += (uint32_t)d;
    if (c->ext_alarm_set) c->ext_alarm += (uint32_t)d;
    c->rtc_sec = (uint32_t)((((int64_t)c->rtc_sec + d) % 86400 + 86400) % 86400);
}

/* Before the core's first instruction: `rec` as the host stored it (NULL or not valid: nothing kept). Returns 1 when the chip was given back. */
static inline int meets_chip_restore(MeetsChipKeep *k, MeetsCore *c, const MeetsChipRecord *rec, uint32_t epoch, uint32_t tick)
{
    memset(k, 0, sizeof *k);
    k->start_tick = tick; k->sets_seen = c->ext_sets;
    if (!rec || rec->magic != MEETS_CHIP_MAGIC || !epoch || epoch < rec->epoch) return 0;
    k->rec = *rec; k->have = 1;
    memcpy(c->ext, rec->regs, MEETS_CHIP_REGS);
    c->ext_time = meets_chip_kept(k, epoch); c->ext_ms = 0;
    c->ext_alarm = rec->alarm; c->ext_alarm_set = rec->alarm_set;
    return 1;
}

/* The host moved the game's clock itself, or the board's clock was changed: the chip as it is now is the time to keep. */
static inline void meets_chip_rebase(MeetsChipKeep *k, const MeetsCore *c, uint32_t epoch)
{
    if (!epoch || k->cold || !k->have) return;   /* (never the first record: before a cold start's default has come the chip holds nothing) */
    meets_chip_take(k, c, epoch);
}

/* Call about once a second (and right after a tick in which c->ext_sets changed). `time_screen`: the time-setting screen is open
 * (meets_time_screen_open). Returns the seconds the game's clock was moved by (0: none). */
static inline int32_t meets_chip_keep(MeetsChipKeep *k, MeetsCore *c, uint32_t epoch, int time_screen, uint32_t tick)
{
    if (time_screen) { k->screen_seen = 1; k->screen_tick = tick; }
    if (!epoch) { k->sets_seen = c->ext_sets; return 0; }
    if (c->ext_sets != k->sets_seen) {
        k->sets_seen = c->ext_sets;
        const int by_player = k->screen_seen && tick - k->screen_tick < MEETS_CHIP_SCREEN_TICKS;
        if (!by_player && tick - k->start_tick < MEETS_CHIP_COLD_TICKS) { k->cold = 1; return 0; }       /* the default of a cold start */
        if (k->cold && !by_player && k->have) {                                                        /* CONTINUE: the time of the last save */
            const int32_t d = (int32_t)(meets_chip_kept(k, epoch) - c->ext_time);
            k->cold = 0;
            meets_chip_shift(c, d);
            k->put_back++;
            meets_chip_take(k, c, epoch);                                                              /* (its registers are the firmware's new ones) */
            return d;
        }
        k->cold = 0;                                                                                   /* the player's, or no record yet */
        meets_chip_take(k, c, epoch);
        k->taken++;
        return 0;
    }
    if (k->cold) return 0;
    if (!k->have) {                                                                                    /* the first record: the game is running with the chip as it is */
        if (tick - k->start_tick >= MEETS_CHIP_COLD_TICKS) meets_chip_take(k, c, epoch);                /* (not before a cold start's default would have come) */
        return 0;
    }
    const int32_t behind = (int32_t)(meets_chip_kept(k, epoch) - c->ext_time);
    if (behind >= 2 && (uint32_t)behind < MEETS_CHIP_MAX_BEHIND) {                                      /* time the core did not count */
        meets_chip_shift(c, behind);
        k->made_up += (uint32_t)behind;
        return behind;
    }
    if (behind <= -2 || (uint32_t)behind >= MEETS_CHIP_MAX_BEHIND) meets_chip_take(k, c, epoch);        /* ahead of the record (not ours to undo): kept as it is */
    return 0;
}

#endif
