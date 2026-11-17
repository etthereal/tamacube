"""Runs the Pix for a number of frames and saves pictures of its frame buffer.
Usage: python shots.py out_folder frames [every]"""
import sys, struct, collections, os
from PIL import Image
from pixpc import Pix, backtrace
import pixhw, ppu

def picture(pix, hw):
    return ppu.render(pix, hw)

if __name__ == '__main__':
    out, frames = sys.argv[1], int(sys.argv[2]); every = int(sys.argv[3]) if len(sys.argv) > 3 else 60
    pix = Pix(); hw = pixhw.build(pix)
    for f in range(frames):
        why = pixhw.frame(pix, hw)
        if why: print('frame', f, 'stopped:', pix.stop_text(why)); print(pix.where()); break
        if f % every == every - 1:
            picture(pix, hw).resize((256, 256), Image.NEAREST).save(os.path.join(out, 'f%05d.png' % f))
            print(f, 'pc=%08x' % pix.pc, 'hz', pixhw.cpu_hz(pix), 'fade=%x' % hw['display'].regs.get(0x74, 0), 'bt', ' '.join('%x' % a for a in backtrace(pix)[:8]))
    pix.io_trace = []; pix.note_all = True
    pix.run(300000)
    c = collections.Counter((k, a) for k, a, s, v, pc in pix.io_trace)
    print('io in 300k:', ', '.join('%s %08x x%d' % (k, a, n) for (k, a), n in c.most_common(12)))
    print('adc channels used:', hw['adc'].used)
    print('unmodelled:', ' '.join('%08x%s=%x' % (k[0], k[1], v[2]) for k, v in sorted(pix.io_seen.items()) if (k[0] >> 12) not in pix.pages and not 0x40018000 <= k[0] < 0x4001d000))
