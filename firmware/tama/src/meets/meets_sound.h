/* When each note of the Meets / On is played.
 *
 * SINCE 1 DECEMBER 2026 NOTHING IS STRETCHED (MEETS_SOUND_STRETCH is 1): a note is played for as long as the game counts it, and
 * the rules below, which only ever had the stretch to make up for, find nothing to do. A video of a real toy winning the surfing
 * game gave the figure: the closing run of its win tune, six notes of 64 ticks one after the other, takes 388 ms (1.01 ms a tick);
 * the board played the same run in 424 ms. The 8.75 ms below came from the length of ONE note in an earlier video, and a buzzer's
 * ring makes a single note look longer than it is; the firmware's own timer registers say 8 ms. What follows is the history.
 *
 * The firmware's sound tick was taken to run every 8.75 ms on the toy and every 8 ticks (8 ms) here, so its notes were played 8.75 / 8
 * longer than the game counts them: a note it holds for four sound ticks was 35 ms. The notes of one burst (no silence of
 * MEETS_SOUND_NEW_BURST_TICKS between them) keep their spacing, stretched the same way, and a new burst starts where the game starts it.
 *
 * Stretching means the output falls behind the game by 9.4% of a burst's length. A chime of half a second ends 50 ms late and nobody
 * hears it. But until 27 November 2026 a burst was stretched for as long as it lasted, its silences too, and a row of key beeps is
 * one burst as long as the keys keep coming: eight presses a second for twenty seconds were one burst of 107 beeps, each played later
 * than the one before, the last one 1.9 s after the key ("when inputs are spammed ... the audio seems to queue and continues even
 * after the actions are done"). A game with music all the way through does the same without any key.
 *
 * So the output is only allowed to fall so far behind. Up to MEETS_SOUND_LAG_FREE behind the game everything is as before. Past that,
 * a silence gives the excess back: the note after it starts no more than MEETS_SOUND_LAG_FREE late (a silence is never cut below
 * MEETS_SOUND_REST_MIN of its length), so a row of beeps stays that close to the keys. And a note's stretch is taken back step by
 * step: at MEETS_SOUND_LAG_FULL notes are played at the length the game counts, so music without a single silence stays that close
 * to the game. Every burst up to 0.64 s long is played exactly as before.
 *
 * That limit is for keys. A tune the game plays by itself was held to it too until 30 November 2026, and from 0.64 s in its rests
 * paid for it: in a win tune of 2.5 s the 70 ms rests were played 58 ms and the 35 ms ones 22, the notes at their full length, and
 * it sounded clipped ("the excellent chime when a user wins a game clips"). So the tight limit holds only while keys keep coming: a
 * key went down after the burst began, MEETS_SOUND_KEY_RECENT ago at most (meets_sound_key). A burst that plays by itself may fall
 * MEETS_SOUND_TUNE_LAG_FREE behind (a tune of 2.6 s is played as on the toy, ending a quarter of a second after the game counts
 * it over), and past that its notes and its rests give way together, to none of the stretch at MEETS_SOUND_TUNE_LAG_FULL: the tune
 * runs a little quicker, its rhythm stays.
 *
 * Shared by the firmware (app/meets.cpp onTone) and the PC test. Times in seconds on the audio clock (wall time). */
#ifndef MEETS_SOUND_H
#define MEETS_SOUND_H

#include <stdint.h>

#define MEETS_SOUND_STRETCH          1.0       /* no stretch: the toy plays a tune at the game's own count (it was 1.094 = 8.75 ms / 8 ms) */
#define MEETS_SOUND_NEW_BURST_TICKS  240u      /* this long without a tone event: the next note starts a new burst */
#define MEETS_SOUND_LATE             0.03      /* an event placed this far in the past was held up (a menu, a card write): carry on from now */
#define MEETS_SOUND_LAG_FREE         0.06      /* keys keep coming: behind the game by up to this much, stretched as on the toy */
#define MEETS_SOUND_LAG_FULL         0.12      /* ... by this much: no stretch any more */
#define MEETS_SOUND_TUNE_LAG_FREE    0.25      /* a burst that plays by itself: the same two limits */
#define MEETS_SOUND_TUNE_LAG_FULL    0.40
#define MEETS_SOUND_KEY_RECENT       1.0       /* a key went down no longer ago than this, after the burst began: keys keep coming */
#define MEETS_SOUND_REST_MIN         0.5       /* a silence is never played shorter than this part of its length */

