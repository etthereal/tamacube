#include "dlc_menu.h"

#include <SD.h>
#include <dirent.h>
#include <esp_heap_caps.h>
extern "C" {
#include <esp32s3/rom/tjpgd.h>
}

#include "app.h"
#include "audio.h"
#include "buttons.h"
#include "dlc.h"
#include "game.h"
#include "lifecycle.h"
#include "menus.h"
#include "ui.h"

constexpr int TITLE_Y = 108, FOOTER_Y = 430, NOTE_Y = 404, HINT_Y = 388;
constexpr int ROW_X = 48, ROW_W = 384, ROW_TEXT_X = 76, ROW_VALUE_X = 412, ROW_H = 34, ROW_BOX_H = 30, ROW_BASELINE = 22;
constexpr int LIST_TOP = 138, LIST_ROWS = 7;      // categories and installed items: the whole panel
struct ItemLayout {
  int pictureY, pictureScale, listTop, rowH, rows;  // items: below the picture
};
constexpr ItemLayout ITEM_LAYOUT = {120, 1, 212, ROW_H, 5};  // room for a 32 x 30 picture at three times its size
constexpr ItemLayout BIG_PICTURE_LAYOUT = {120, 3, 338, 31, 2};  // the picture is the point: the panel's whole width, and room for only two names
constexpr int THUMB_MAX_W = 128, THUMB_MAX_H = 72, THUMB_CENTRE_X = 240, SMALL_THUMB = 32, SMALL_THUMB_SCALE = 3;
constexpr int MEDIUM_THUMB = 46, MEDIUM_THUMB_SCALE = 2;  // the 4U's taller characters, in the room above the list
constexpr size_t JPEG_WORK_BYTES = 3100;
constexpr int NAME_CHARS = 56;
constexpr int MAX_ITEMS = 512;
constexpr uint32_t PICTURE_AFTER_MS = 160;                       // the picture loads once the list has stopped moving
constexpr uint32_t NOTE_SHOWN_MS = 2200;
constexpr uint16_t COLOUR_SELECTION = uiRgb(110, 84, 214);
constexpr uint16_t COLOUR_VALUE = uiRgb(150, 230, 160);
constexpr uint16_t COLOUR_WARNING = uiRgb(255, 150, 150);
constexpr uint16_t COLOUR_NOTE = uiRgb(255, 140, 150);

// The Download screen shares its picture with every other STANDBY screen of the game; only where its code waits differs. That address is
// this ROM's own, so the bytes around it are checked first: another ROM simply gets no automatic menu, and still has the hold-C row.
struct DownloadWait {
  uint32_t pc;
  uint8_t code[32];  // the bytes from 16 before pc
};
static const DownloadWait PS_DOWNLOAD_WAIT = {0x02501F32u, {0x40, 0x1b, 0x04, 0x6c, 0x15, 0x2e, 0x14, 0x3c, 0x14, 0x30, 0x04, 0x68, 0x05, 0x1a, 0x80, 0x00,
                                                            0x54, 0x30, 0x04, 0x68, 0xfd, 0x18, 0x51, 0xc0, 0xc4, 0x6d, 0x44, 0x24, 0x44, 0xa5, 0x04, 0x68}};
static const DownloadWait IDL_DOWNLOAD_WAIT = {0x024CD758u, {0x45, 0x1b, 0x04, 0x6c, 0x15, 0x2e, 0x14, 0x3c, 0x14, 0x30, 0x04, 0x68, 0x05, 0x1a, 0x80, 0x00,
                                                             0x54, 0x30, 0x04, 0x68, 0xfd, 0x18, 0x01, 0xc0, 0x03, 0xc1, 0x84, 0x6e, 0x44, 0x24, 0x44, 0xa5}};  // the English ROM
static const DownloadWait ID_DOWNLOAD_WAIT = {0x00C933ACu, {0x40, 0x1b, 0x04, 0x6c, 0x15, 0x2e, 0x14, 0x3c, 0x14, 0x30, 0x04, 0x68, 0x05, 0x1a, 0x80, 0x00,
                                                  0x54, 0x30, 0x04, 0x68, 0xfd, 0x18, 0x01, 0xc0, 0x01, 0xc1, 0x44, 0x6f, 0x44, 0x24, 0x44, 0xa5}};
static const DownloadWait FOURU_PLUS_DOWNLOAD_WAIT = {0x024FA4BEu, {0x40, 0x1b, 0x04, 0x6c, 0x15, 0x2e, 0x14, 0x3c, 0x14, 0x30, 0x04, 0x68, 0x05, 0x1a, 0x80, 0x00,
                                                  0x54, 0x30, 0x04, 0x68, 0xfd, 0x18, 0x50, 0xc0, 0xc4, 0x6e, 0x44, 0x24, 0x44, 0xa5, 0x04, 0x68}};
static const DownloadWait FOURU_DOWNLOAD_WAIT = {0x024CA7BEu, {0x40, 0x1b, 0x04, 0x6c, 0x15, 0x2e, 0x14, 0x3c, 0x14, 0x30, 0x04, 0x68, 0x05, 0x1a, 0x80, 0x00,
                                                  0x54, 0x30, 0x04, 0x68, 0xfd, 0x18, 0x54, 0xc0, 0x04, 0x6e, 0x44, 0x24, 0x44, 0xa5, 0x04, 0x68}};
