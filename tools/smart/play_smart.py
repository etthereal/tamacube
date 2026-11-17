"""Play the Tamagotchi Smart in a window (Windows app), with sound.
Runs the u'nSP emulator core (core/smart_win.dll, built from core/smart_lib.c) on the real firmware dump.
Touch: click the four quarters of the screen (top-left / top-right / bottom-left / bottom-right) - hold the click a moment, like a real tap.
Keys:  Space / Enter = the middle button      1 2 3 4 = the four touch zones (TL TR BL BR)      M = mute      hold S = shake      Esc = quit
The save lives in smart_state/smart_live.bin (a copy of the flash image; written every 30 s and on quit).
With a TamaSma Card image as the second argument the card is in the slot: in the game, Connect > TamaSma Card > Download installs it.
(The game's write to the card stays in memory; the file is not changed.)
Usage: python play_smart.py [rom.bin] [card.bin]"""
import sys, os, time, ctypes
import tkinter as tk
import numpy as np
from PIL import Image, ImageTk
HERE = os.path.dirname(os.path.abspath(__file__))
ROM = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, 'rom', 'TamaSmart_English_1.4.bin')
LIVE = os.path.join(HERE, 'smart_state', 'smart_live.bin')
HZ = 48e6
dll = ctypes.CDLL(os.path.join(HERE, 'core', 'smart_win.dll'))
dll.sm_init.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_double]; dll.sm_init.restype = ctypes.c_int
dll.sm_run.argtypes = [ctypes.c_uint64]; dll.sm_input.argtypes = [ctypes.c_uint]
dll.sm_shake.argtypes = [ctypes.c_int]; dll.sm_picture.restype = ctypes.c_void_p; dll.sm_cycles.restype = ctypes.c_uint64
dll.sm_audio_pop.argtypes = [ctypes.c_void_p, ctypes.c_int]; dll.sm_audio_pop.restype = ctypes.c_int
dll.sm_save.argtypes = [ctypes.c_char_p]; dll.sm_save.restype = ctypes.c_int
os.makedirs(os.path.dirname(LIVE), exist_ok=True)
if dll.sm_init(ROM.encode(), LIVE.encode() if os.path.exists(LIVE) else None, HZ) != 0:
    print('cannot open', ROM); sys.exit(1)
if len(sys.argv) > 2:                       # a TamaSma Card in the slot: the core asks for it 4 KB at a time
    card = open(sys.argv[2], 'rb').read(); card_buf = (ctypes.c_uint8 * len(card)).from_buffer_copy(card)
    CARD_PAGE = ctypes.CFUNCTYPE(ctypes.c_void_p, ctypes.c_uint32)
    card_page = CARD_PAGE(lambda n: ctypes.addressof(card_buf) + n * 4096 if (n + 1) * 4096 <= len(card) else None)
    dll.sm_card_insert.argtypes = [CARD_PAGE, ctypes.c_uint32]; dll.sm_card_insert(card_page, len(card))
SCALE = 4; MINHOLD = 0.3       # a tap is held at least this long (the game takes more than 220 ms in a zone as a tap)
root = tk.Tk(); root.title('Tamagotchi Smart')
canvas = tk.Canvas(root, width=128 * SCALE, height=128 * SCALE, bg='black', highlightthickness=0); canvas.pack()
status = tk.Label(root, text='booting...', anchor='w'); status.pack(fill='x')
photo = [None]; item = canvas.create_image(0, 0, anchor='nw')
down = {}                                   # channel bit -> release time (held until then at least)
held = set()
mute = [False]
# touch channels: 0 = bottom-right, 1 = top-right, 2 = top-left, 3 = bottom-left; button = bit 4
def zone(x, y):
    right = x >= 64 * SCALE; bottom = y >= 64 * SCALE
    return {(True, True): 0, (True, False): 1, (False, False): 2, (False, True): 3}[(right, bottom)]
def press(bit):
    held.add(bit); down[bit] = time.time() + MINHOLD
def release(bit):
    held.discard(bit)
def on_down(e): press(zone(e.x, e.y)); canvas._cur = zone(e.x, e.y)
def on_up(e):
    b = getattr(canvas, '_cur', None)
    if b is not None: release(b)
