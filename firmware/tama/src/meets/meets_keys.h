/* Key presses for the Meets / On, given to the firmware when it can take them.
 *
 * The firmware takes a key about 40 ticks after it goes down (its beep), acts on it and redraws (the icon bar: 400 ms on the toy).
 * A press made while that redraw is under way is thrown away, however long the key stays down. On the toy that window is short
 * enough to pass for the toy's pace. Here the game's own code runs at a fraction of the toy's speed between redraws, a key is often
 * followed by two or three of them with short pauses between (opening the icon menu from the room: 1.3 s in all), and presses made
 * at an ordinary pace went missing ("sometimes an input gets eaten", 2026-11-19).
 *
 * So after a press has been taken, the next one is held back until the redraw it set off is over: the firmware has not redrawn and
 * has been back at its main loop's gate for MEETS_KEY_QUIET_TICKS. It is then given as a new press. A press outside that time is
 * passed on at once, as before (the firmware does take keys during the redraws of an animation). A press is given once, or not at
 * all when the firmware stays busy for MEETS_KEY_BUSY_TICKS (a connection attempt): given then, it would act on another screen.
 *
 * A press also does not wait for a redraw to be paid for (the toy's CPU is slow: the picture is drawn at once here and the time the
 * toy needed for it is waited out afterwards, with the main loop standing still). The picture is there already, so that wait is
 * dropped (skip_wait: the host clears MeetsCore.debt) at the moment a key goes down, and for a press after a pause also while the
 * firmware takes it: the room's animation redraws every half second, and the icon menu opened up to 0.3 s late when the press fell
 * into one ("a delay when the menu opens ... only sometimes"). Without a key press nothing is skipped, and in a row of quick
 * presses only the wait under way at each press, so games keep their pace.
 *
 * And a press is not answered with half a second of nothing. Leaving the icon menu with C, the firmware starts its slow countdown
 * (MeetsCore slow timer: 500 ticks, the room animation's frame time) and draws the room only when that has run out: 0.54 s on the toy
 * itself ("the C button feels delayed when exiting the menu", 2026-11-19). When the firmware starts that countdown right after taking a
 * press and then goes back to waiting in its main loop without having drawn anything, the host runs the countdown out at once
 * (meets_keys_first_frame says when). Only that first frame comes sooner: the countdown the firmware starts for the next frame is left
 * alone, and so is every one not started by a key press, and every one the firmware draws a picture before or right after starting
 * (opening the icon menu does: there the next press still has to wait for the redraws, see above).
 *
 * And a press that wakes the toy is not lost. Asleep, the toy is powered down; a key powers it up and the firmware starts from cold (a
 * fresh boot that finds its sleep state in its saved data), and only after its boot (about 55,000 instructions) does it look at the keys,
 * which then have to stay down about 50 ticks more for it to count a press. Seeing none, it takes the wake-up for one of its own and is
 * off again within a second ("I have to double click to make it turn on for real", 2026-11-22). On the toy the boot takes 3 ticks and any
 * real press outlasts it; here it takes 30 to 90, longer than a quick tap. So a press that wakes the toy stays down for the firmware
 * (meets_keys_woke) until the firmware has read the keys in MEETS_KEY_WAKE_SCANS ticks (meets_keys_scanned, after each tick that read them).
 *
 * And a screen that redraws all the time is not waited for. The CONTRAST setting draws about 60 pictures a second, so the redraw "set off
 * by the press" never ended there: the second press took effect two seconds late and the ones after it were dropped ("brightness setting
 * ... is laggy", 2026-11-25; on the PC eight presses 0.6 s apart moved the level twice). The firmware takes keys at any time on such a
 * screen, as it does during the redraws of any animation. So when a press is given after a pause and the firmware has started
 * MEETS_KEY_ANIM_BURSTS redraws or more in the MEETS_KEY_ANIM_TICKS before it, the screen counts as animated and no press is held back
 * until the keys have rested again (the room's own animation is one redraw every half second: far below that).
 * The first build of this only looked when a press came after a pause, so walking into CONTRAST and pressing on without one was held back
 * as before until the keys had rested once ("it doesn't work at first, then it catches up", the same evening). So it also counts: a press
 * given without a pause, when MEETS_KEY_ANIM_MANY redraws began in that time (more than any redraw a key sets off: opening the icon menu
 * is two or three); and while a press is being waited out, that many redraws begun since it was taken.
 * And a row of quick presses on a still screen is not slowed to the toy's drawing pace. Moving along the icon menu costs the toy 0.26 to
 * 0.29 s of drawing a step and 0.43 s at a change of row; with that wait kept, A pressed every 0.2 to 0.3 s came 0.2 to 0.6 s late from
 * the sixth icon on, and one press in six was lost ("when A goes over the outings section sometimes it lags", 2026-12-05). So a press in a
 * row of presses skips the wait like one after a pause when the screen is still: the firmware has begun fewer than two redraws of its own
 * (one that begins more than MEETS_KEY_FRESH_TICKS after a press was given) within MEETS_KEY_STILL_TICKS. That is judged when a press
 * follows a pause; within a row it can only be lost, because a screen's own redraws hide among the keys' while those come quickly.
 * Scenes that the firmware's slow timer paces (two frames a second) count as still and keep their pace: their frames wait for the timer.
 * And a game that draws all the time keeps its pace. MILKYWAY (a download game of the On) has no timer: a step is "move, draw", and the
 * toy's drawing time is all that paces it. With the wait dropped at each key-down, and every wait for MEETS_KEY_FRESH_TICKS after a press
 * that follows a pause, its rocket flew twice as fast while keys were pressed ("Milkyway game speeds up on press", 2026-12-07; on the PC
 * 58 pixels a second at the toy's pace, 115 to 135 here). So no wait is dropped while the screen is redrawing by itself (two redraws of
 * the firmware's own within MEETS_KEY_STILL_TICKS, as above): not at key-down and not while a press is being taken. Menus, the room and
 * CONTRAST are as before. A game that waits longer than that between its frames (the Meets' luggage catch: a step every 0.54 s) still
 * counts as still, and still runs ahead while keys are pressed.
 * Shared by the firmware (app/meets.cpp) and the PC test (budget.c).
 */
