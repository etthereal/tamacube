"""Play the Tamagotchi Pix in a window (PC core). Sound needs the sounddevice package; without it the window is silent.
Keys: A, S, D (or 1, 2, 3) = the three touch buttons, left to right.  Space = the shutter button.  Esc = quit.
The camera sees the picture file given as the second argument (any size; a test pattern without one).
The toy's flash, with whatever it saved, is kept in pix_state/pix_live.bin (written when the toy saves, and on quit),
and its clock chip in pix_state/pix_clock.json. Delete the pix_state folder to start a fresh toy.
Like the real toy it switches itself off about 25 s after the last press (black window) and wakes on a button, or by
itself when its clock chip says so.
Usage: python play_pix.py [rom.bin] [camera_picture]"""
import sys, os, time, json
import tkinter as tk
from PIL import Image, ImageTk
from pixpc import Pix, ROM_DEFAULT
import pixhw, ppu

HERE = os.path.dirname(os.path.abspath(__file__))
LIVE = os.path.join(HERE, 'pix_state', 'pix_live.bin')
SCALE = 4
rom = sys.argv[1] if len(sys.argv) > 1 else ROM_DEFAULT
pix = Pix(LIVE if os.path.exists(LIVE) else rom)
hw = pixhw.build(pix)
if len(sys.argv) > 2: hw['capture'].set_picture(sys.argv[2])
root = tk.Tk(); root.title('Tamagotchi Pix')
canvas = tk.Canvas(root, width=ppu.W * SCALE, height=ppu.H * SCALE, bg='black', highlightthickness=0); canvas.pack()
status = tk.Label(root, text='starting...', anchor='w'); status.pack(fill='x')
item = canvas.create_image(0, 0, anchor='nw')
photo = [None]
KEYS = {'a': 0, 's': 1, 'd': 2, '1': 0, '2': 1, '3': 2}

CLOCK = os.path.join(HERE, 'pix_state', 'pix_clock.json')     # the clock chip: the time the toy was set to, its alarm
if os.path.exists(CLOCK):
    try:
        c = json.load(open(CLOCK))
        hw['rtc'].offset = float(c['offset']); hw['rtc'].regs[:] = bytes.fromhex(c['regs'])
        hw['rtc'].timer_from = hw['clock'].t
    except (ValueError, KeyError, OSError):
        pass

saved = [0, 0, 0.0]         # flash writes and erases at the last save, and when the toy last wrote
def changes(): return pix.dll.arm_flash_writes(), len(hw['flashctl'].erases)
def save():
    os.makedirs(os.path.dirname(LIVE), exist_ok=True)
    with open(LIVE + '.tmp', 'wb') as f: f.write(bytes(pix.rom))
    os.replace(LIVE + '.tmp', LIVE)
    json.dump({'offset': hw['rtc'].offset, 'regs': bytes(hw['rtc'].regs).hex()}, open(CLOCK, 'w'))
    saved[0], saved[1] = changes()

def key(e, down):
    k = e.keysym.lower()
    if k == 'escape': quit()
    elif k == 'space': hw['buttons'].shutter = down
    elif k in KEYS:
        b = 1 << KEYS[k]
        hw['buttons'].down = hw['buttons'].down | b if down else hw['buttons'].down & ~b
def quit():
    if changes() != (saved[0], saved[1]) or os.path.exists(LIVE): save()
    root.destroy()
root.bind('<KeyPress>', lambda e: key(e, True)); root.bind('<KeyRelease>', lambda e: key(e, False))
root.protocol('WM_DELETE_WINDOW', quit)

# ---- sound: the toy's beeper as 48 kHz mono, through a ring that the sound card pulls from (needs: pip install sounddevice)
try:
    import numpy as np
    import sounddevice as sd
    RATE = pixhw.Speaker.RATE
    RING = np.zeros(RATE * 2, dtype=np.int16); wr = [0]; rd = [0]
    def audio_out(out, n, t, st):
        if (wr[0] - rd[0]) % len(RING) < n:          # nothing new: silence
            out[:] = 0; return
        out[:, 0] = RING[(rd[0] + np.arange(n)) % len(RING)]; rd[0] = (rd[0] + n) % len(RING)
    def audio_in(s):
        if len(s):
            RING[(wr[0] + np.arange(len(s))) % len(RING)] = s; wr[0] = (wr[0] + len(s)) % len(RING)
    stream = sd.OutputStream(samplerate=RATE, channels=1, dtype='int16', callback=audio_out, blocksize=1024, latency=0.12); stream.start()
except Exception as ex:
    print('no sound:', ex); audio_in = None

t0 = time.time(); frames = [0]; last = [changes()]
def tick():
    behind = int((time.time() - t0) * pixhw.FPS) - frames[0]
    for _ in range(max(1, min(behind, 4))):          # catch up a little, never race
        why = pixhw.frame(pix, hw); frames[0] += 1
        if why:
            status.config(text='stopped: ' + pix.stop_text(why)); return
        if audio_in and hw['power'].on: audio_in(hw['audio'].take())
    now = changes()
    if now != last[0]: last[0] = now; saved[2] = time.time()
    elif now != (saved[0], saved[1]) and time.time() - saved[2] > 2: save()      # the toy's writes have been quiet for 2 s
    photo[0] = ImageTk.PhotoImage(ppu.render(pix, hw).resize((ppu.W * SCALE, ppu.H * SCALE), Image.NEAREST))
    canvas.itemconfig(item, image=photo[0])
    if not hw['power'].on:
        status.config(text='the toy has switched itself off: press a button to wake it')
    else:
        status.config(text='%.0f s   buttons: A S D, shutter: Space%s' % (frames[0] / pixhw.FPS, '   saving...' if now != (saved[0], saved[1]) else ''))
    root.after(1, tick)
root.after(1, tick)
root.mainloop()
