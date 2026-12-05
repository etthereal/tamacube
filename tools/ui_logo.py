"""Makes firmware/libraries/TamaBoard/src/board_logo.cpp from docs/logo.png: the logo on black, 336 pixels wide (the menus' text
width), as RGB565 for the loading screen. Width and height are even: the panel writes 2 x 2 pixels at a time.
Usage: python tools/ui_logo.py"""
import os

from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WIDTH = 336

logo = Image.open(os.path.join(ROOT, "docs", "logo.png")).convert("RGBA")
height = round(WIDTH * logo.height / logo.width)
height += height % 2
scaled = logo.resize((WIDTH, round(WIDTH * logo.height / logo.width)), Image.LANCZOS)
onBlack = Image.new("RGBA", (WIDTH, height), (0, 0, 0, 255))
onBlack.alpha_composite(scaled)
words = [((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3) for r, g, b in onBlack.convert("RGB").getdata()]

lines = ["// The Tamacube logo on black for the loading screen (board_loading.h), RGB565. Made by tools/ui_logo.py from docs/logo.png.",
         '#include "board_logo.h"', "", "#include <pgmspace.h>", "",
         "const uint16_t BOARD_LOGO[BOARD_LOGO_W * BOARD_LOGO_H] PROGMEM = {"]
for i in range(0, len(words), 24):
    lines.append(",".join(str(w) for w in words[i:i + 24]) + ",")
lines.append("};")
out = os.path.join(ROOT, "firmware", "libraries", "TamaBoard", "src", "board_logo.cpp")
open(out, "w", newline="\n").write("\n".join(lines) + "\n")
print("%s: %d x %d, %d bytes of picture" % (out, WIDTH, height, len(words) * 2))