static const DownloadWait IDL_15_DOWNLOAD_WAIT = {0x024BFE36u, {0x45, 0x1b, 0x04, 0x6c, 0x15, 0x2e, 0x14, 0x3c, 0x14, 0x30, 0x04, 0x68, 0x05, 0x1a, 0x80, 0x00,
                                                  0x54, 0x30, 0x04, 0x68, 0xfd, 0x18, 0x01, 0xc0, 0x03, 0xc1, 0x84, 0x6e, 0x44, 0x24, 0x44, 0xa5}};
static const DownloadWait IDL_SPACEY_DOWNLOAD_WAIT = {0x024C41A2u, {0x45, 0x1b, 0x04, 0x6c, 0x15, 0x2e, 0x14, 0x3c, 0x14, 0x30, 0x04, 0x68, 0x05, 0x1a, 0x80, 0x00,
                                                  0x54, 0x30, 0x04, 0x68, 0xfd, 0x18, 0x01, 0xc0, 0x03, 0xc1, 0x84, 0x6e, 0x44, 0x24, 0x44, 0xa5}};
static const DownloadWait ID_MELODY_DOWNLOAD_WAIT = {0x00C94FF8u, {0x45, 0x1b, 0x04, 0x6c, 0x15, 0x2e, 0x14, 0x3c, 0x14, 0x30, 0x04, 0x68, 0x05, 0x1a, 0x80, 0x00,
                                                  0x54, 0x30, 0x04, 0x68, 0xfd, 0x18, 0x01, 0xc0, 0x01, 0xc1, 0x44, 0x6f, 0x44, 0x24, 0x44, 0xa5}};
constexpr uint32_t SAMPLE_EVERY_MS = 100;
constexpr int WINDOW_SAMPLES = 10, HITS_TO_OPEN = 5;  // interrupts take the code away from there about a quarter of the time
constexpr int QUIET_SAMPLES_TO_REARM = 20;            // after the menu closes it stays shut until the game has left that screen

struct Category {
  const char *label, *folder;
  int store, secondStore;  // the stores it fills: a VDP pierce takes a destination and recipes
  const ItemLayout *layout;
};
static const Category PS_CATEGORIES[] = {
    {"Games", "/dlc/Games", DLC_GAMES, -1, &ITEM_LAYOUT},
    {"VDP Pierces", "/dlc/VDP Pierces", DLC_DESTINATIONS, DLC_RECIPES, &ITEM_LAYOUT},
    {"Meals", "/dlc/Meals", DLC_MEALS, -1, &ITEM_LAYOUT},
    {"Snacks", "/dlc/Snacks", DLC_SNACKS, -1, &ITEM_LAYOUT},
    {"Clothing", "/dlc/Clothing", DLC_CLOTHING, -1, &ITEM_LAYOUT},
    {"Accessories", "/dlc/Accessories", DLC_ACCESSORIES, -1, &ITEM_LAYOUT},
    {"Items", "/dlc/Items", DLC_ITEMS, -1, &ITEM_LAYOUT},
    {"Wallpapers", "/dlc/Wallpapers", DLC_WALLPAPERS, -1, &BIG_PICTURE_LAYOUT},
    {"Destinations", "/dlc/Destinations", DLC_DESTINATIONS, -1, &ITEM_LAYOUT},
};
static const Category IDL_CATEGORIES[] = {
    {"Games", "/dlc_idl/Games", DLC_GAMES, -1, &ITEM_LAYOUT},
    {"Meals", "/dlc_idl/Meals", DLC_MEALS, -1, &ITEM_LAYOUT},
    {"Snacks", "/dlc_idl/Snacks", DLC_SNACKS, -1, &ITEM_LAYOUT},
    {"Clothing", "/dlc_idl/Clothing", DLC_CLOTHING, -1, &ITEM_LAYOUT},
    {"Accessories", "/dlc_idl/Accessories", DLC_ACCESSORIES, -1, &ITEM_LAYOUT},
    {"Items", "/dlc_idl/Items", DLC_ITEMS, -1, &ITEM_LAYOUT},
    {"Daily Items", "/dlc_idl/Daily Items", DLC_DAILY_ITEMS, -1, &ITEM_LAYOUT},
    {"Seeds", "/dlc_idl/Seeds", DLC_DAILY_ITEMS, -1, &ITEM_LAYOUT},  // seeds and daily items share a store
    {"Wallpapers", "/dlc_idl/Wallpapers", DLC_WALLPAPERS, -1, &BIG_PICTURE_LAYOUT},
    {"Destinations", "/dlc_idl/Destinations", DLC_DESTINATIONS, -1, &ITEM_LAYOUT},
    {"Letters", "/dlc_idl/Letters", DLC_LETTERS, -1, &ITEM_LAYOUT},
};
static const Category ID_CATEGORIES[] = {
    {"Games", "/dlc_id/Games", DLC_GAMES, -1, &ITEM_LAYOUT},
    {"Destinations", "/dlc_id/Destinations", DLC_DESTINATIONS, -1, &ITEM_LAYOUT},
    {"Meals", "/dlc_id/Meals", DLC_MEALS, -1, &ITEM_LAYOUT},
    {"Snacks", "/dlc_id/Snacks", DLC_SNACKS, -1, &ITEM_LAYOUT},
    {"Toys", "/dlc_id/Toys", DLC_ITEMS, -1, &ITEM_LAYOUT},
    {"Letters", "/dlc_id/Letters", DLC_LETTERS, -1, &ITEM_LAYOUT},
    {"Interior", "/dlc_id/Interior", DLC_WALLPAPERS, -1, &BIG_PICTURE_LAYOUT},
    {"Outfits", "/dlc_id/Outfits", DLC_CLOTHING, -1, &ITEM_LAYOUT},
    {"Backdrops", "/dlc_id/Backdrops", DLC_BACKDROPS, -1, &ITEM_LAYOUT},
    {"Accessories", "/dlc_id/Accessories", DLC_ACCESSORIES, -1, &ITEM_LAYOUT},
};
static const Category FOURU_CATEGORIES[] = {
    {"Game Center", "/dlc_4u/Game Center", DLC_GAMES, -1, &BIG_PICTURE_LAYOUT},
    {"Meals", "/dlc_4u/Meals", DLC_MEALS, -1, &ITEM_LAYOUT},
    {"Snacks", "/dlc_4u/Snacks", DLC_SNACKS, -1, &ITEM_LAYOUT},
    {"Clothes", "/dlc_4u/Clothes", DLC_CLOTHING, -1, &ITEM_LAYOUT},
    {"Accessories", "/dlc_4u/Accessories", DLC_ACCESSORIES, -1, &ITEM_LAYOUT},
    {"Interior", "/dlc_4u/Interior", DLC_WALLPAPERS, -1, &BIG_PICTURE_LAYOUT},
    {"Door Icon", "/dlc_4u/Door Icon", DLC_DESTINATIONS, -1, &ITEM_LAYOUT},
    {"TamaDepa", "/dlc_4u/TamaDepa", DLC_ITEMS, -1, &ITEM_LAYOUT},
    {"Decorations", "/dlc_4u/Decorations", DLC_DECORATIONS, -1, &BIG_PICTURE_LAYOUT},
    {"Coupon", "/dlc_4u/Coupon", DLC_COUPONS, -1, &BIG_PICTURE_LAYOUT},
    {"Bingo", "/dlc_4u/Bingo", DLC_BINGO, -1, &BIG_PICTURE_LAYOUT},
    {"Gashapon", "/dlc_4u/Gashapon", DLC_GASHAPON, -1, &ITEM_LAYOUT},
    {"Characters", "/dlc_4u/Characters", DLC_CHARACTERS, -1, &ITEM_LAYOUT},
};
static const Category *categories = PS_CATEGORIES;
static int categoryCount = 0;