#ifndef MEETS_KEYS_H
#define MEETS_KEYS_H

#include <stdint.h>

#define MEETS_KEY_HOLD_TICKS   45     /* a tap is held at least this long: the firmware's press event needs about 40 ticks */
#define MEETS_KEY_TAKEN_TICKS  40     /* down this long: the firmware has taken the press and its redraw is coming */
#define MEETS_KEY_GAP_TICKS    50     /* the firmware needs the key up about this long before it takes the next press */
#define MEETS_KEY_QUIET_TICKS  40     /* at the gate this many ticks without a redraw: the one the key set off is over */
#define MEETS_KEY_START_TICKS  80     /* no redraw this long after a press was taken: it set none off */
#define MEETS_KEY_BUSY_TICKS 2000     /* the longest a press is held back: after that it is dropped */
#define MEETS_KEY_PAUSE_TICKS 300     /* no key for this long: the next press is one "after a pause" */
#define MEETS_KEY_WATCH_TICKS   30     /* down this long: from here on the firmware may take the press (it does at about 39) */
#define MEETS_KEY_FRAME_TICKS 300     /* ... and a frame countdown it starts within this long, with nothing drawn since, is run out */
#define MEETS_KEY_FRAME_COUNT 500     /* the frame countdown: the firmware's slow timer set to this */
#ifndef MEETS_KEY_WAKE_SCANS
#define MEETS_KEY_WAKE_SCANS   80     /* a press that woke the toy stays down until the firmware has read the keys in this many ticks */
#endif
#define MEETS_KEY_WAKE_MAX   3000     /* ... or this long at most */
#define MEETS_KEY_ANIM_TICKS  300     /* this long before a press ... */
#define MEETS_KEY_ANIM_BURSTS   4     /* ... this many redraws begun: the screen redraws all the time, and takes keys while it does */
#define MEETS_KEY_ANIM_MANY     8     /* ... or this many, when the keys have not rested: no redraw set off by a key has that many */
#define MEETS_KEY_STILL_TICKS  450     /* two redraws of the firmware's own within this long: the screen is not still (the room: one every 500) */
#define MEETS_KEY_FRESH_TICKS 100     /* ... and no redraw is waited for this long after it is given: the firmware takes it at 40, and now and then
                                       * draws one more frame of the animation before it acts on it (the menu then came 0.25 s late) */

