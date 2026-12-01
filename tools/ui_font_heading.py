#!/usr/bin/env python3
"""Makes the menus' heading atlas (uif_H in src/ui/ui_fonts.h of the three apps) from a bold font file.

The menus' titles are bold (the owner, 24 November: a clear step between the title and the rows). The small and body atlases stay
as they are; only uif_H is replaced, with the same code points, 4 bits a pixel, two pixels a byte, as ui.cpp reads them.

    python tools/ui_font_heading.py                      Segoe UI Bold, 33 px (what the menus use)
    python tools/ui_font_heading.py <font file> <px>

A code point the font does not have keeps its glyph from the atlas as it was. Needs Pillow.
"""
import os
import re
import sys

from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HEADERS = [os.path.join(ROOT, "firmware", app, "src", "ui", "ui_fonts.h") for app in ("tama", "smart", "pix")]
GLYPH = re.compile(r"\{(-?\d+),(-?\d+),(-?\d+),(-?\d+),(-?\d+),(-?\d+),(-?\d+)\}")
SECTION = re.compile(r"static const uint8_t uif_H_bits\[\] PROGMEM = \{(.*?)\};\s*static const UiGlyph uif_H_g\[\] PROGMEM = \{(.*?)\};\s*"
                     r"static const UiFont uif_H = \{uif_H_g, (\d+), uif_H_bits, (\d+), (\d+)\};", re.S)


def nibbles(mask, w, h):  # rows of (w + 1) / 2 bytes, the left pixel of a pair in the low half
    out = []
    for y in range(h):
        for x in range(0, w, 2):
            out.append(mask[y][x] | ((mask[y][x + 1] if x + 1 < w else 0) << 4))
    return out


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else r"C:\Windows\Fonts\segoeuib.ttf"
    px = int(sys.argv[2]) if len(sys.argv) > 2 else 33
    font = ImageFont.truetype(path, px)
    raw = open(HEADERS[0], encoding="utf-8", newline="").read()
    crlf = "\r\n" in raw  # the header keeps its line endings
    text = raw.replace("\r\n", "\n")
    found = SECTION.search(text)
    old_bits = [int(v) for v in found.group(1).split(",") if v.strip()]
    old = [tuple(map(int, m.groups())) for m in GLYPH.finditer(found.group(2))]
    line_height, ascent = found.group(4), found.group(5)

    pad, base = px, px * 2
    missing = font.getmask(chr(0xFFFE)).getbbox(), bytes(font.getmask(chr(0xFFFE)))
    bits, glyphs, kept = [], [], []
    for cp, off, w, h, xo, yo, adv in old:
        mask = font.getmask(chr(cp))
        if cp > 0x7F and (mask.getbbox(), bytes(mask)) == missing:  # not in this font: the glyph as it was
            glyphs.append((cp, len(bits), w, h, xo, yo, adv))
            bits += old_bits[off:off + ((w + 1) // 2) * h]
            kept.append(cp)
            continue
        image = Image.new("L", (px * 4, px * 4), 0)
        ImageDraw.Draw(image).text((pad, base), chr(cp), font=font, fill=255, anchor="ls")
        level = image.point(lambda v: (v * 15 + 127) // 255)
        box = level.getbbox()
        advance = int(round(font.getlength(chr(cp))))
        if not box:
            glyphs.append((cp, len(bits), advance, 0, 0, 0, advance))
            continue
        x0, y0, x1, y1 = box
        rows = [[level.getpixel((x, y)) for x in range(x0, x1)] for y in range(y0, y1)]
        glyphs.append((cp, len(bits), x1 - x0, y1 - y0, x0 - pad, y0 - base, advance))
        bits += nibbles(rows, x1 - x0, y1 - y0)

    lines = ["static const uint8_t uif_H_bits[] PROGMEM = {"]
    lines += [",".join(str(v) for v in bits[i:i + 32]) + "," for i in range(0, len(bits), 32)]
    lines[-1] = lines[-1].rstrip(",")
    lines += ["};", "static const UiGlyph uif_H_g[] PROGMEM = {"]
    lines += ["{%d,%d,%d,%d,%d,%d,%d}," % g for g in glyphs]
    lines += ["};", "static const UiFont uif_H = {uif_H_g, %d, uif_H_bits, %s, %s};" % (len(glyphs), line_height, ascent)]
    new = text[:found.start()] + "\n".join(lines) + text[found.end():]
    new = new.replace("// Three sizes: S (small, 25 px line), B (body, 33 px), H (heading, 44 px).",
                      "// Three sizes: S (small, 25 px line), B (body, 33 px), H (heading, 44 px; bold, made by tools/ui_font_heading.py).")
    if crlf:
        new = new.replace("\n", "\r\n")
    for header in HEADERS:
        with open(header, "w", encoding="utf-8", newline="") as f:
            f.write(new)
    print("uif_H: %s at %d px, %d glyphs (%d kept as they were: %s), %d bytes" % (os.path.basename(path), px, len(glyphs), len(kept), kept, len(bits)))


if __name__ == "__main__":
    main()