// ---- the folders on the card -------------------------------------------------------------------------------------------------------

static void makeFolder(const char *path) {
  if (!SD.exists(path) && SD.mkdir(path))
    Serial.printf("[dlc] made %s\n", path);
}

static void makeCategoryFolders(const char *root, const Category *list, int count) {
  makeFolder(root);
  for (int i = 0; i < count; i++)
    makeFolder(list[i].folder);
}

void dlcMakeFolders() {
  static bool made = false;  // once a boot: the game list scans the card each time it opens
  if (made)
    return;
  made = true;
  // The last folders made below there: the card has them all, and looking at each of the ~50 took 2.5 s off the first opening of
  // the game list (20 November). A folder taken away by hand comes back once these two are gone too.
  if (SD.exists("/pix_camera") && SD.exists("/dlc_4u/Characters"))
    return;
  makeCategoryFolders("/dlc", PS_CATEGORIES, sizeof PS_CATEGORIES / sizeof PS_CATEGORIES[0]);
  makeCategoryFolders("/dlc_idl", IDL_CATEGORIES, sizeof IDL_CATEGORIES / sizeof IDL_CATEGORIES[0]);
  makeCategoryFolders("/dlc_id", ID_CATEGORIES, sizeof ID_CATEGORIES / sizeof ID_CATEGORIES[0]);
  makeCategoryFolders("/dlc_4u", FOURU_CATEGORIES, sizeof FOURU_CATEGORIES / sizeof FOURU_CATEGORIES[0]);
  makeFolder("/dlc_smart");
  makeFolder("/figures");
  makeFolder("/pix_camera");
}

// ---- drawing -----------------------------------------------------------------------------------------------------------------

// Cuts the text to fit the width, with "..." when it had to.
static void fitted(UiFontId font, const char *text, int width, char *out, size_t size) {
  strlcpy(out, text, size);
  if (uiTextWidth(font, out) <= width)
    return;
  for (size_t n = strlen(out); n > 0; n--) {
    out[n - 1] = 0;
    char with[NAME_CHARS + 4];
    snprintf(with, sizeof with, "%s...", out);
    if (uiTextWidth(font, with) <= width) {
      strlcpy(out, with, size);
      return;
    }
  }
}

static void drawRow(int top, bool selected, const char *label, const char *value, uint16_t valueColour) {
  if (selected)
    uiFillRound(ROW_X, top, ROW_W, ROW_BOX_H, 12, COLOUR_SELECTION, 16);
  const int valueWidth = value && value[0] ? uiTextWidth(UI_FONT_BODY, value) + 16 : 0;
  char text[NAME_CHARS + 4];
  fitted(UI_FONT_BODY, label, ROW_VALUE_X - ROW_TEXT_X - valueWidth, text, sizeof text);
  uiText(UI_FONT_BODY, ROW_TEXT_X, top + ROW_BASELINE, text, UI_WHITE);
  if (value && value[0])
    uiTextRight(UI_FONT_BODY, ROW_VALUE_X, top + ROW_BASELINE, value, valueColour);
}

static void moveSelection(int *selected, int *scroll, int count, int rows, uint8_t events) {  // one row down or up (menuStep)
  *selected = menuStep(*selected, events, count);
  if (*selected < *scroll)
    *scroll = *selected;
  if (*selected >= *scroll + rows)
    *scroll = *selected - rows + 1;
}