typedef struct MeetsSound {
    uint8_t  any;                   /* an event has been placed */
    uint8_t  sounding;              /* the event before left a note sounding */
    uint32_t last_tick;             /* the game's tick at the event before */
    double   last_out, last_due;    /* where it was placed, and where it would have been with nothing owed */
    double   lead;                  /* this burst's lead over the audio clock (kept for the whole burst: see `lead` below) */
    double   burst_at, key_at;      /* the audio clock when this burst began, and when the game was last given a key press */
    double   worst_lag;             /* statistics: the furthest behind an event was placed since this was last cleared */
} MeetsSound;

/* The factor a note is played at, with the output `lag` seconds behind when it began: the whole stretch up to `free`, none at `full`. */
static inline double meets_sound_factor_in(double lag, double free, double full)
{
    if (lag <= free) return MEETS_SOUND_STRETCH;
    const double f = MEETS_SOUND_STRETCH - (MEETS_SOUND_STRETCH - 1.0) * (lag - free) / (full - free);
    return f < 1.0 ? 1.0 : f;
}
static inline double meets_sound_factor(double lag)                    /* ... while keys keep coming */
{
    return meets_sound_factor_in(lag, MEETS_SOUND_LAG_FREE, MEETS_SOUND_LAG_FULL);
}

/* The game was given a key press (`now`: the audio clock). */
static inline void meets_sound_key(MeetsSound *s, double now)
{
    s->key_at = now;
}

/* A tone event of the game (`on`: 1 a note starts, 2 its pitch changes, 0 it stops) at the game's `tick`. `now`: the audio clock.
 * `lead`: how far ahead of the clock a sound that starts now is to be placed (what the audio task needs, and the sound chip's wake-up
 * when it is in standby); a burst keeps the lead it started with, so a burst that began with the chip waking is not taken for late.
 * Returns the time the event is to be played at. */
static inline double meets_sound_place(MeetsSound *s, uint32_t tick, int on, double now, double lead)
{
    double t, due;
    if (!s->any || (on == 1 && tick - s->last_tick > MEETS_SOUND_NEW_BURST_TICKS)) {
        s->lead = lead; due = now + lead; s->burst_at = now;
        t = due > s->last_out + 0.002 ? due : s->last_out + 0.002;      /* a new burst: where the game starts it, after the one before */
    } else {
        const double span = (double)(tick - s->last_tick) / 1000.0, lag = s->last_out - s->last_due;
        const int keyed = s->key_at > s->burst_at && now - s->key_at < MEETS_SOUND_KEY_RECENT;
        due = now + s->lead;
        if (!keyed) {                                                   /* the burst plays by itself: notes and rests alike */
            t = s->last_out + span * meets_sound_factor_in(lag, MEETS_SOUND_TUNE_LAG_FREE, MEETS_SOUND_TUNE_LAG_FULL);
        } else if (s->sounding) {                                       /* a note ends, or changes its pitch */
            t = s->last_out + span * meets_sound_factor(lag);
        } else {                                                        /* a silence ends: it gives back what is over the limit */
            const double latest = due + MEETS_SOUND_LAG_FREE, least = s->last_out + span * MEETS_SOUND_REST_MIN;
            t = s->last_out + span * MEETS_SOUND_STRETCH;
            if (t > latest) t = latest > least ? latest : least;
        }
    }
    if (t < now - MEETS_SOUND_LATE) { s->lead = lead; due = now + lead; t = due; }   /* the game was held up: carry on from now */
    if (t < s->last_out) t = s->last_out;
    if (t - due > s->worst_lag) s->worst_lag = t - due;
    s->any = 1; s->sounding = on != 0; s->last_tick = tick; s->last_out = t; s->last_due = due;
    return t;
}

#endif
