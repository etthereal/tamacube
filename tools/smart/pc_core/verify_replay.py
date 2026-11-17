"""verify_replay.py <dir> <minutes> <seed>: the replay self test only: every translated call is checked against the interpreter."""
import ctypes, os, random, sys, time
gen, minutes, seed = sys.argv[1], float(sys.argv[2]), int(sys.argv[3])
HERE = os.path.dirname(os.path.abspath(__file__))
ROM = os.fsencode(os.path.normpath(os.path.join(HERE, "..", "..", "..", "roms", "smart.bin")))  # the project's roms/ folder
d = ctypes.CDLL(os.path.join(HERE, gen, "smart_win_trv.dll"))
d.sm_init.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_double]
d.sm_run.argtypes = [ctypes.c_uint64]
d.sm_input.argtypes = [ctypes.c_uint]
d.sm_shake.argtypes = [ctypes.c_int]
d.sm_tr_info.argtypes = [ctypes.POINTER(ctypes.c_uint64)]
d.sm_init(ROM, None, 48e6)
r = random.Random(seed)
now = 0.0


def step(sec):
    global now
    end = now + sec
    while now < end:
        now = min(end, now + 0.015)
        d.sm_run(int(now * 48e6))


def tap(mask, hold=0.8, wait=0.6):
    d.sm_input(mask)
    step(hold)
    d.sm_input(0)
    step(wait)


t0 = time.time()
step(26)
for _ in range(12):
    tap(8)
tap(16, 1.0, 1.5)
tap(8, 0.8, 2.0)
step(70)
tap(16, 0.6, 1.0)
while now < 26 + minutes * 60:
    x = r.random()
    if x < 0.45:
        tap(r.choice([1, 2, 4, 8]), 0.8, r.uniform(0.3, 2.0))
    elif x < 0.75:
        tap(16, 0.9, r.uniform(0.3, 2.0))
    elif x < 0.82:
        d.sm_shake(1)
        step(1.5)
        d.sm_shake(0)
    else:
        step(r.uniform(1, 6))
info = (ctypes.c_uint64 * 5)()
entries = d.sm_tr_info(info)
print("replay self test: entries %d, calls %d, verified %d, MISMATCHES %d, skipped %d (%.0f s)" % (entries, info[0], info[1], info[2], info[3], time.time() - t0))
