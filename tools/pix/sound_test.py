"""Runs a fresh Pix through scripted button presses and writes everything it played to a WAV file (48 kHz, 16-bit mono).
Usage: python sound_test.py out.wav [step ...]     steps as in walk.py: a, b, c (press), s (shutter), a number (frames to
wait); "a:90" waits 90 frames after the press. The run starts 500 frames in (the language menu on a fresh toy).
Prints how much of it was sound, and the frame and melody number of each melody started (the firmware's own numbering,
the one its TEST SOUND screen uses). Frames while the toy is switched off are written as silence."""
import sys, time, wave
import numpy as np
from pixpc import Pix
import pixhw

MELODIES = 0x1007cbd8           # the firmware's table of melodies (pointers to notes); for naming them only
CURRENT = 0x3000310c            # the note player's pointer to the melody it plays


def run(steps, start=500, limit=None):
    pix = Pix(); hw = pixhw.build(pix)
    table = pix.mem(MELODIES, 4 * 58)
    melody = {v: i for i, v in enumerate(np.frombuffer(table, '<u4'))} if table else {}
    per = pixhw.Speaker.RATE // pixhw.FPS
    chunks, starts = [], []
    state = {'frame': 0, 'ptr': 0, 'stopped': False}
    t0 = time.time()

    def frames(n):
        for _ in range(n):
            if limit and time.time() - t0 > limit:
                state['stopped'] = True; return False
            was_on = hw['power'].on
            why = pixhw.frame(pix, hw)
            if not was_on and not hw['power'].on:
                chunks.append(np.zeros(per, np.int16))          # switched off: the clock moves, nothing plays
            else:
                chunks.append(hw['audio'].take())
                p = pix.u32(CURRENT) or 0
                if p and p != state['ptr']: starts.append((state['frame'], melody.get(p, '?')))
                state['ptr'] = p
            state['frame'] += 1
            if why:
                print('stopped: %s' % pix.stop_text(why)); return False
        return True

    ok = frames(start)
    for s in steps:
        if not ok: break
        key, _, wait = s.partition(':')
        if key in ('a', 'b', 'c', 's'):
            if key == 's': hw['buttons'].shutter = True
            else: hw['buttons'].down = 1 << 'abc'.index(key)
            ok = frames(8); hw['buttons'].down = 0; hw['buttons'].shutter = False
            ok = ok and frames(int(wait or 40))
        else:
            ok = frames(int(key))
    if state['stopped']: print('wall-clock limit reached at frame %d' % state['frame'])
    return pix, hw, np.concatenate(chunks) if chunks else np.zeros(0, np.int16), starts


def save(name, samples, rate=pixhw.Speaker.RATE):
    with wave.open(name, 'wb') as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(rate)
        w.writeframes(samples.astype('<i2').tobytes())


def sounding(samples, rate=pixhw.Speaker.RATE):
    """Seconds of the recording in which something played (10 ms windows with any sample away from 0)."""
    w = rate // 100
    n = len(samples) // w
    return np.count_nonzero(np.abs(samples[:n * w].reshape(n, w)).max(axis=1) > 0) * w / rate


if __name__ == '__main__':
    if len(sys.argv) < 2:
        print(__doc__); sys.exit(1)
    pix, hw, samples, starts = run(sys.argv[2:], limit=1800)           # stops after 30 minutes of wall-clock time
    save(sys.argv[1], samples)
    print('%.2f s recorded, %.2f s of it sound' % (len(samples) / pixhw.Speaker.RATE, sounding(samples)))
    print('melodies started (frame:number):', ' '.join('%d:%s' % s for s in starts) or 'none')
