"""Runs the Python machine (pixpc + pixhw + ppu) and the C machine (pixc) side by side through the same scripted presses
and compares the 128 x 128 picture, pixel for pixel, at every checkpoint. Also compared at each checkpoint (reported, not
counted as picture differences): the CPU's registers and cycle count, the power state, the clock and the clock chip.

Usage: python ccheck.py [--rom DUMP] [--path NAME] [--every N] [--tail FRAMES] [--limit SECONDS] [--save FOLDER] [step ...]
  --rom: another flash dump (default roms/pix_party.bin); the earlier Pix (roms/pix_v3.bin, README "A second ROM") has
  paths of its own under the same names (full, care), START 700.
  steps as in walk.py (a, b, c, s = the shutter, "a:90" waits 90 frames after the press, a number waits); without steps the
  full path below is run: set-up, camera, photo, favourites, egg, the first power-off, the clock chip's wake-up, hatching,
  the second power-off and the alarm's wake-up.
A checkpoint is every N frames (default 30) and the end of every step. Both machines get the same clock start (CLOCK) and
the same camera picture (pixhw.test_picture()). The reference's clock-chip arithmetic uses the PC's time zone
(time.localtime / mktime); here it is given UTC, as the C machine has no time zone.
The sound is compared every frame, sample for sample: the reference's hw['audio'].take() after each frame the toy was on
(and RATE // FPS zeros for a frame it stayed off, as sound_test.py records it) against the C machine's pix_audio().
"""
import sys, os, time, calendar, argparse, ctypes
import numpy as np
import pixhw, ppu
from pixpc import Pix
from pixc import PixC

CLOCK = 1794000000                  # 2026-11-08 21:20 UTC: any whole second from 2004 to 2038 (see README "The C machine")
START = 529                         # frames before the first press (the language menu on a fresh toy)
# The paths below were retimed for 75 frames a second (12 November; they were written at 60): each press waits until the
# screen it was made on at 60 appears, then as long again (in seconds) as it stood there at 60 (agent_load3/e_align.py).
# Reload frames (--reload) at 75, with what they catch: full 106,852,2364,13809,36122 (start-up melody, set-up, the camera
# view with frames coming in, the room after hatching, switched off; at 60: 100,1000,2400,12150,30000); care 13956,23630
# (the FEED menu, the camera's OUTSIDE / INSIDE; at 60: 13400,22000); photo 12110,12267,15578 (the panel read-back of the
# egg-screen picture, between two of its encodes, between two encodes of the first camera photo; at 60: 11014,11143,15192),
# and since 13 November 23439,42052 (in the album, 7 of the photo's 16 strips shown; in SOCIAL, the decoder 7 strips into
# the photo and the firmware 1: both blocks' state in mid-picture).
# cook (13 November): 46620,48230 (just after the second food photo, the pot coming; during the mixing).
# At 75 the full path switches off at 9424 and on at 11600 (at 60: 8669, 10410), as it did; then off at 15936 (14272).
FULL = ('a:37 b:19 b:24 b:24 b:24 b:24 b:23 b:249 b:36 b:36 a:33 a:31 a:31 a:31 a:31 a:31 a:31 a:31 a:75 b:41 b:77 b:817 '
        's:373 b:297 b:301 b:300 b:299 b:304 b:603 b:551 b:480 b:362 b:595 b:600 7500 37500 7500 7500')
# the second path (--path care): the full path's set-up and hatching, then in the room: FEED > FRIDGE > milk (the pet
# drinks it), STATUS, PARTY, BATHROOM > TOILET, with C to go back
CARE = ('a:37 b:19 b:24 b:24 b:24 b:24 b:23 b:249 b:36 b:36 a:33 a:31 a:31 a:31 a:31 a:31 a:31 a:31 a:75 b:41 b:77 b:817 '
        's:373 b:297 b:301 b:300 b:299 b:304 b:603 b:551 b:480 b:362 b:595 b:6693 a:53 a:57 b:129 b:130 b:15 b:329 c:130 '
        'c:131 c:118 a:53 b:204 c:128 c:115 a:55 a:56 a:56 b:205 b:430 c:116 c:19 a:53 a:56 a:58 a:57 b:130 b:272 c:29 '
        'c:3880 a:52 a:53 a:53 a:57 a:57 a:53 a:58 a:57 a:51 b:74 b:72 b:367 c:376 b:742 c:374 c:373 c:371 c:375 750')     # camera: in, out, in again