// ---- the picture in a download -----------------------------------------------------------------------------------------------

static uint16_t *thumb = NULL;
static int thumbW = 0, thumbH = 0;

struct JpegInput {
  const uint8_t *data;
  size_t size, at;
};

static UINT jpegRead(JDEC *jd, BYTE *out, UINT want) {
  JpegInput *in = (JpegInput *)jd->device;
  const size_t n = min<size_t>(want, in->size - in->at);
  if (out)
    memcpy(out, in->data + in->at, n);
  in->at += n;
  return (UINT)n;
}

static UINT jpegWrite(JDEC *, void *bitmap, JRECT *rect) {
  const uint8_t *rgb = (const uint8_t *)bitmap;
  for (int y = rect->top; y <= rect->bottom; y++) {
    for (int x = rect->left; x <= rect->right; x++, rgb += 3) {
      if (x < THUMB_MAX_W && y < THUMB_MAX_H)
        thumb[y * THUMB_MAX_W + x] = uiRgb(rgb[0], rgb[1], rgb[2]);
    }
  }
  return 1;
}

// The 4U's files are the record alone, with no JPEG around it: the picture is the item's own sprite. Width, height, highest colour, flags, the
// big-endian palette with its marker 0x01FF first, then the pixels: 4 bits each, low nibble first, up to 16 colours, else 8. Red and blue are swapped
// in the palette's words, and entry 1 being pure green means colour 0 is transparent. As in tamaemu's launcher and tools/dlc_bin_extract.
constexpr size_t SPRITE_SEARCH_FROM = 0x60;
constexpr int SPRITE_MAX_CHAIN = 128;

static uint16_t readBe16(const uint8_t *p) {
  return (uint16_t)(p[0] << 8 | p[1]);
}

static size_t spriteBytes(const uint8_t *p, size_t n, size_t at) {
  if (at + 8 > n - 2)
    return 0;
  const unsigned w = p[at], h = p[at + 1], top = p[at + 2];
  if (w < 4 || w > 160 || h < 4 || h > 160 || top < 1 || readBe16(p + at + 4) != 0x01FF)
    return 0;
  const size_t bytes = 4 + 2 * (top + 1) + (top <= 16 ? (w * h + 1) / 2 : w * h);
  return at + bytes <= n - 2 ? bytes : 0;
}

// The first sprite: of a whole chain of length-prefixed ones if there is one, else the first that stands alone.
static size_t findSprite(const uint8_t *p, size_t n) {
  if (n < 0x70)
    return 0;
  for (size_t at = SPRITE_SEARCH_FROM; at + 2 <= n - 2; at += 2) {
    const unsigned count = readBe16(p + at);
    if (count < 1 || count > SPRITE_MAX_CHAIN)
      continue;
    size_t o = at + 2, first = 0;
    bool ok = true;
    for (unsigned i = 0; i < count && ok; i++) {
      if (o + 2 > n - 2) {
        ok = false;
        break;
      }
      const size_t block = readBe16(p + o), bytes = spriteBytes(p, n, o + 2);
      ok = block >= 12 && o + 2 + block <= n - 2 && bytes && block >= bytes && block < bytes + 96;
      if (ok && !first)
        first = o + 2;
      o += 2 + block;
    }
    if (ok && first)
      return first;
  }
  for (size_t at = SPRITE_SEARCH_FROM; at + 8 <= n - 2; at++) {
    if (spriteBytes(p, n, at))
      return at;
  }
  return 0;
}

static void decodeSprite(const uint8_t *p, size_t n) {
  const size_t at = findSprite(p, n);
  if (!at || p[at] > THUMB_MAX_W || p[at + 1] > THUMB_MAX_H)
    return;
  const int w = p[at], h = p[at + 1], top = p[at + 2];
  const uint8_t *palette = p + at + 4, *pixels = palette + 2 * (top + 1);
  const bool keyed = readBe16(palette + 2) == 0x07E0;
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      const int k = y * w + x;
      const int v = top <= 16 ? ((k & 1) ? pixels[k / 2] >> 4 : pixels[k / 2] & 15) : pixels[k];
      uint16_t out = uiRgb(255, 255, 255);
      if (!(v == 0 && keyed) && v + 1 <= top) {
        const uint16_t c = readBe16(palette + 2 * (v + 1));
        out = uiRgb((c & 31) << 3, ((c >> 5) & 63) << 2, ((c >> 11) & 31) << 3);
      }
      thumb[y * THUMB_MAX_W + x] = out;
    }
  }
  thumbW = w;
  thumbH = h;
}

static void loadThumb(const char *path) {
  thumbW = thumbH = 0;
  if (!thumb)
    return;
  File f = SD.open(path, FILE_READ);
  if (!f)
    return;
  const size_t size = f.size();
  uint8_t *data = (uint8_t *)heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
  uint8_t *work = (uint8_t *)heap_caps_malloc(JPEG_WORK_BYTES, MALLOC_CAP_SPIRAM);
  if (data && gameIs4U()) {
    if (f.read(data, size) == size)
      decodeSprite(data, size);
  } else if (data && work && f.read(data, size) == size) {
    JpegInput input = {data, size, 0};
    JDEC jd;
    if (jd_prepare(&jd, jpegRead, work, JPEG_WORK_BYTES, &input) == JDR_OK && jd.width <= THUMB_MAX_W && jd.height <= THUMB_MAX_H &&
        jd_decomp(&jd, jpegWrite, 0) == JDR_OK) {
      thumbW = jd.width;
      thumbH = jd.height;
    }
  }
  f.close();
  free(data);
  free(work);
}

