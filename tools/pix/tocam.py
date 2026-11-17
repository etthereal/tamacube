"""Runs a fresh toy through its set-up (language, clock, nickname, birthday) to the point where it starts the camera.
`go(extra_wait)` returns (pix, hw) after `extra_wait` more frames; `before_last(pix, hw)` is called just before the press
that ends the set-up, to switch on logging. The camera chip's set-up takes about 8 s of toy time after that press."""
from pixpc import Pix
import pixhw

STEPS = 'a:30 b:240 b:20 b:20 b:20 b:20 b:20 b:200 b:30 b:30 a:25 a:25 a:25 a:25 a:25 a:25 a:25 a:25 a:60 b:200 b:60'


def go(extra_wait=0, before_last=None):
    pix = Pix(); hw = pixhw.build(pix)

    def run(n):
        for f in range(n):
            if pixhw.frame(pix, hw): return False
        return True

    def press(k, wait):
        hw['buttons'].down = 1 << 'abc'.index(k); run(8); hw['buttons'].down = 0
        return run(wait)

    run(500)
    for s in STEPS.split():
        k, _, w = s.partition(':'); press(k, int(w))
    if before_last: before_last(pix, hw)
    press('b', 60)
    run(extra_wait)
    return pix, hw