# the third path (--path photo): the full path's set-up and egg, the shutter on the dark egg screen before hatching (a
# picture of the screen, saved), hatching, then CAMERA > TAKE PHOTO > OUTSIDE, the shutter (photo saved, back to the
# camera view), out, TAKE PHOTO again, a second photo, out to the room. Each photo is JPEG-encoded three times (the
# firmware tries qualities 80, 90, 95 against its size limit).
# Then (13 November) the album and PHONE > SOCIAL, which use the JPEG decoder: CAMERA > ALBUM (the page with the
# "025~001" badge, B: photo 3/3 decoded, A: 2/3, A: 1/3 = the egg-screen picture, B: EDIT / UPLOAD / DELETE, C back to
# the photo, C four times to the room); left alone the toy switches itself off; while it is off both clocks move on 15
# hours (T54000: the baby has no PHONE or UPLOAD, a child has); B wakes it: the catch-up grows the pet into a sick child;
# MEDICINE (the tenth page while it is sick) twice cures it; A starts the birthday party it has waiting; PHONE (the eighth
# page) > SOCIAL: the pet on its phone, the badge page, B: photo 3/3, B: the photo framed, B: on white, then CAPTION
# THIS! (B opens the letters, B picks A), left alone it goes back to the room by itself.
PHOTO = ('a:37 b:19 b:24 b:24 b:24 b:24 b:23 b:249 b:36 b:36 a:33 a:31 a:31 a:31 a:31 a:31 a:31 a:31 a:75 b:41 b:77 b:817 '
         's:373 b:297 b:301 b:300 b:299 b:304 b:603 b:551 b:480 b:362 b:595 b:5073 s:2040 a:53 a:53 a:58 a:57 a:53 a:58 '
         'a:54 b:71 b:75 b:368 s:1616 c:646 c:375 a:58 a:56 b:75 b:374 s:1344 c:647 c:375 c:374 c:375 750 '
         + 'a:56 ' * 7 + 'b:200 a:56 b:200 b:200 a:150 a:150 b:150 c:150 c:150 c:150 c:150 c:150 3000 T54000 b:3600 '
         + ('a:56 ' * 10 + 'b:500 ') * 2 + '1000 a:1500 1500 1500 1500 '
         + 'a:56 ' * 8 + 'b:200 b:200 150 b:200 150 b:200 150 b:200 150 300 b:40 b:40 1500')
# the fourth path (--path cook, 13 November): the photo path, then FEED > COOK: TAKE 2 FOOD PHOTOS!, two photos of the test
# picture (each shown in the pot as a round 8-bit picture: a 256-colour palette bank, README "Cooking"), B drops each in and it
# becomes a blob, then the mixing: slides across the three buttons (A B C B A ..., each press 8 frames, 2 apart; the game
# counts 11 slides of A->B->C or C->B->A), the dish, EAT, the pet eats, the recipe page, the room.
MIX = ' '.join(['a:2', 'b:2', 'c:2', 'b:2'] * 6)
COOK = PHOTO + (' a:56 a:56 b:150 a:40 a:40 b:300 b:300 s:500 b:300 s:500 b:300 600 b:300 ' + MIX + ' 700 b:1500 1500')

# The earlier Pix (v3, firmware of March 2022; roms/pix_v3.bin, README "A second ROM"). It needs 700 frames to its
# language menu (four languages, the second English); the Party's set-up presses then go through the same screens: language,
# clock, nickname, birthday, the photo of yourself (camera view, shutter), favourites, the egg in space, the egg arriving.
V3_START = 700
V3_SETUP = ('a:37 b:19 b:24 b:24 b:24 b:24 b:23 b:249 b:36 b:36 a:33 a:31 a:31 a:31 a:31 a:31 a:31 a:31 a:75 b:41 b:77 b:817 '
            's:373 b:297 b:301 b:300 b:299 b:304 b:603 b:551 b:480 b:362 b:595')