canvas.bind('<ButtonPress-1>', on_down); canvas.bind('<ButtonRelease-1>', on_up)
KEYS = {'space': 4, 'return': 4, 'kp_enter': 4, '1': 2, '2': 1, '3': 3, '4': 0, 'kp_1': 2, 'kp_2': 1, 'kp_3': 3, 'kp_4': 0,
        'kp_end': 2, 'kp_down': 1, 'kp_next': 3, 'kp_left': 0}   # (numpad keys, with and without NumLock)
def kd(e):
    k = e.keysym.lower()
    if k in KEYS:
        if os.environ.get('SMARTDEBUG'): print('key', k, '->', KEYS[k], flush=True)
        press(KEYS[k])
    elif k == 'm': mute[0] = not mute[0]
    elif k == 's': dll.sm_shake(1)                      # hold S = shake the device (the Smart has a motion sensor)
    elif k == 'escape': quit_()
def ku(e):
    k = e.keysym.lower()
    if k in KEYS: release(KEYS[k])
    elif k == 's': dll.sm_shake(0)
root.bind('<KeyPress>', kd); root.bind('<KeyRelease>', ku)
root.after(300, lambda: (root.focus_force(), canvas.focus_set()))     # keys go to this window even when it was started from elsewhere
canvas.bind('<Button-1>', lambda e: canvas.focus_set(), add='+')
# ---- sound: 44.1 kHz mono ring pulled by the sound card
try:
    import sounddevice as sd
    RING = np.zeros(44100 * 4, dtype=np.int16); wr = [0]; rd = [0]
    def cb(out, frames, t, st):
        n = (wr[0] - rd[0]) % len(RING)
        if n < frames:                       # underrun: play silence, keep what we have
            out[:] = 0; return
        idx = (rd[0] + np.arange(frames)) % len(RING)
        out[:, 0] = RING[idx] if not mute[0] else 0; rd[0] = (rd[0] + frames) % len(RING)
    stream = sd.OutputStream(samplerate=44100, channels=1, dtype='int16', callback=cb, blocksize=1024, latency=0.12); stream.start()
except Exception as ex:
    print('no sound:', ex); stream = None
buf = (ctypes.c_int16 * 8192)()
t0 = time.time(); emu_start = 0; last_save = time.time(); frames = [0]; fps_t = [time.time()]
def tick():
    now = time.time()
    mask = 0
    for b in list(down):
        if b in held or now < down[b]: mask |= 1 << b
        else: del down[b]
    dll.sm_input(mask)
    if os.environ.get('SMARTDEBUG') and mask != getattr(tick, 'lm', 0): print('mask', mask, flush=True); tick.lm = mask
    target = int((now - t0) * HZ)
    cur = dll.sm_cycles()
    if target - cur > HZ * 0.25: target = cur + int(HZ * 0.25)         # fell behind: do not run away
    if cur < target: dll.sm_run(min(target, cur + int(HZ * 0.05)))
    if stream:
        while True:
            n = dll.sm_audio_pop(buf, 8192)
            if not n: break
            a = np.frombuffer(buf, dtype=np.int16, count=n)
            idx = (wr[0] + np.arange(n)) % len(RING); RING[idx] = a; wr[0] = (wr[0] + n) % len(RING)
            if n < 8192: break
    p = dll.sm_picture()
    a = np.ctypeslib.as_array((ctypes.c_uint8 * (128 * 128 * 3)).from_address(p)).reshape(128, 128, 3)
    if os.environ.get('SMARTSHOT') and frames[0] % 30 == 0: Image.fromarray(a).resize((256, 256), Image.NEAREST).save(os.environ['SMARTSHOT'])
    photo[0] = ImageTk.PhotoImage(Image.fromarray(a).resize((128 * SCALE, 128 * SCALE), Image.NEAREST)); canvas.itemconfig(item, image=photo[0])
    frames[0] += 1
    if now - fps_t[0] > 2:
        lag = (now - t0) - dll.sm_cycles() / HZ
        status.config(text='running  (emulation %.1fx real time needed, lag %.2fs)  M=mute' % (1.0, lag)); fps_t[0] = now
    global last_save
    if now - last_save > 30: dll.sm_save(LIVE.encode()); last_save = now
    root.after(15, tick)
def quit_():
    dll.sm_save(LIVE.encode()); root.destroy()
root.protocol('WM_DELETE_WINDOW', quit_)
root.after(15, tick); root.mainloop()