typedef struct MeetsKeys {
    uint8_t  before;                /* the real keys at the last tick (bit 0 A, 1 B, 2 C) */
    uint8_t  waiting;               /* presses not yet given to the firmware */
    uint8_t  down;                  /* the keys the firmware sees pressed */
    uint8_t  was_up;                /* the firmware has seen the key go up at least once */
    uint8_t  busy, busy_redraw;     /* the firmware is dealing with a press it took; a redraw has been seen since */
    uint8_t  skip_wait;             /* this tick: the host drops the redraw time that is owed */
    uint8_t  fresh;                 /* a press after a pause is being taken */
    uint32_t busy_from, quiet;      /* since when; ticks at the gate since the last redraw */
    uint32_t last_key, fresh_from;  /* the last tick a key was down (real or given); the tick the press after a pause was given */
    uint32_t since[3];              /* the tick a waiting press was made */
    uint32_t down_at[3];            /* the tick the press was given */
    uint32_t up_at[3];              /* the tick the firmware last saw the key go up */
    uint32_t held_back, late;       /* statistics: presses held back; dropped because BUSY_TICKS ran out */
    uint8_t  watch, watch_new;      /* a press is being taken and nothing has been drawn since; the picture count is still to be noted */
    uint8_t  armed;                 /* ... and the firmware has started its frame countdown since */
    uint32_t watch_from, watch_pics;/* since which tick; the host's picture count then */
    uint32_t count_before;          /* the slow timer's count after the tick before */
    uint32_t frames_early;          /* statistics: frame countdowns run out for a key press */
    uint8_t  wake;                  /* the keys that woke the toy: down for the firmware until it has read them for long enough */
    uint32_t wake_scans, wake_from; /* ticks in which it read them since; the tick it woke */
    uint32_t wakes_by_key;          /* statistics */
    uint8_t  redrawing, animated;   /* the tick before paid for a redraw; the screen was redrawing all the time when the press was given */
    uint32_t burst[MEETS_KEY_ANIM_MANY];  /* the ticks the last redraws began at (newest first; +1 so that 0 means none) */
    uint8_t  busy_bursts;           /* redraws begun since the press being waited out was taken */
    uint32_t passed_animated;       /* statistics: presses not held back for that */
    uint32_t given_at;              /* the tick the last press was given (+1 so that 0 means none) */
    uint32_t own[2];                /* the ticks the last two redraws began that no press set off (newest first; +1 so that 0 means none) */
    uint8_t  still;                 /* the screen was still when this row of presses began, and has not started redrawing by itself since */
    uint32_t fresh_still;           /* statistics: presses in a row of presses that did not wait for a redraw, the screen being still */
} MeetsKeys;

/* Call once per tick, before the tick runs. `keys`: the real keys now. `redraw`: this tick pays for a redraw (the firmware's main loop
 * stands still). `at_gate`: the tick before ended with the main loop idle at its gate. Returns the keys the firmware is to see;
 * afterwards k->skip_wait says whether the redraw time owed is to be dropped. */