static void drawThumb(uint16_t *canvas, const ItemLayout &layout) {
  if (!thumbW)
    return;
  const int scale = thumbW <= SMALL_THUMB && thumbH <= SMALL_THUMB ? SMALL_THUMB_SCALE
                    : thumbW <= MEDIUM_THUMB && thumbH <= MEDIUM_THUMB ? MEDIUM_THUMB_SCALE
                                                                       : layout.pictureScale;
  const int x0 = THUMB_CENTRE_X - thumbW * scale / 2;
  for (int y = 0; y < thumbH * scale; y++) {
    uint16_t *row = canvas + (size_t)(layout.pictureY + y) * UI_W + x0;
    const uint16_t *src = thumb + (size_t)(y / scale) * THUMB_MAX_W;
    for (int x = 0; x < thumbW * scale; x++)
      row[x] = src[x / scale];
  }
}

// ---- what is on the card -----------------------------------------------------------------------------------------------------

static char (*itemNames)[NAME_CHARS] = NULL;
static int itemCount = 0;

static int compareNames(const void *a, const void *b) {
  return strcasecmp((const char *)a, (const char *)b);
}

static const char *itemExtension() {
  return gameIs4U() ? ".bin" : ".jpg";
}

static bool isJpeg(const char *name) {
  const size_t n = strlen(name);
  return n > 4 && !strcasecmp(name + n - 4, itemExtension()) && name[0] != '.';
}

// The items of a category, sorted: a pierce is a folder, anything else a file (its name kept without ".jpg"). Reads the folder directly:
// SD's openNextFile opens each file by path, which searches the folder again every time, 9 s for 295 wallpapers.
static int scanItems(const char *folder) {  // returns the entries passed (the loading bar's count)
  itemCount = 0;
  int seen = 0;
  char path[NAME_CHARS + 8];
  snprintf(path, sizeof path, "/sd%s", folder);
  DIR *dir = opendir(path);
  if (!dir)
    return 0;
  while (itemCount < MAX_ITEMS) {
    const struct dirent *entry = readdir(dir);
    if (!entry)
      break;
    menuLoadingStep(++seen, itemCount);
    const bool isFolder = entry->d_type == DT_DIR;
    if (isFolder ? entry->d_name[0] != '.' : isJpeg(entry->d_name)) {
      strlcpy(itemNames[itemCount], entry->d_name, NAME_CHARS);
      if (!isFolder)
        itemNames[itemCount][strlen(itemNames[itemCount]) - 4] = 0;
      itemCount++;
    }
  }
  closedir(dir);
  qsort(itemNames, itemCount, NAME_CHARS, compareNames);
  return seen;
}

// The files of one item: a pierce's parts in name order, or the one file.
static char itemPaths[DLC_MAX_PARTS][2 * NAME_CHARS + 24];
static const char *itemPathList[DLC_MAX_PARTS];

static int itemFiles(const Category &category, const char *item) {
  int count = 0;
  if (category.secondStore < 0) {
    snprintf(itemPaths[0], sizeof itemPaths[0], "%s/%s%s", category.folder, item, itemExtension());
    count = 1;
  } else {
    char folder[2 * NAME_CHARS + 24];
    snprintf(folder, sizeof folder, "%s/%s", category.folder, item);
    char names[DLC_MAX_PARTS][NAME_CHARS];
    File dir = SD.open(folder);
    if (dir) {
      for (File f = dir.openNextFile(); f && count < DLC_MAX_PARTS; f = dir.openNextFile()) {
        if (!f.isDirectory() && isJpeg(f.name()))
          strlcpy(names[count++], f.name(), NAME_CHARS);
        f.close();
      }
      dir.close();
    }
    qsort(names, count, NAME_CHARS, compareNames);
    for (int i = 0; i < count; i++)
      snprintf(itemPaths[i], sizeof itemPaths[i], "%s/%s", folder, names[i]);
  }
  for (int i = 0; i < count; i++)
    itemPathList[i] = itemPaths[i];
  return count;
}

// ---- one category ------------------------------------------------------------------------------------------------------------

static void usageText(const Category &category, char *out, size_t size) {
  if (category.secondStore < 0)
    snprintf(out, size, "%d/%d", dlcStoreUsed(category.store), dlcStoreSlots(category.store));
  else
    snprintf(out, size, "%d/%d + %d/%d", dlcStoreUsed(category.store), dlcStoreSlots(category.store), dlcStoreUsed(category.secondStore), dlcStoreSlots(category.secondStore));
}

static void drawItems(uint16_t *canvas, const Category &category, int selected, int scroll, bool installed, const char *note, bool full) {
  uiSetTarget(canvas);
  menuDrawPanel(canvas, full);
  uiTextCentered(UI_FONT_HEAD, 240, TITLE_Y, category.label, UI_WHITE);
  const ItemLayout &layout = *category.layout;
  drawThumb(canvas, layout);
  for (int r = 0; r < layout.rows && scroll + r < itemCount; r++) {
    const int i = scroll + r;
    drawRow(layout.listTop + r * layout.rowH, i == selected, itemNames[i], i == selected && installed ? "installed" : "", COLOUR_VALUE);
  }
  if (note) {
    uiTextCentered(UI_FONT_BODY, 240, NOTE_Y + 8, note, COLOUR_NOTE);
  } else {
    char status[48], usage[24];
    usageText(category, usage, sizeof usage);
    snprintf(status, sizeof status, "%d / %d      in the game %s", selected + 1, itemCount, usage);
    uiTextCentered(UI_FONT_SMALL, 240, NOTE_Y + 8, status, UI_DIM);
  }
  menuKeysHint(FOOTER_Y, "install");
}

