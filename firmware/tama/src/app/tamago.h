// TamaTown Tama-Go and Tamagotchi Friends (6502-class GeneralPlus chip, core in src/tamago). A small handheld whose Tamagotchi is joined by the characters of its
// "figures": little stands with a serial ROM that the handheld reads. Here a figure is a .bin file on the card, put on the stage from the
// menu (Load figure). The game's own state (RAM, EEPROM, clocks) is saved next to the ROM in two slots, "<rom>.sav" and "<rom>.sav2" (cardsave.h).
#pragma once
#include <Arduino.h>
#include <FS.h>

constexpr int FIGURE_PATH_MAX = 80;
constexpr int FIGURE_NAME_MAX = 28;
constexpr int FIGURE_LIST_MAX = 24;

struct FigureEntry {
  char name[FIGURE_NAME_MAX];  // shown in the list
  char tag[12];                // "Wave 1", "Wave 2", "4 MB" ...
  char path[FIGURE_PATH_MAX];
};

// Is this open file a Tama-Go ROM (640 KB) or a Tamagotchi Friends ROM (768 KB), both reset vector 0xCC00? Called by the card scan.
bool tamagoLooksLikeRom(File &f, size_t size);
bool tamagoIsFriendsRom(File &f, size_t size);  // ... and it is the Friends one
bool tamagoHasFigures();                         // the loaded game takes figures (the Tama-Go does, the Friends does not)
// Reads the ROM into memory (PSRAM). The file may be closed afterwards.
bool tamagoRomLoad(File &f, size_t size);

void tamagoStart(bool restart);  // after the ROM is loaded: core, saved state, the figure that was on the stage; restart: at the toy's own start screen
void tamagoLoop();   // one pass of the main loop
void tamagoSave();   // the game's state into its older save slot (the card must be mounted)
void tamagoWipeSave();
bool tamagoPersistStep();  // always false: nothing is written page by page
bool tamagoInTestMode();
void tamagoEnterTestMode();  // the toy's factory test (A+B+C at power-on); the game is saved first and autosaves stop
void tamagoLeaveTestMode();  // back to the game from its newest save
void tamagoLinkSet(bool on);              // serial Y1 / Y0: the packet link for the link page (Tama-Go only)
void tamagoLinkGive(const char *hex);     // serial Z<64 hex>: a packet from the other side
void tamagoBenchmark();    // serial M: how fast the core runs a power-on (a copy of the game; the game itself is not touched)

// ---- picture (used by the renderer in display.cpp and by the menus) ----
constexpr int TAMAGO_W = 48, TAMAGO_H = 31;
void tamagoPicture(uint8_t *shades);  // 48 x 31 bytes, 0 (light) .. 3 (dark)
uint16_t tamagoColour(int shade);     // the panel colour of a shade
void tamagoDrawDimmed(uint16_t *canvas480);  // the picture dimmed, for behind a menu
void tamagoCopyPicture(uint16_t *image128);  // 128 x 128 RGB565, for the screenshot command

// ---- the ten icons, as on the toy: 0-4 in a row above the picture, 5-9 below it (in the 384 x 384 square: 48 px each, 76 px apart) ----
constexpr int TAMAGO_ICONS = 10, TAMAGO_ICONS_PER_ROW = 5, TAMAGO_ICON_ART = 48, TAMAGO_ICON_SCALE = 1;  // the art is the size it is drawn
constexpr int TAMAGO_ICON_PX = TAMAGO_ICON_ART * TAMAGO_ICON_SCALE, TAMAGO_ICON_PITCH = 76;
constexpr int TAMAGO_ICON_LEFT = (384 - (TAMAGO_ICONS_PER_ROW - 1) * TAMAGO_ICON_PITCH - TAMAGO_ICON_PX) / 2;
constexpr int TAMAGO_ICON_TOP = 10, TAMAGO_ICON_BOTTOM = 384 - 68 + 10;  // centred in the 68 px bands above and below the picture
void tamagoIcons(uint8_t *shades);              // 10 bytes, 0 (off) .. 3 (on)
// One row of icon `icon`'s 48 x 48 art (the Tama-Go's or the Friends' set): 12 bytes, two bits a pixel, see iconArtPixel.
const uint8_t *tamagoIconRow(int icon, int row);
// One pixel of a row of icon art (the Tama-Go's, the Friends' and the first-generation toys'): 0 nothing, 3 full, 1 and 2 the soft edge.
static inline int iconArtPixel(const uint8_t *row, int x) {
  return (row[x >> 2] >> (6 - 2 * (x & 3))) & 3;
}
// How much of a 4 x 4 block of an icon is ink, 0 .. 48: for the small pictures of the game list, where an icon is 12 x 12.
static inline int iconArtQuarter(const uint8_t *(*rowOf)(int icon, int row), int icon, int x, int y) {
  int sum = 0;
  for (int r = 0; r < 4; r++) {
    const uint8_t *row = rowOf(icon, y * 4 + r);
    for (int k = 0; k < 4; k++)
      sum += iconArtPixel(row, x * 4 + k);
  }
  return sum;
}

// ---- figures ----
// Figures found on the card, sorted by name. `progress`, if given, is called for every file and folder passed.
int tamagoListFigures(FigureEntry *out, int max, void (*progress)(int seen, int found) = nullptr);
bool tamagoInsertFigure(const char *path);          // puts a figure on the stage; false when it is not a figure
void tamagoRemoveFigure();
const char *tamagoFigurePath();  // "" when the stage is empty