# full: set-up, the egg in the room, the first power-off (9893 at 75) and the clock chip's wake-up, hatching (the baby
# about 13500), the second power-off, the alarm's wake-up and the third power-off: 67793 frames.
V3_FULL = V3_SETUP + ' b:600 7500 37500 7500 7500'
# care: set-up and hatching, then in the room as the Party's care path: FEED > FRIDGE > milk, STATUS (TAMA STATS), PLAY
# (v3's third menu, where the Party has PARTY), BATHROOM > TOILET; then CAMERA (seventh; v3 switches itself off after
# about 30 s left alone, so the wait before it is 1500 frames) > TAKE PHOTO > OUTSIDE, out with C, in again, back to the room.
V3_CARE = (V3_SETUP + ' b:7500 a:53 a:57 b:129 b:130 b:15 b:329 c:130 c:131 c:118 a:53 b:204 c:128 c:115 a:55 a:56 a:56 '
           'b:205 b:430 c:116 c:19 a:53 a:56 a:58 a:57 b:130 b:272 c:29 c:1500 a:52 a:53 a:53 a:57 a:57 a:53 a:58 b:74 b:72 '
           'b:367 c:376 b:742 c:374 c:373 c:371 c:375 750')
# photo (stage B, 13 November): set-up and hatching, then CAMERA > TAKE PHOTO > OUTSIDE, the shutter (the panel read back,
# SAVED!, the view again), out with C, then CAMERA > ALBUM: the photo, EDIT > FILTERS / STICKERS (the stickers' 6-bit
# images unpacked, 0x1D7A), out with C to the room. (The set-up's photo of yourself on every v3 path reads the panel back
# and the camera picture's colour.)
V3_A7 = ' a:50' * 7
V3_PHOTO = (V3_SETUP + ' b:7500' + V3_A7 + ' b:74 b:72 b:367 s:1600 c:646 c:375 c:375 c:375 750' + V3_A7 +
            ' b:200 a:60 b:300 b:300 b:300 b:300 a:300 b:400 b:400 a:300 b:400 a:300 b:400 c:300 c:300 c:300 c:300 c:300 750')
ROM_PATHS = {0x58dbbbd0: (START, {'full': FULL, 'care': CARE, 'photo': PHOTO, 'cook': COOK}),
             0x81450a54: (V3_START, {'full': V3_FULL, 'care': V3_CARE, 'photo': V3_PHOTO})}