static void runCategory(uint16_t *canvas, const Category &category) {
  itemCount = 0;
  thumbW = thumbH = 0;
  drawItems(canvas, category, 0, 0, false, "Loading...", true);  // a big folder takes the card a few seconds to list
  menuPushPanel(canvas, true);
  const uint32_t t0 = millis();
  static uint16_t lastCounts[32];  // each category's last count of entries: how far along the bar is
  const int index = (int)(&category - categories);
  const bool remembered = index >= 0 && index < 32;
  menuLoadingBegin(canvas, category.label, "Looking for items on the card", "item", "items", remembered ? lastCounts[index] : 0, true);
  const int seen = scanItems(category.folder);
  menuLoadingEnd();
  if (remembered)
    lastCounts[index] = (uint16_t)seen;
  Serial.printf("[dlc] %s: %d items, listed in %u ms\n", category.label, itemCount, (unsigned)(millis() - t0));
  int selected = 0, scroll = 0;
  bool installed = false, pictureDue = true, full = false, redraw = true;
  const char *noteText = NULL;
  static char note[48];
  uint32_t movedAt = millis(), noteAt = 0;
  if (!itemCount)
    noteText = "No items on the card";
  MenuKeys keys;
  menuKeysBegin(&keys);
  for (;;) {
    menuServiceSerial(canvas);
    const uint8_t pressed = menuKeysPoll(&keys);
    if (pressed & MENU_BACK)
      return;
    if (itemCount && (pressed & (MENU_DOWN | MENU_UP))) {
      moveSelection(&selected, &scroll, itemCount, category.layout->rows, pressed);
      installed = false;
      pictureDue = true;
      thumbW = 0;
      noteText = NULL;
      movedAt = millis();
      redraw = true;
    }
    if (itemCount && (pressed & MENU_CHOOSE)) {
      const int parts = itemFiles(category, itemNames[selected]);
      dlcInstallFiles(itemPathList, parts, note, sizeof note);
      Serial.printf("[dlc] %s: %s\n", itemNames[selected], note);
      installed = dlcFilesInstalled(itemPathList, parts);
      noteText = note;
      noteAt = millis();
      redraw = true;
    }
    if (noteText && itemCount && millis() - noteAt > NOTE_SHOWN_MS) {
      noteText = NULL;
      redraw = true;
    }
    if (itemCount && pictureDue && millis() - movedAt > PICTURE_AFTER_MS) {
      pictureDue = false;
      const int parts = itemFiles(category, itemNames[selected]);
      if (parts)
        loadThumb(itemPathList[0]);
      installed = parts && dlcFilesInstalled(itemPathList, parts);
      redraw = true;
    }
    if (redraw) {
      drawItems(canvas, category, selected, scroll, installed, noteText, full);
      menuPushPanel(canvas, full);
      full = redraw = false;
    }
    delay(6);
  }
}

// ---- removing what is installed ------------------------------------------------------------------------------------------------
// By type, as installing is (the owner, 23 November: one list of everything in the game, up to 101 items on a 4U, in the order of the
// stores' numbers, was hard to find anything in): first the types that have something installed, in the order the first screen lists
// its categories, then that type's items by name.

struct InstalledItem {
  int8_t store, slot;
  bool fromCard;
  char name[NAME_CHARS];
};
static InstalledItem *installedItems = NULL;
static int installedCount = 0;
constexpr int MAX_INSTALLED = 110;  // the 4U's stores hold 101

static int compareInstalled(const void *a, const void *b) {
  return strcasecmp(((const InstalledItem *)a)->name, ((const InstalledItem *)b)->name);
}

// The items of one store, by name.
static void scanInstalled(int store) {
  installedCount = 0;
  for (int slot = 0; slot < dlcStoreSlots(store) && installedCount < MAX_INSTALLED; slot++) {
    if (!dlcSlotUsed(store, slot))
      continue;
    InstalledItem &item = installedItems[installedCount++];
    item.store = (int8_t)store;
    item.slot = (int8_t)slot;
    item.fromCard = dlcSlotName(store, slot, item.name, sizeof item.name);
  }
  qsort(installedItems, installedCount, sizeof(InstalledItem), compareInstalled);
}

// The stores that hold something, in the first screen's order (a category can fill two: a pierce's destination and its recipes), then
// any store no category of this game lists.
static int8_t removeTypes[DLC_STORE_COUNT];
static int removeTypeCount = 0;
static void addRemoveType(int store) {
  if (store < 0 || store >= DLC_STORE_COUNT || dlcStoreUsed(store) <= 0)
    return;
  for (int i = 0; i < removeTypeCount; i++) {
    if (removeTypes[i] == store)
      return;
  }
  removeTypes[removeTypeCount++] = (int8_t)store;
}
static void scanRemoveTypes() {
  removeTypeCount = 0;
  for (int c = 0; c < categoryCount; c++) {
    addRemoveType(categories[c].store);
    addRemoveType(categories[c].secondStore);
  }
  for (int store = 0; store < DLC_STORE_COUNT; store++)
    addRemoveType(store);
}