static inline uint8_t meets_keys_tick(MeetsKeys *k, uint8_t keys, int redraw, int at_gate, uint32_t tick)
{
    const int after_pause = tick - k->last_key >= MEETS_KEY_PAUSE_TICKS;
    const int quiet_screen = !(k->own[1] && tick + 1 - k->own[1] <= MEETS_KEY_STILL_TICKS);   /* the firmware has not been redrawing by itself */
    k->skip_wait = 0;
    if (redraw) k->quiet = 0; else if (at_gate) k->quiet++;
    if (redraw && !k->redrawing) {                        /* a redraw begins */
        for (int i = MEETS_KEY_ANIM_MANY - 1; i > 0; i--) k->burst[i] = k->burst[i - 1];
        k->burst[0] = tick + 1;
        if (!k->given_at || tick + 1 - k->given_at > MEETS_KEY_FRESH_TICKS) { k->own[1] = k->own[0]; k->own[0] = tick + 1; }   /* not the answer to a press */
        if (k->busy && k->busy_bursts < 255) k->busy_bursts++;
    }
    k->redrawing = redraw != 0;
    if (k->busy) {
        const uint32_t age = tick - k->busy_from;
        if (redraw) k->busy_redraw = 1;
        if (k->busy_bursts >= MEETS_KEY_ANIM_MANY) { k->busy = 0; k->animated = 1; }   /* not the redraw of a key: the screen is animated */
        if (k->busy_redraw ? k->quiet >= MEETS_KEY_QUIET_TICKS : age >= MEETS_KEY_START_TICKS) k->busy = 0;
        else if (age >= MEETS_KEY_BUSY_TICKS) { k->busy = 0; if (k->waiting) { k->waiting = 0; k->late++; } }
    }
    for (int i = 0; i < 3; i++) {
        const uint8_t bit = (uint8_t)(1u << i);
        if ((keys & bit) && !(k->before & bit)) {         /* pressed: to be given */
            k->waiting |= bit; k->since[i] = tick;
            if (quiet_screen) k->skip_wait = 1;           /* a screen that redraws by itself keeps its pace */
            if (after_pause) k->still = (uint8_t)quiet_screen;   /* the keys have rested: what the screen did meanwhile was its own doing */
        }
        if (k->down & bit) {
            if (tick - k->down_at[i] == MEETS_KEY_WATCH_TICKS) { k->watch = 1; k->watch_new = 1; k->armed = 0; k->watch_from = tick; }
            if (tick - k->down_at[i] == MEETS_KEY_TAKEN_TICKS) {
                if (k->animated) k->passed_animated++;
                else { k->busy = 1; k->busy_redraw = 0; k->busy_from = tick; k->quiet = 0; k->busy_bursts = 0; }
            }
            if (tick - k->down_at[i] >= MEETS_KEY_HOLD_TICKS && !(k->wake & bit) && (!(keys & bit) || (k->waiting & bit))) {   /* let go (or the next press waits) */
                k->down &= (uint8_t)~bit; k->up_at[i] = tick; k->was_up |= bit;
            }
        }
        if ((k->waiting & bit) && !(k->down & bit) && !k->busy && (!(k->was_up & bit) || tick - k->up_at[i] >= MEETS_KEY_GAP_TICKS)) {
            k->waiting &= (uint8_t)~bit; k->down |= bit; k->down_at[i] = tick;
            {                                             /* is this a screen that redraws all the time? (fewer redraws say so once the keys have rested) */
                const uint32_t oldest = k->burst[(after_pause ? MEETS_KEY_ANIM_BURSTS : MEETS_KEY_ANIM_MANY) - 1];
                k->animated = oldest && tick + 1 - oldest <= MEETS_KEY_ANIM_TICKS;
            }
            if (!quiet_screen) k->still = 0;              /* in a row of presses a screen can only stop being still: its own redraws hide among the keys' */
            if (tick != k->since[i]) k->held_back++;
            if (quiet_screen && (k->still || (tick == k->since[i] && after_pause))) { k->fresh = 1; k->fresh_from = tick; if (!after_pause) k->fresh_still++; }
            k->given_at = tick + 1;
        }
    }
    if (k->wake && tick - k->wake_from >= MEETS_KEY_WAKE_MAX) k->wake = 0;
    if (k->fresh) { if (tick - k->fresh_from <= MEETS_KEY_FRESH_TICKS) k->skip_wait = 1; else k->fresh = 0; }
    if (keys || k->down) k->last_key = tick;
    k->before = keys;
    return k->down;
}

/* Call once per tick, after the tick has run. `count`: the firmware's slow timer (meets_slow_timer). `pictures`: how many pictures the
 * firmware has sent to the LCD so far. `at_gate`: the tick ended with the main loop idle at its gate. Returns 1 when the host is to run
 * the countdown out (meets_slow_timer_expire): the firmware started it at MEETS_KEY_FRAME_COUNT for a press it took, has drawn nothing
 * since the press, and is now idle, waiting for it. */
static inline int meets_keys_first_frame(MeetsKeys *k, uint32_t tick, uint32_t count, uint32_t pictures, int at_gate)
{
    int expire = 0;
    if (k->watch) {
        if (k->watch_new) { k->watch_new = 0; k->watch_pics = pictures; }
        if (pictures != k->watch_pics || tick - k->watch_from > MEETS_KEY_FRAME_TICKS) k->watch = 0;
        else if (!k->armed) { if (count == MEETS_KEY_FRAME_COUNT && k->count_before != count) k->armed = 1; }
        else if (!count) k->watch = 0;      /* stopped again */
        if (k->watch && k->armed && at_gate) {
            expire = 1; k->watch = 0; k->frames_early++;
            k->busy = 0;                    /* the frame that comes now is the answer to the press, and the firmware is idle: the next press need not wait */
        }
    }
    k->count_before = count;
    return expire;
}

/* Call after a tick that woke the toy from sleep (MeetsCore.wakes went up). The keys the firmware saw down then woke it: they stay down
 * until it has looked at them for long enough (a cold start takes longer than a quick tap). */
static inline void meets_keys_woke(MeetsKeys *k, uint32_t tick)
{
    k->wake = k->down; k->wake_scans = 0; k->wake_from = tick;
    if (k->wake) k->wakes_by_key++;
}
/* Call after each tick in which the firmware read the key register (MeetsCore.key_reads went up). */
static inline void meets_keys_scanned(MeetsKeys *k)
{
    if (k->wake && ++k->wake_scans >= MEETS_KEY_WAKE_SCANS) k->wake = 0;
}

#endif