class _UTC:                         # the reference's `time` module, without the time zone
    localtime = staticmethod(time.gmtime)
    time = staticmethod(time.time)
    mktime = staticmethod(lambda t: float(calendar.timegm(tuple(t)[:6])))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--every', type=int, default=30)
    ap.add_argument('--tail', type=int, default=0, help='extra frames after the steps')
    ap.add_argument('--limit', type=float, default=1200, help='wall-clock seconds before giving up')
    ap.add_argument('--save', default=None, help='folder for the pictures of the first differing checkpoints')
    ap.add_argument('--drop-cache-ram', action='store_true', help='the C machine does not keep RAM 0x30700000.. (pix_drop_cache_ram)')
    ap.add_argument('--reload', default='', help='frames (comma-separated) after which the C machine is saved, thrown away '
                    'and loaded again into a fresh copy of the DLL (fresh statics, fresh flash buffer)')
    ap.add_argument('--no-idle-skips', action='store_true', help='neither machine skips the firmware\'s waiting loops (pix_idle_skips(0))')
    ap.add_argument('--path', default='full', choices=('full', 'care', 'photo', 'cook'), help='the scripted path when no steps are given')
    ap.add_argument('--rom', default=None, help='the flash dump (default roms/pix_party.bin)')
    ap.add_argument('steps', nargs='*')
    a = ap.parse_args()
    import zlib, pixpc
    rom = bytes(open(a.rom or pixpc.ROM_DEFAULT, 'rb').read())
    start, paths = ROM_PATHS.get(zlib.crc32(rom[0x1000:0x21000]), (START, {}))
    if not a.steps and a.path not in paths: ap.error('no path %s for this ROM' % a.path)
    steps = a.steps or paths[a.path].split()

    pixhw.time = _UTC
    c = PixC(rom=rom, seconds=CLOCK)
    # the C machine's guarded idle points (pix_idle_points): the reference gets the same ones, through an arm_core.c DLL that
    # has arm_idle_add (pc_core/pix_ref_win.dll unless $PIX_DLL names another)
    points = []
    if hasattr(c.dll, 'pix_idle_points'):
        if a.no_idle_skips: c.dll.pix_idle_skips(0)
        buf = (ctypes.c_uint32 * 8)(); n = c.dll.pix_idle_points(buf, 8); points = list(buf[:n])
    pixpc.IDLE_EXTRA = points
    if points and not os.environ.get('PIX_DLL'):
        os.environ['PIX_DLL'] = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'pc_core', 'pix_ref_win.dll')
    print('guarded idle points:', ' '.join('%x' % p for p in points) or 'none')
    pix = Pix(rom=rom); hw = pixhw.build(pix, pixhw.ToyClock(float(CLOCK)))
    cam = hw['capture'].data
    c.camera(cam)
    if a.drop_cache_ram: c.dll.pix_drop_cache_ram(1)

    t0 = time.time()
    st = dict(frame=0, checks=0, same=0, bad=[], cpu_bad=[], saved=0, stopped=None, power=[],
              samples=0, sounding=0, sdiff=0, smax=0, slen=[], sfirst=None, bad565=[])
    per = pixhw.Speaker.RATE // pixhw.FPS

    def sound(was_on):
        ref = hw['audio'].take() if was_on or hw['power'].on else np.zeros(per, np.int16)
        mine = np.frombuffer(c.audio(), np.int16)
        if len(ref) != len(mine): st['slen'].append((st['frame'], len(ref), len(mine)))
        k = min(len(ref), len(mine))
        d = np.abs(ref[:k].astype(np.int32) - mine[:k])
        st['samples'] += k; st['sounding'] += int(np.count_nonzero(ref[:k]))
        if d.any():
            st['sdiff'] += int(np.count_nonzero(d)); st['smax'] = max(st['smax'], int(d.max()))
            if st['sfirst'] is None: st['sfirst'] = (st['frame'], int(np.nonzero(d)[0][0]))

    def checkpoint(label):
        st['checks'] += 1
        ref = ppu.render(pix, hw).tobytes()
        # the board's picture (pix_picture565) against the reference's, cut to RGB565 the same way
        r8 = np.frombuffer(ref, np.uint8).reshape(-1, 3).astype(np.uint16)
        want = (r8[:, 0] >> 3) << 11 | (r8[:, 1] >> 2) << 5 | r8[:, 2] >> 3
        # the picture a host holds that makes a new one only when pix_picture_same() says 0 (run())
        if held[0] is not None and not np.array_equal(want, np.frombuffer(held[0], np.uint16)): st['bad_skip'].append(st['frame'])
        mine = c.picture()
        n = sum(1 for i in range(0, len(ref), 3) if ref[i:i + 3] != mine[i:i + 3]) if ref != mine else 0
        p565 = c.picture565()
        if not np.array_equal(want, np.frombuffer(p565, np.uint16)): st['bad565'].append(st['frame'])
        if held[0] is not None: held[0] = p565
        if n == 0: st['same'] += 1
        else:
            st['bad'].append((st['frame'], label, n))
            if a.save and st['saved'] < 6:
                from PIL import Image
                Image.frombytes('RGB', (128, 128), ref).save('%s/ref_%06d.png' % (a.save, st['frame']))
                Image.frombytes('RGB', (128, 128), mine).save('%s/c_%06d.png' % (a.save, st['frame']))
                st['saved'] += 1
        # the machines' state: not part of the picture count, but the first place they part is what explains a difference
        diffs = []
        if hw['power'].on != c.on: diffs.append('power py=%d c=%d' % (hw['power'].on, c.on))
        if hw['power'].on and c.on:
            pr, cr = pix.regs(), c.regs()
            if pr != cr: diffs.append('registers (pc py=%08x c=%08x)' % (pr[15], cr[15]))
            if pix.dll.arm_cycles() != c.dll.arm_cycles(): diffs.append('cycles py=%d c=%d' % (pix.dll.arm_cycles(), c.dll.arm_cycles()))
            jd = hw['jpegdec']
            if (jd.decoded, jd.strips) != (c.dll.pix_stat(22), c.dll.pix_stat(23)):
                diffs.append('JPEG decoder py=%d/%d c=%d/%d' % (jd.decoded, jd.strips, c.dll.pix_stat(22), c.dll.pix_stat(23)))
        if hw['clock'].t * (1 << 22) != c.dll.pix_clock(): diffs.append('clock py=%r c=%r' % (hw['clock'].t, c.clock()))
        regs, off = c.rtc()
        if bytes(hw['rtc'].regs) != regs or hw['rtc'].offset * (1 << 22) != off:
            diffs.append('clock chip py=%s/%r c=%s/%r' % (bytes(hw['rtc'].regs).hex(), hw['rtc'].offset, regs.hex(), off / (1 << 22)))
        if diffs: st['cpu_bad'].append((st['frame'], label, '; '.join(diffs)))

    held = [None]                                    # see checkpoint()
    same_test = hasattr(c.dll, 'pix_picture_same')
    st.update(skips=0, renders=0, bad_skip=[])
    reloads = {int(x) for x in a.reload.split(',') if x}
    st['reloads'] = []

    def reload(label):
        import os, shutil, tempfile, pixc
        data = c.save_state()
        size = c.dll.pix_state_size()
        info = (st['frame'], label, len(data), size, c.on, c.stats()['camera_frames'], c.dll.pix_stat(pixc.STATS.index('ram_pages')))
        copy = os.path.join(tempfile.gettempdir(), 'pixc_reload_%d_%d.dll' % (os.getpid(), st['frame']))
        shutil.copyfile(c.dll._name, copy)          # the DLL in use (pixc_win.dll, or $PIXC_DLL)
        fresh = PixC(rom=bytes(c.rom), seconds=0, dll=pixc.load_dll(copy))
        fresh.camera(cam)
        if a.drop_cache_ram: fresh.dll.pix_drop_cache_ram(1)
        if a.no_idle_skips and hasattr(fresh.dll, 'pix_idle_skips'): fresh.dll.pix_idle_skips(0)
        r = fresh.load_state(data)
        if r: raise RuntimeError('pix_state_load gave %d at frame %d' % (r, st['frame']))
        c.__dict__.update(fresh.__dict__)               # from now on `c` is the loaded machine
        st['reloads'].append(info)

    def run(n, label):
        for _ in range(n):
            if time.time() - t0 > a.limit:
                st['stopped'] = 'wall-clock limit at frame %d' % st['frame']; return False
            was = hw['power'].on
            wp = pixhw.frame(pix, hw); wc = c.frame()
            st['frame'] += 1
            if hw['power'].on != was: st['power'].append('%s at %d' % ('on' if hw['power'].on else 'off', st['frame']))
            sound(was)
            if wp or wc:
                st['stopped'] = 'core stopped at frame %d: python %d, C %d' % (st['frame'], wp, wc); return False
            if same_test:
                if c.dll.pix_picture_same(): st['skips'] += 1
                else: held[0] = c.picture565(); st['renders'] += 1
            if st['frame'] % a.every == 0: checkpoint(label)
            if st['frame'] in reloads: reload(label)
        return True

    ok = run(start, 'start')
    for s in steps:
        if not ok: break
        k, _, w = s.partition(':')
        if k.startswith('T'):                   # both clocks move on k[1:] seconds (only while the toy is off)
            if hw['power'].on or c.on: st['stopped'] = 'clock jump %s while the toy is on (frame %d)' % (k, st['frame']); break
            hw['clock'].t += int(k[1:]); c.dll.pix_set_clock(c.dll.pix_clock() + (int(k[1:]) << 22))
            checkpoint(s); continue
        if k in ('a', 'b', 'c', 's'):
            down, shut = (0, True) if k == 's' else (1 << 'abc'.index(k), False)
            hw['buttons'].down, hw['buttons'].shutter = down, shut; c.buttons(down, shut)
            ok = run(8, s)
            hw['buttons'].down, hw['buttons'].shutter = 0, False; c.buttons(0, False)
            ok = ok and run(int(w or 40), s)
        else:
            ok = run(int(k), s)
        if ok: checkpoint(s)
    if ok and a.tail: ok = run(a.tail, 'tail'); checkpoint('tail')

    print('%d frames in %.0f s; %d checkpoints, %d identical pictures' % (st['frame'], time.time() - t0, st['checks'], st['same']))
    print('RGB565 pictures (pix_picture565): %d of %d differ%s' % (len(st['bad565']), st['checks'], ', first at frame %d' % st['bad565'][0] if st['bad565'] else ''))
    if same_test:
        print('picture skips (pix_picture_same): %d frames kept the picture, %d made a new one; the kept picture wrong at %d of %d checkpoints%s' % (
            st['skips'], st['renders'], len(st['bad_skip']), st['checks'], ', first at frame %d' % st['bad_skip'][0] if st['bad_skip'] else ''))
    if st['stopped']: print('stopped early:', st['stopped'])
    print('the toy switched itself (frame numbers):', ', '.join(st['power']) or 'never')
    if st['bad']:
        print('pictures differ at %d checkpoints; first: frame %d (step %s, %d pixels)' % ((len(st['bad']),) + st['bad'][0]))
        last_bad = st['bad'][-1][0]
        print('last differing checkpoint: frame %d' % last_bad)
    if st['cpu_bad']:
        print('machine state differs at %d checkpoints; first: frame %d (step %s): %s' % ((len(st['cpu_bad']),) + st['cpu_bad'][0]))
    else:
        print('machine state (registers, cycles, power, clock, clock chip) the same at every checkpoint')
    s = c.stats()
    print('C machine: power-offs %d (python %d), flash erases %d (python %d), RAM pages now %d, at most %d' % (
        s['power_offs'], hw['power'].offs, s['erases'], len(hw['flashctl'].erases), s['ram_pages'], s['ram_pages_peak']))
    same_flash = bytes(c.rom) == bytes(pix.rom)
    print('flash contents', 'the same' if same_flash else 'DIFFER')
    print('sound: %d samples compared (%.1f s), %d of them not 0; %d differ%s; %d frames with a different number of samples%s' % (
        st['samples'], st['samples'] / pixhw.Speaker.RATE, st['sounding'], st['sdiff'],
        ' (at most by %d, first in frame %d at sample %d)' % ((st['smax'],) + st['sfirst']) if st['sdiff'] else '',
        len(st['slen']), ' (first: frame %d, %d against %d)' % st['slen'][0] if st['slen'] else ''))
    print('C machine: %d notes, %d samples with a change of note inside, %d samples dropped' % (s['notes'], s['audio_split'], s['audio_dropped']))
    print('JPEG encodes since the last power-up: C %d, python %d' % (s.get('photos', 0), hw['jpegenc'].encoded))
    print('JPEG decodes since the last power-up: C %d (%d strips), python %d (%d strips)' % (
        c.dll.pix_stat(22), c.dll.pix_stat(23), hw['jpegdec'].decoded, hw['jpegdec'].strips))
    for f, label, n, size, on, cam_frames, pages in st['reloads']:
        print('saved and loaded at frame %d (step %s): %d bytes (pix_state_size said %d), toy %s, %d RAM pages%s' % (
            f, label, n, size, 'on' if on else 'off', pages, ', camera frames so far %d' % cam_frames if cam_frames else ''))
    ok_sound = not st['sdiff'] and not st['slen']
    return 0 if not st['bad'] and not st['cpu_bad'] and not st['stopped'] and same_flash and ok_sound else 1


if __name__ == '__main__':
    sys.exit(main())