static void drawRemoveTypes(uint16_t *canvas, int selected, int scroll, bool full) {
  uiSetTarget(canvas);
  menuDrawPanel(canvas, full);
  uiTextCentered(UI_FONT_HEAD, 240, TITLE_Y, "Remove items", UI_WHITE);
  if (!removeTypeCount)
    uiTextCentered(UI_FONT_BODY, 240, 220, "Nothing is installed", UI_DIM);
  for (int r = 0; r < LIST_ROWS && scroll + r < removeTypeCount; r++) {
    const int i = scroll + r, store = removeTypes[i];
    char count[24];
    snprintf(count, sizeof count, "%d", dlcStoreUsed(store));
    drawRow(LIST_TOP + r * ROW_H, i == selected, dlcStoreName(store), count, COLOUR_VALUE);
  }
  if (removeTypeCount)
    uiTextCentered(UI_FONT_SMALL, 240, NOTE_Y, "In the game now, by type", UI_DIM);
  menuKeysHint(FOOTER_Y, "choose");
}

static void drawInstalled(uint16_t *canvas, int store, int selected, int scroll, bool armed, bool full) {
  uiSetTarget(canvas);
  menuDrawPanel(canvas, full);
  uiTextCentered(UI_FONT_HEAD, 240, TITLE_Y, dlcStoreName(store), UI_WHITE);
  for (int r = 0; r < LIST_ROWS - 1 && scroll + r < installedCount; r++) {
    const int i = scroll + r;
    const bool isSelected = i == selected;
    drawRow(LIST_TOP + r * ROW_H, isSelected, installedItems[i].name, isSelected && armed ? "B to confirm" : "", isSelected && armed ? COLOUR_WARNING : UI_DIM);
  }
  if (installedCount && !installedItems[selected].fromCard)
    uiTextCentered(UI_FONT_SMALL, 240, NOTE_Y, "Not from the card: you can't put it back from here.", COLOUR_WARNING);
  else if (installedCount)
    uiTextCentered(UI_FONT_SMALL, 240, NOTE_Y, "Removes it from the game. You can install it again.", UI_DIM);
  menuKeysHint(FOOTER_Y, "remove");
}

// One type's items. Returns when the owner goes back, or when the last of them has been removed.
static void runRemoveType(uint16_t *canvas, int store) {
  scanInstalled(store);
  int selected = 0, scroll = 0;
  bool armed = false, redraw = true, full = true;
  MenuKeys keys;
  menuKeysBegin(&keys);
  while (installedCount) {
    menuServiceSerial(canvas);
    const uint8_t pressed = menuKeysPoll(&keys);
    if (pressed & MENU_BACK)
      break;
    if (pressed & (MENU_DOWN | MENU_UP)) {
      moveSelection(&selected, &scroll, installedCount, LIST_ROWS - 1, pressed);
      armed = false;
      redraw = true;
    }
    if (pressed & MENU_CHOOSE) {
      if (!armed) {
        armed = true;  // the first press asks, the second erases
      } else {
        const InstalledItem &item = installedItems[selected];
        const bool ok = dlcRemoveSlot(item.store, item.slot);
        Serial.printf("[dlc] removed %s from %s slot %d: %s\n", item.name, dlcStoreName(item.store), item.slot, ok ? "ok" : "FAILED");
        armed = false;
        scanInstalled(store);
        if (selected >= installedCount)
          selected = max(installedCount - 1, 0);
        if (scroll > selected)
          scroll = selected;
      }
      redraw = true;
    }
    if (redraw && installedCount) {
      drawInstalled(canvas, store, selected, scroll, armed, full);
      menuPushPanel(canvas, full);
      full = redraw = false;
    }
    delay(6);
  }
}

static void runRemove(uint16_t *canvas) {
  installedItems = (InstalledItem *)heap_caps_malloc(MAX_INSTALLED * sizeof(InstalledItem), MALLOC_CAP_SPIRAM);
  if (!installedItems)
    return;
  scanRemoveTypes();
  int selected = 0, scroll = 0;
  bool redraw = true, full = true;
  MenuKeys keys;
  menuKeysBegin(&keys);
  for (;;) {
    menuServiceSerial(canvas);
    const uint8_t pressed = menuKeysPoll(&keys);
    if (pressed & MENU_BACK)
      break;
    if (removeTypeCount && (pressed & (MENU_DOWN | MENU_UP))) {
      moveSelection(&selected, &scroll, removeTypeCount, LIST_ROWS, pressed);
      redraw = true;
    }
    if (removeTypeCount && (pressed & MENU_CHOOSE)) {
      runRemoveType(canvas, removeTypes[selected]);
      scanRemoveTypes();  // a type that was emptied is gone from the list
      if (selected >= removeTypeCount)
        selected = max(removeTypeCount - 1, 0);
      if (scroll > selected)
        scroll = selected;
      menuKeysBegin(&keys);
      redraw = full = true;
    }
    if (redraw) {
      drawRemoveTypes(canvas, selected, scroll, full);
      menuPushPanel(canvas, full);
      full = redraw = false;
    }
    delay(6);
  }
  free(installedItems);
  installedItems = NULL;
  dlcForgetNames();
}

// ---- the first screen ----------------------------------------------------------------------------------------------------------

static void drawMain(uint16_t *canvas, int selected, int scroll, bool full) {
  const int rowRemove = categoryCount, mainRows = categoryCount + 1;
  uiSetTarget(canvas);
  menuDrawPanel(canvas, full);
  uiTextCentered(UI_FONT_HEAD, 240, TITLE_Y, "Downloads", UI_WHITE);
  for (int r = 0; r < LIST_ROWS && scroll + r < mainRows; r++) {
    const int i = scroll + r;
    char usage[24] = "";
    if (i != rowRemove)
      usageText(categories[i], usage, sizeof usage);
    drawRow(LIST_TOP + r * ROW_H, i == selected, i == rowRemove ? "Remove items" : categories[i].label, usage, COLOUR_VALUE);
  }
  uiTextCentered(UI_FONT_SMALL, 240, NOTE_Y, "In the game now / how many fit", UI_DIM);
  menuKeysHint(FOOTER_Y, "choose");
}

