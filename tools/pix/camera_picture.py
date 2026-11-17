"""Turns any picture into what the Pix board app's camera reads: a 320 x 240 frame exactly as the toy's camera chip sends it.

    python tools/pix/camera_picture.py photo.jpg                 writes photo.yuv next to it
    python tools/pix/camera_picture.py photo.jpg -o cat.yuv      ... or where you say
    python tools/pix/camera_picture.py photo.jpg --preview       also writes photo_preview.png: the frame turned back into a picture
    python tools/pix/camera_picture.py town.png --variations 24  writes town_01.yuv ... town_24.yuv: random parts of the picture
                                                                 (--zoom 0.3 0.7: each a part 30% to 70% as wide as the whole;
                                                                 --seed 5: other parts; --preview: one sheet, town_sheet.png,
                                                                 of what the toy's screen shows of each)

The file is raw Y Cb Y Cr (2 bytes a pixel, 153,600 bytes, no header), the format pix_set_camera() takes, so the board loads it without
a decoder. The picture is cropped to 4:3 around its middle and scaled to 320 x 240 (the toy shows the middle 128 x 128 of what its scaler
makes of it). Colours: full-range BT.601 with the integer arithmetic of the core's pix_camera_from_rgb565() (tools/pix/pc_core).

Copy the files to /pix_camera/ on the microSD card (by PC, or with tools/sdput.py while the Tamagotchi or Smart app runs); in the Pix
app the menu row "Camera picture" steps through them; after the last comes "random", which takes another file of the folder after
every use of the camera. Needs Pillow (pip install pillow).
"""
import argparse
import os
import sys

W, H = 320, 240


def c_half(v):
    return -((-v) // 2) if v < 0 else v // 2


def to_yuyv(img, box=None):
    """`box`: the part of the picture to take (left, top, right, bottom), else all of it; then cropped to 4:3 around its middle."""
    from PIL import Image
    rgb = img.convert("RGB")
    if box:
        rgb = rgb.crop(box)
    sw, sh = rgb.size
    if sw * 3 > sh * 4:  # wider than 4:3: crop the sides
        cw = sh * 4 // 3
        rgb = rgb.crop(((sw - cw) // 2, 0, (sw - cw) // 2 + cw, sh))
    else:
        ch = sw * 3 // 4
        rgb = rgb.crop((0, (sh - ch) // 2, sw, (sh - ch) // 2 + ch))
    px = rgb.resize((W, H), resample=getattr(Image, "Resampling", Image).LANCZOS).load()
    out = bytearray(W * H * 2)
    for y in range(H):
        for x in range(0, W, 2):
            ys, cb, cr = [], 0, 0
            for k in range(2):
                r, g, b = px[x + k, y]
                yy = (77 * r + 150 * g + 29 * b + 128) >> 8
                ys.append(yy)
                cb += 128 * 256 + 144 * (b - yy)
                cr += 128 * 256 + 183 * (r - yy)
            cb = (c_half(cb) + 128) >> 8  # as the core: C's / 2 (towards zero), then an arithmetic >> 8
            cr = (c_half(cr) + 128) >> 8
            o = (y * W + x) * 2
            out[o:o + 4] = bytes((ys[0], min(255, max(0, cb)), ys[1], min(255, max(0, cr))))
    return bytes(out)


def preview(yuyv, path):
    from PIL import Image
    img = Image.new("RGB", (W, H))
    px = img.load()
    for y in range(H):
        for x in range(0, W, 2):
            o = (y * W + x) * 2
            cb, cr = yuyv[o + 1] - 128, yuyv[o + 3] - 128
            for k in range(2):
                yy = yuyv[o + 2 * k]
                px[x + k, y] = tuple(min(255, max(0, int(round(v)))) for v in
                                     (yy + 1.402 * cr, yy - 0.344136 * cb - 0.714136 * cr, yy + 1.772 * cb))
    img.save(path)


def random_boxes(size, count, zoom, seed):
    """`count` 4:3 parts of a picture of `size`, each between zoom[0] and zoom[1] of the widest 4:3 part, anywhere in it."""
    import random
    rnd = random.Random(seed)
    sw, sh = size
    full_w = min(sw, sh * 4 // 3)
    boxes = []
    for _ in range(count):
        w = max(16, int(full_w * rnd.uniform(*zoom)))
        h = w * 3 // 4
        x, y = rnd.randint(0, sw - w), rnd.randint(0, sh - h)
        boxes.append((x, y, x + w, y + h))
    return boxes


def screen_part(yuyv):
    """What the toy's screen shows of a frame: its scaler makes 192 x 144 of it, the screen shows the middle 128 x 128."""
    from PIL import Image
    import tempfile
    p = os.path.join(tempfile.gettempdir(), "_camera_picture_preview.png")
    preview(yuyv, p)
    img = Image.open(p).convert("RGB").resize((192, 144), resample=Image.NEAREST).crop((32, 8, 160, 136))
    os.remove(p)
    return img


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("picture")
    ap.add_argument("-o", "--output")
    ap.add_argument("--preview", action="store_true")
    ap.add_argument("--variations", type=int, default=0, metavar="N", help="N random parts of the picture instead of the whole")
    ap.add_argument("--zoom", type=float, nargs=2, default=(0.3, 0.7), metavar=("MIN", "MAX"))
    ap.add_argument("--seed", type=int, default=1)
    args = ap.parse_args()
    try:
        from PIL import Image
    except ImportError:
        sys.exit("This needs Pillow: pip install pillow")
    if args.variations:
        src = Image.open(args.picture)
        stem = os.path.splitext(args.output or args.picture)[0]
        parts = []
        for i, box in enumerate(random_boxes(src.size, args.variations, args.zoom, args.seed)):
            data = to_yuyv(src, box)
            with open("%s_%02d.yuv" % (stem, i + 1), "wb") as f:
                f.write(data)
            if args.preview:
                parts.append(screen_part(data))
        print("%s_01.yuv ... %s_%02d.yuv: %d files of %d bytes" % (stem, os.path.basename(stem), args.variations, args.variations, W * H * 2))
        if parts:
            cols = min(8, len(parts))
            sheet = Image.new("RGB", (cols * 130, -(-len(parts) // cols) * 130))
            for i, p in enumerate(parts):
                sheet.paste(p, (i % cols * 130, i // cols * 130))
            sheet.save(stem + "_sheet.png")
            print("what the toy's screen shows of each:", stem + "_sheet.png")
        return
    data = to_yuyv(Image.open(args.picture))
    out = args.output or os.path.splitext(args.picture)[0] + ".yuv"
    with open(out, "wb") as f:
        f.write(data)
    print("%s: %d bytes (320 x 240, Y Cb Y Cr)" % (out, len(data)))
    if args.preview:
        p = os.path.splitext(out)[0] + "_preview.png"
        preview(data, p)
        print("preview:", p)


if __name__ == "__main__":
    main()
