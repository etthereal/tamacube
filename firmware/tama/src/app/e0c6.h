// The first-generation handhelds (Epson E0C6S46 / E0C6S48 chip, 12-bit ROM): Tamagotchi P1 and P2, Yasashii and the other old
// 12 / 16 KB dumps. A 32 x 16 dot LCD with 8 icons, a buzzer and three keys. The core is TamaLIB (src/e0c6, GPL-2.0-or-later). The game's state
// (CPU, RAM, timers) is saved next to the ROM in two slots, "<rom>.sav" and "<rom>.sav2" (cardsave.h).
#pragma once
#include <Arduino.h>
#include <FS.h>

constexpr int E0C6_W = 32, E0C6_H = 16, E0C6_ICONS = 8, E0C6_ICONS_PER_ROW = 4;

// Is this open file an E0C6 ROM: 12288 or 16384 bytes of big-endian 16-bit words whose top nibble is always 0? Called by the card scan.
bool e0c6LooksLikeRom(File &f, size_t size);
bool e0c6RomLoad(File &f, size_t size);  // reads the ROM into memory; the file may be closed afterwards

void e0c6Start();  // after the ROM is loaded: core, saved state
void e0c6Loop();   // one pass of the main loop
void e0c6Save();   // the game's state into its older save slot (the card must be mounted)
void e0c6WipeSave();

// The Japanese classic games whose words the firmware shows in English (e0c6_text.h): asked on the first start, Settings > Language.
bool e0c6HasEnglish();          // the running game is one of them
bool e0c6English();             // English shown (the default), or the game's own Japanese
void e0c6SetEnglish(bool english);  // kept per game

// Settings > Processor speed, kept per game: the toy's own ("Normal", the default) or "Fast menus": a key is answered sooner, the
// rest keeps the toy's pace, and the toy's clock and timers stay (e0c6g_set_fast_menus).
// Offered on the Angel only (e0c6HasFastMenus): the other toys always run at their own pace.
bool e0c6HasFastMenus();
bool e0c6FastMenus();
void e0c6SetFastMenus(bool on);

// ---- picture: the LCD drawn 12x in the middle of the square, the eight icons in a row above it and a row below ----
constexpr int E0C6_SCALE = 12, E0C6_PICTURE_H = E0C6_H * E0C6_SCALE, E0C6_PICTURE_TOP = (384 - E0C6_PICTURE_H) / 2;
constexpr int E0C6_ICON_ART = 48, E0C6_ICON_SCALE = 1, E0C6_ICON_PX = E0C6_ICON_ART * E0C6_ICON_SCALE, E0C6_ICON_PITCH = 96;
constexpr int E0C6_ICON_LEFT = (384 - (E0C6_ICONS_PER_ROW - 1) * E0C6_ICON_PITCH - E0C6_ICON_PX) / 2;
constexpr int E0C6_ICON_TOP = (E0C6_PICTURE_TOP - E0C6_ICON_PX) / 2, E0C6_ICON_BOTTOM = 384 - E0C6_PICTURE_TOP + E0C6_ICON_TOP;
void e0c6Picture(uint8_t *shades);          // 32 x 16 bytes, 0 (light) or 3 (dark)
void e0c6Icons(uint8_t *shades);            // 8 bytes, 0 (off) or 3 (on)
const uint8_t *e0c6IconRow(int icon, int row);  // one row of icon `icon`'s 48 x 48 art: 12 bytes, two bits a pixel (iconArtPixel, tamago.h)
void e0c6DrawDimmed(uint16_t *canvas480);   // the picture dimmed, for behind a menu
void e0c6CopyPicture(uint16_t *image128);   // 128 x 128 RGB565, for the screenshot command