void dlcMenuRun(uint16_t *given) {
  uint16_t *canvas = given ? given : uiCanvasAlloc();
  const bool ownCache = menuCacheAcquire();
  itemNames = (char (*)[NAME_CHARS])heap_caps_malloc((size_t)MAX_ITEMS * NAME_CHARS, MALLOC_CAP_SPIRAM);
  thumb = (uint16_t *)heap_caps_malloc((size_t)THUMB_MAX_W * THUMB_MAX_H * 2, MALLOC_CAP_SPIRAM);
  if (!canvas || !menuCacheReady() || !itemNames || !thumb) {
    Serial.println("[dlc] no memory for the menu");
  } else {
    audioSilence();
    Serial.println("[dlc] menu open");
    categories = gameIsIdl() ? IDL_CATEGORIES : gameIsId() ? ID_CATEGORIES : gameIs4U() ? FOURU_CATEGORIES : PS_CATEGORIES;
    categoryCount = gameIsIdl() ? sizeof IDL_CATEGORIES / sizeof IDL_CATEGORIES[0]
                    : gameIsId() ? sizeof ID_CATEGORIES / sizeof ID_CATEGORIES[0]
                    : gameIs4U() ? sizeof FOURU_CATEGORIES / sizeof FOURU_CATEGORIES[0]
                                 : sizeof PS_CATEGORIES / sizeof PS_CATEGORIES[0];
    uiSetTarget(canvas);
    int selected = 0, scroll = 0;
    bool redraw = true, full = true;
    MenuKeys keys;
    menuKeysBegin(&keys);
    for (;;) {
      menuServiceSerial(canvas);
      const uint8_t pressed = menuKeysPoll(&keys);
      if (pressed & MENU_BACK)
        break;
      if (pressed & (MENU_DOWN | MENU_UP)) {
        moveSelection(&selected, &scroll, categoryCount + 1, LIST_ROWS, pressed);
        redraw = true;
      }
      if (pressed & MENU_CHOOSE) {
        if (selected == categoryCount)
          runRemove(canvas);
        else
          runCategory(canvas, categories[selected]);
        menuKeysBegin(&keys);
        redraw = full = true;
      }
      if (redraw) {
        drawMain(canvas, selected, scroll, full);
        menuPushPanel(canvas, full);
        full = redraw = false;
      }
      delay(6);
    }
    Serial.println("[dlc] menu closed");
  }
  free(itemNames);
  itemNames = NULL;
  free(thumb);
  thumb = NULL;
  menuCacheRelease(ownCache);
  if (!given)
    uiCanvasFree(canvas);
}

// ---- opening by itself -----------------------------------------------------------------------------------------------------------

static bool romHasDownloadWait(const DownloadWait &wait) {
  for (size_t i = 0; i < sizeof wait.code; i++) {
    if (*rom_ptr(E, wait.pc - E->dev.rom_base - 16 + i) != wait.code[i])
      return false;
  }
  return true;
}

bool dlcMenuCheckDownloadScreen() {
  static int known = -1;  // does this ROM have the screen where we expect it, and the card a /dlc folder
  static uint32_t sampledAt = 0, window = 0;
  static int quiet = QUIET_SAMPLES_TO_REARM;
  if (known == 0)
    return false;
  const uint32_t ms = millis();
  if (ms - sampledAt < SAMPLE_EVERY_MS)
    return false;
  sampledAt = ms;
  const DownloadWait &wait = !strcmp(E->dev.name, "idl-15")      ? IDL_15_DOWNLOAD_WAIT
                             : !strcmp(E->dev.name, "idl-spacey")  ? IDL_SPACEY_DOWNLOAD_WAIT
                             : !strcmp(E->dev.name, "id-melody")   ? ID_MELODY_DOWNLOAD_WAIT
                             : gameIsIdl()                       ? IDL_DOWNLOAD_WAIT
                             : gameIsId()                        ? ID_DOWNLOAD_WAIT
                             : !gameIs4U()                       ? PS_DOWNLOAD_WAIT
                             : !strcmp(E->dev.name, "4u-plain")  ? FOURU_DOWNLOAD_WAIT
                                                                 : FOURU_PLUS_DOWNLOAD_WAIT;
  if (known < 0) {
    known =dlcAvailable() && romHasDownloadWait(wait);
    Serial.printf("[dlc] Download screen check %s\n", known ? "on" : "off");
    if (!known)
      return false;
  }
  const bool hit = E->pc == wait.pc;
  window = ((window << 1) | (hit ? 1u : 0u)) & ((1u << WINDOW_SAMPLES) - 1);
  quiet = hit ? 0 : quiet + 1;
  static bool shut = false;  // the menu has been shown for this visit to the screen
  if (quiet >= QUIET_SAMPLES_TO_REARM)
    shut = false;
  if (shut || __builtin_popcount(window) < HITS_TO_OPEN)
    return false;
  shut = true;
  window = 0;
  Serial.println("[dlc] the game is on its Download screen");
  dlcMenuRun(NULL);
  lifecycleResume();
  return true;
}
