"""Runs the Pix through a list of button presses and saves one sheet of pictures, one per step.
Usage: python walk.py out.png step [step ...]     a step is a, b or c (press), s (the shutter), or a number (frames to wait); "a:90" waits 90 frames after the press
The run starts 500 frames in (the language menu on a fresh toy)."""
import sys
from PIL import Image
from pixpc import Pix, backtrace
import pixhw, ppu

def walk(steps, start=500, on_stop=None):
    pix = Pix(); hw = pixhw.build(pix)
    shots = []
    def run(n):
        for f in range(n):
            why = pixhw.frame(pix, hw)
            if why:
                print('stopped: %s' % pix.stop_text(why)); print(pix.where()); print('backtrace:', ' '.join('%x' % a for a in backtrace(pix)))
                return False
        return True
    ok = run(start)
    for s in steps:
        if not ok: break
        key, _, wait = s.partition(':')
        if key in ('a', 'b', 'c', 's'):
            if key == 's': hw['buttons'].shutter = True
            else: hw['buttons'].down = 1 << 'abc'.index(key)
            ok = run(8); hw['buttons'].down = 0; hw['buttons'].shutter = False
            ok = ok and run(int(wait or 40))
        else:
            ok = run(int(key))
        shots.append(ppu.render(pix, hw))
    return pix, hw, shots

if __name__ == '__main__':
    pix, hw, shots = walk(sys.argv[2:])
    cols = min(len(shots), 8) or 1
    sheet = Image.new('RGB', (cols * 130, ((len(shots) + cols - 1) // cols) * 130), (30, 30, 30))
    for i, img in enumerate(shots): sheet.paste(img, ((i % cols) * 130, (i // cols) * 130))
    sheet.resize((sheet.width * 2, sheet.height * 2), Image.NEAREST).save(sys.argv[1])
    print('pc=%08x' % pix.pc, 'unmodelled:', ' '.join('%08x%s' % k for k in sorted(pix.io_seen) if (k[0] >> 12) not in pix.pages and not 0x40018000 <= k[0] < 0x4001d000))
