#include "board_games.h"

#include <SD.h>
#include <dirent.h>
#include <esp_heap_caps.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>

// Which handheld a ROM image is: its reset vector, read from the image's vector table. The titles, vectors and their order are the
// Tamagotchi app's ROM_PROFILES (firmware/tama/src/app/romcard.cpp): a row added there is added here.
struct KnownRom {
  const char *title;
  uint32_t resetVector;
  uint32_t vectorOffset;  // where the vector table sits in the file
};
static const KnownRom KNOWN_ROMS[] = {
    {"P's", 0x024FDFE6u, 0x400000},
    {"iD L", 0x024CA8FEu, 0x400000},
    {"iD L E", 0x024CAA72u, 0x400000},  // the English one
    {"iD L 15th", 0x024BD18Au, 0x400000},
    {"Spacey", 0x024C14F6u, 0x400000},
    {"iD", 0x00C907FAu, 0},
    {"iD Melody", 0x00C939EAu, 0},
    {"4U+", 0x024F6256u, 0x400000},
    {"4U", 0x024C680Au, 0x400000},
    {"Plus Color", 0x00C2F0ECu, 0},
    {"Hexagontchi", 0x00C4215Eu, 0},
    {"Meets", 0x49495053u, 0},
};
constexpr size_t MIN_FLAT_ROM_SIZE = 0x100000;    // an image with its vector table at offset 0 is at least 1 MB
constexpr size_t MIN_OFFSET_ROM_SIZE = 0x400010;  // ... and with the table at 0x400000 a little more than 4 MB
constexpr int ROMS_MAX = 32;                      // the Tamagotchi app's CARD_ROM_MAX
constexpr size_t LISTED_NAME = 17;                // the Tamagotchi app lists 16 characters of a name
constexpr const char *FLASH_ROM_PATH = "/flash/Built-in.bin";  // not a file: the Tamagotchi app's name for the "rom" partition's game
constexpr esp_partition_subtype_t ROM_SUBTYPE = (esp_partition_subtype_t)0x42;
constexpr uint8_t IMAGE_MAGIC = 0xE9;  // first byte of an app image

static const char *titleOf(size_t size, uint32_t vectorAtStart, uint32_t vectorAt4M) {
  for (const KnownRom &k : KNOWN_ROMS) {
    const bool offset = k.vectorOffset != 0;
    if (k.resetVector == (offset ? vectorAt4M : vectorAtStart) && size >= (offset ? MIN_OFFSET_ROM_SIZE : MIN_FLAT_ROM_SIZE))
      return k.title;
  }
  return nullptr;
}

// The ROMs the Tamagotchi app recognises by size and content instead of a reset vector (its tamago.cpp and e0c6.cpp do the same).
static const char *titleOfSmallRom(File &f, size_t size) {
  uint8_t v[4] = {0};
  if (size == 0xA0000) {  // Tama-Go: 640 KB, NMI $D26B and reset $CC00 at 3FFA
    f.seek(0x3FFA);
    f.read(v, 4);
    return v[0] == 0x6B && v[1] == 0xD2 && v[2] == 0x00 && v[3] == 0xCC ? "Tama-Go" : nullptr;
  }
  if (size == 0xC0000) {  // Tamagotchi Friends: 768 KB, NMI $D224 and reset $CC00 at FFFA
    f.seek(0xFFFA);
    f.read(v, 4);
    return v[0] == 0x24 && v[1] == 0xD2 && v[2] == 0x00 && v[3] == 0xCC ? "Friends" : nullptr;
  }
  if (size != 12288 && size != 16384)  // the first generation: 12-bit words stored big-endian in 16 bits
    return nullptr;
  f.seek(0);
  // Not supported (the owner, 26 November): the Digimon V1-V3 (they go to the Digicube) and Yasashii (eight keys). As in e0c6.cpp.
  if (f.read(v, 4) == 4 && ((v[0] == 0x05 && v[1] == 0x87 && v[2] == 0x0B && v[3] == 0x71) ||
                            (v[0] == 0x05 && v[1] == 0x5F && v[2] == 0x08 && v[3] == 0x63)))
    return nullptr;
  uint8_t buffer[512];
  f.seek(0);
  for (size_t done = 0; done < size;) {
    const size_t got = f.read(buffer, sizeof buffer);
    if (!got)
      return nullptr;
    for (size_t i = 0; i + 1 < got; i += 2) {
      if (buffer[i] & 0xF0)
        return nullptr;
    }
    done += got;
  }
  return "Classic";
}

// The families of the Epson games, by the Tamagotchi app's title: the version's name in its folder and on a row of its own.
struct Version {
  const char *title;
  uint8_t group;
  const char *name, *full;
};
static const Version VERSIONS[] = {
    {"iD L", BOARD_GROUP_IDL, "iD L", "iD L"},
    {"iD L E", BOARD_GROUP_IDL, "iD L E", "iD L E"},
    {"Spacey", BOARD_GROUP_IDL, "Spacey", "iD L Spacey"},
    {"iD L 15th", BOARD_GROUP_IDL, "15th", "iD L 15th"},
    {"iD", BOARD_GROUP_ID, "iD", "iD"},
    {"iD Melody", BOARD_GROUP_ID, "Melody", "iD Melody"},
    {"4U", BOARD_GROUP_4U, "4U", "4U"},
    {"4U+", BOARD_GROUP_4U, "4U+", "4U+"},
    {"Plus Color", BOARD_GROUP_PLUS_COLOR, "Plus Color", "Plus Color"},
    {"Hexagontchi", BOARD_GROUP_PLUS_COLOR, "Hexagontchi", "Hexagontchi"},
    {"P's", BOARD_GROUP_PS, "P's", "P's"},
};

// The Meets and On builds, by the word at BOARD_MEETS_BUILD_OFFSET (the same in the owner's translated copies of a build): the
// twelve dumps the owner has. A build not listed here is a Meets called by its file's name.
struct MeetsBuild {
  uint32_t word;
  uint8_t group;
  const char *name, *full, *build;
};
static const MeetsBuild MEETS_BUILDS[] = {
    {0x001DC8B0u, BOARD_GROUP_MEETS, "Fairy", "Meets Fairy", "v030"},
    {0x001DE300u, BOARD_GROUP_MEETS, "Magic", "Meets Magic", "v031"},
    {0x001DE64Cu, BOARD_GROUP_MEETS, "Magic", "Meets Magic", "v046"},
    {0x001DE85Cu, BOARD_GROUP_MEETS, "Magic", "Meets Magic", "v061"},
    {0x001E5C04u, BOARD_GROUP_MEETS, "Pastel", "Meets Pastel", "v055"},
    {0x001E3EC4u, BOARD_GROUP_MEETS, "Pastel", "Meets Pastel", "v059"},
    {0x001E3E44u, BOARD_GROUP_MEETS, "Sanrio", "Meets Sanrio", "v056"},
    {0x001E50CCu, BOARD_GROUP_MEETS, "Fantasy", "Meets Fantasy", "v047"},
    {0x001E4E44u, BOARD_GROUP_MEETS, "Sweets", "Meets Sweets", "v062"},
    {0x001E41C4u, BOARD_GROUP_ON, "Magic", "ON Magic", "v058"},
    {0x001E277Cu, BOARD_GROUP_ON, "Fairy", "ON Fairy", "v057"},
    {0x001DF164u, BOARD_GROUP_ON, "Wonder Garden", "ON Wonder Garden", "v063"},
};

static const MeetsBuild *meetsBuild(uint32_t word) {
  for (const MeetsBuild &b : MEETS_BUILDS) {
    if (b.word == word)
      return &b;
  }
  return nullptr;
}

uint8_t boardGameGroup(const char *title, const char *path, const uint8_t head[4], uint32_t build) {
  if (!strcmp(title, "Meets")) {
    const MeetsBuild *b = meetsBuild(build);
    return b ? b->group : BOARD_GROUP_MEETS;
  }
  for (const Version &v : VERSIONS) {
    if (!strcmp(title, v.title))
      return v.group;
  }
  if (strcmp(title, "Classic"))
    return BOARD_GROUP_NONE;
  return BOARD_GROUP_CLASSIC;
}

size_t boardRomEnding(const char *name) {
  const size_t length = strlen(name);
  if (length > 8 && !strcasecmp(name + length - 8, ".bin.sav"))
    return 8;
  return length > 4 && !strcasecmp(name + length - 4, ".bin") ? 4 : 0;
}

void boardGameFill(BoardGame *g, const char *title, const char *path, uint8_t group, uint32_t build) {
  memset(g, 0, sizeof *g);
  g->folder = boardFolderOf(path);
  const char *base = strrchr(path, '/');  // "/roms/My Tama.bin" -> "My Tama", "/roms/My Tama.bin.sav" -> "My Tama.sav"
  base = base ? base + 1 : path;
  const size_t ending = boardRomEnding(base);
  const char *mark = ending == 8 ? ".sav" : "";  // a tamaemu save beside its ".bin": the two rows must not read the same
  size_t length = strlen(base) - ending;
  if (length + strlen(mark) >= LISTED_NAME)
    length = LISTED_NAME - 1 - strlen(mark);
  memcpy(g->file, base, length);
  strcpy(g->file + length, mark);
  strlcpy(g->tag, title, sizeof g->tag);
  strlcpy(g->path, path, sizeof g->path);
  g->app = BOARD_APP_TAMA;
  g->group = group;
  g->version = BOARD_PIX_AS_LEFT;
  g->order = BOARD_ORDER_LAST;
  const char *name = nullptr, *full = nullptr;
  const MeetsBuild *b = !strcmp(title, "Meets") ? meetsBuild(build) : nullptr;
  if (b) {
    name = b->name;
    full = b->full;
    strlcpy(g->build, b->build, sizeof g->build);
    g->order = (uint8_t)(b - MEETS_BUILDS);
  }
  for (const Version &v : VERSIONS) {
    if (!name && !strcmp(title, v.title)) {
      name = v.name;
      full = v.full;
      g->order = (uint8_t)(&v - VERSIONS);
    }
  }
  if (!name && group == BOARD_GROUP_NONE)  // Tama-Go, Friends: the handheld is the name
    name = full = title;
  if (!name)  // a classic, a Meets build without a name: the file's
    name = full = g->file;
  strlcpy(g->name, name, sizeof g->name);
  strlcpy(g->full, full, sizeof g->full);
}

void boardGamesSort(BoardGame *games, int n) {
  for (int i = 1; i < n; i++) {  // insertion sort: stable, and the list is short
    const BoardGame moved = games[i];
    int j = i;
    while (j > 0 && games[j - 1].order > moved.order) {
      games[j] = games[j - 1];
      j--;
    }
    games[j] = moved;
  }
}

const char *boardGroupName(uint8_t group) {
  static const char *const NAMES[BOARD_GROUP_COUNT] = {"", "iD L", "iD", "4U", "Plus Color", "P's", "Meets", "ON", "Classic", "Smart", "Pix"};
  return group < BOARD_GROUP_COUNT ? NAMES[group] : "";
}

// ---- the card's own folders ------------------------------------------------------------------------------------------------------

struct BoardFolder {
  char name[24];
  uint8_t parent;  // the folder it is in, 0: /roms itself
};
static BoardFolder *folders = nullptr;  // in PSRAM where there is some: the Smart app has no internal RAM to spare
static int folderCount = 0;

// What boardMakeRomFolders puts in /roms: a folder for each family, in the list's order, and for the games of no family.
static const char *const ROM_FOLDERS[] = {"iD L", "iD", "4U", "Plus Color", "P's", "Meets", "ON", "Classic", "Tama-Go", "Friends"};

static bool isFolderView(uint8_t view) {
  return view > BOARD_VIEW_FOLDER && view - BOARD_VIEW_FOLDER <= folderCount;
}

static int folderDepth(int folder) {
  int depth = 0;
  for (; folder; folder = folders[folder - 1].parent)
    depth++;
  return depth;
}

static void folderPath(int folder, char *out, size_t size) {
  if (!folder) {
    strlcpy(out, "/roms", size);
    return;
  }
  folderPath(folders[folder - 1].parent, out, size);
  strlcat(out, "/", size);
  strlcat(out, folders[folder - 1].name, size);
}

// The folder called `name` (its first `length` characters) in folder `parent`, noted if it is new. 0: no room for it.
static uint8_t noteFolder(uint8_t parent, const char *name, size_t length) {
  if (!folders)
    return 0;
  if (length >= sizeof folders[0].name)
    length = sizeof folders[0].name - 1;
  for (int i = 0; i < folderCount; i++) {
    if (folders[i].parent == parent && strlen(folders[i].name) == length && !strncasecmp(folders[i].name, name, length))
      return (uint8_t)(i + 1);
  }
  if (folderCount >= BOARD_FOLDERS_MAX)
    return 0;
  BoardFolder &f = folders[folderCount++];
  memcpy(f.name, name, length);
  f.name[length] = 0;
  f.parent = parent;
  return (uint8_t)folderCount;
}

uint8_t boardFolderOf(const char *path) {
  if (strncasecmp(path, "/roms/", 6))
    return 0;
  uint8_t folder = 0;
  for (const char *p = path + 6, *slash; (slash = strchr(p, '/')); p = slash + 1) {
    const uint8_t inner = noteFolder(folder, p, (size_t)(slash - p));
    if (!inner)  // no room: its games count as the folder's it is in
      break;
    folder = inner;
  }
  return folder;
}

int boardFolderCount() {
  return folderCount;
}

uint8_t boardGameView(const BoardGame &g) {
  return g.folder ? (uint8_t)(BOARD_VIEW_FOLDER + g.folder) : g.group;
}

const char *boardViewName(uint8_t view) {
  if (isFolderView(view))
    return folders[view - BOARD_VIEW_FOLDER - 1].name;
  return boardGroupName(view);
}

uint8_t boardViewParent(uint8_t view) {
  if (!isFolderView(view))
    return BOARD_GROUP_NONE;  // a family's games: back to the top level
  const uint8_t parent = folders[view - BOARD_VIEW_FOLDER - 1].parent;
  return parent ? (uint8_t)(BOARD_VIEW_FOLDER + parent) : BOARD_GROUP_NONE;
}

bool boardViewHolds(uint8_t view, uint8_t gameView) {
  if (gameView == view)
    return true;
  if (!isFolderView(view))
    return false;
  for (uint8_t v = boardViewParent(gameView); v; v = boardViewParent(v)) {
    if (v == view)
      return true;
  }
  return false;
}

// The game pictures the last boardScanCard walked past, as hashes of their paths: a list tells a game without a picture without
// opening a file for it (an SD open for every row moved over made the game list lag, 19 November).
constexpr int KNOWN_PREVIEWS_MAX = 64;
static uint32_t *knownPreviews = nullptr;  // (with strayPreviews: taken with the folder table in boardScanCard, in PSRAM where there is any. As statics
                                           // the two cost 1 KB of internal RAM in every app, and the Smart app, which has none to spare, no longer linked)
static int knownPreviewCount = 0;
static bool knownPreviewsComplete = false;  // false: no scan yet, one stopped early, or too many pictures: a picture not noted may exist

static uint32_t pathHash(const char *path) {
  uint32_t h = 2166136261u;
  while (*path)
    h = (h ^ (uint8_t)*path++) * 16777619u;
  return h;
}

// Pictures still beside their games (where they were kept until 22 November), moved into BOARD_PREVIEW_FOLDER after the scan.
constexpr int STRAY_PREVIEWS_MAX = 8;  // more than this: the rest move at the next scan
constexpr size_t STRAY_PATH_BYTES = 96;
static char (*strayPreviews)[STRAY_PATH_BYTES] = nullptr;
static int strayPreviewCount = 0;
static void moveStrayPreviews();

static void notePreview(const char *path) {
  const size_t length = strlen(path);
  if (length <= 4 || strcasecmp(path + length - 4, ".prv") || !knownPreviews || !strayPreviews)
    return;
  if (strncasecmp(path, BOARD_PREVIEW_FOLDER "/", strlen(BOARD_PREVIEW_FOLDER) + 1)) {
    if (strayPreviewCount < STRAY_PREVIEWS_MAX && length < STRAY_PATH_BYTES)
      strlcpy(strayPreviews[strayPreviewCount++], path, STRAY_PATH_BYTES);
    return;
  }
  if (knownPreviewCount < KNOWN_PREVIEWS_MAX)
    knownPreviews[knownPreviewCount++] = pathHash(path);
  else
    knownPreviewsComplete = false;
}

static bool endsWith(const char *name, const char *ending) {
  const size_t n = strlen(name), e = strlen(ending);
  return n > e && !strcasecmp(name + n - e, ending);
}

// One folder's files, noting the folders in it when `noteInner`. False: `onFile` asked to stop. The folder is read by name
// (readdir): the SD library's openNextFile opens every file it lists, about 24 ms each, and the game list took seconds to open
// (111 files on the owner's card, 20 November). Only the files `onFile` is for are opened: those ending in `onlyEnding`, or all.
static bool scanFolder(const char *dir, uint8_t folder, bool noteInner, bool (*onFile)(File &f, void *context), void *context,
                       const char *onlyEnding) {
  char full[112];
  snprintf(full, sizeof full, "%s%s", BOARD_SD_MOUNT, strcmp(dir, "/") ? dir : "");
  DIR *d = opendir(full);
  if (!d)
    return true;
  bool going = true;
  char path[112];
  for (const struct dirent *e = readdir(d); e && going; e = readdir(d)) {
    const char *name = e->d_name;
    if (name[0] == '.')  // hidden files, and a Mac's "._" shadows of the real ones
      continue;
    if (e->d_type == DT_DIR) {
      if (noteInner && strcasecmp(name, "System Volume Information"))
        noteFolder(folder, name, strlen(name));
      continue;
    }
    snprintf(path, sizeof path, "%s/%s", strcmp(dir, "/") ? dir : "", name);
    notePreview(path);
    if (onlyEnding && !endsWith(name, onlyEnding) && !(boardRomEnding(name) == 8 && !strcasecmp(onlyEnding, ".bin")))
      continue;  // (a list of games takes the tamaemu saves too: board_games.h)
    File f = SD.open(path);
    if (f) {
      going = onFile(f, context);
      f.close();
    }
  }
  closedir(d);
  return going;
}

void boardScanCard(bool (*onFile)(File &f, void *context), void *context, const char *onlyEnding) {
  if (!folders)
    folders = (BoardFolder *)heap_caps_malloc(BOARD_FOLDERS_MAX * sizeof *folders, MALLOC_CAP_SPIRAM);
  if (!folders)  // a board without PSRAM
    folders = (BoardFolder *)malloc(BOARD_FOLDERS_MAX * sizeof *folders);
  if (!knownPreviews) {
    knownPreviews = (uint32_t *)heap_caps_malloc(KNOWN_PREVIEWS_MAX * sizeof *knownPreviews, MALLOC_CAP_SPIRAM);
    if (!knownPreviews)
      knownPreviews = (uint32_t *)malloc(KNOWN_PREVIEWS_MAX * sizeof *knownPreviews);
  }
  if (!strayPreviews) {
    strayPreviews = (char (*)[STRAY_PATH_BYTES])heap_caps_malloc(STRAY_PREVIEWS_MAX * STRAY_PATH_BYTES, MALLOC_CAP_SPIRAM);
    if (!strayPreviews)
      strayPreviews = (char (*)[STRAY_PATH_BYTES])malloc(STRAY_PREVIEWS_MAX * STRAY_PATH_BYTES);
  }
  folderCount = 0;
  knownPreviewCount = 0;
  knownPreviewsComplete = false;
  strayPreviewCount = 0;
  if (!scanFolder("/", 0, false, onFile, context, onlyEnding) || !scanFolder("/roms", 0, true, onFile, context, onlyEnding))
    return;
  char path[96];
  for (int i = 1; i <= folderCount; i++) {  // folderCount grows as the folders inside are noted: one level after another
    folderPath(i, path, sizeof path);
    if (!scanFolder(path, (uint8_t)i, folderDepth(i) < BOARD_FOLDER_DEPTH, onFile, context, onlyEnding))
      return;
  }
  moveStrayPreviews();
  if (!scanFolder(BOARD_PREVIEW_FOLDER, 0, false, onFile, context, onlyEnding))
    return;
  knownPreviewsComplete = knownPreviews && knownPreviewCount < KNOWN_PREVIEWS_MAX;
}

bool boardPreviewMaybe(const BoardGame &g) {
  if (!knownPreviewsComplete)
    return true;
  char path[96];
  boardPreviewPath(g, path, sizeof path);
  const uint32_t h = pathHash(path);
  for (int i = 0; i < knownPreviewCount; i++) {
    if (knownPreviews[i] == h)
      return true;
  }
  return false;
}

void boardMakeRomFolders() {
  File roms = SD.open("/roms");
  if (roms && roms.isDirectory()) {  // the owner's folders are the owner's: only a /roms with none gets the starting set
    for (File f = roms.openNextFile(); f; f = roms.openNextFile()) {
      const bool folder = f.isDirectory() && f.name()[0] != '.';
      f.close();
      if (folder) {
        roms.close();
        return;
      }
    }
  }
  if (roms)
    roms.close();
  else if (!SD.mkdir("/roms"))
    return;
  char path[32];
  for (const char *name : ROM_FOLDERS) {
    snprintf(path, sizeof path, "/roms/%s", name);
    SD.mkdir(path);
  }
  Serial.println("[roms] made /roms and a folder for each family");
}

// ---- game pictures -------------------------------------------------------------------------------------------------------------------

static const uint8_t PREVIEW_MAGIC[4] = {'T', 'P', 'V', '1'};

void boardPreviewPathOf(const char *romPath, char *out, size_t size) {
  if (!strcmp(romPath, FLASH_ROM_PATH))
    romPath = "/Built-in.bin";
  const char *name = romPath[0] == '/' ? romPath + 1 : romPath;
  if (!strncasecmp(name, "roms/", 5))
    name += 5;
  snprintf(out, size, "%s/%s", BOARD_PREVIEW_FOLDER, name);
  for (char *c = out + strlen(BOARD_PREVIEW_FOLDER) + 1; *c; c++) {
    if (*c == '/')
      *c = '_';  // one folder for every picture: the game's folders become part of its name
  }
  const size_t length = strlen(out);
  if (length > 4 && !strcasecmp(out + length - 4, ".bin"))
    out[length - 4] = 0;
  strlcat(out, ".prv", size);
}

void boardPreviewPath(const BoardGame &g, char *out, size_t size) {
  boardPreviewPathOf(g.path[0] ? g.path : g.app == BOARD_APP_SMART ? "/smart.bin" : "/pix.bin", out, size);
}

// The pictures notePreview found beside their games go into the pictures' folder (one already there for the same game wins).
static void moveStrayPreviews() {
  if (!strayPreviewCount)
    return;
  if (!SD.exists(BOARD_PREVIEW_FOLDER))
    SD.mkdir(BOARD_PREVIEW_FOLDER);
  char romPath[96], to[96];
  for (int i = 0; i < strayPreviewCount; i++) {
    const char *from = strayPreviews[i];
    strlcpy(romPath, from, sizeof romPath);
    strcpy(romPath + strlen(romPath) - 4, ".bin");  // "<game>.prv" belonged to "<game>.bin"
    boardPreviewPathOf(romPath, to, sizeof to);
    const bool moved = SD.exists(to) ? SD.remove(from) : SD.rename(from, to);
    Serial.printf("[roms] game picture %s -> %s%s\n", from, to, moved ? "" : ": COULD NOT MOVE");
  }
  strayPreviewCount = 0;
}

bool boardPreviewSave(const char *romPath, const uint16_t *image, int w, int h) {
  if (w <= 0 || h <= 0)
    return false;
  char path[96];
  boardPreviewPathOf(romPath, path, sizeof path);
  if (!SD.exists(BOARD_PREVIEW_FOLDER))
    SD.mkdir(BOARD_PREVIEW_FOLDER);
  uint16_t row[BOARD_PREVIEW_SIZE];
  File f = SD.open(path, FILE_WRITE);
  if (!f)
    return false;
  const uint16_t size[2] = {BOARD_PREVIEW_SIZE, BOARD_PREVIEW_SIZE};
  bool ok = f.write(PREVIEW_MAGIC, 4) == 4 && f.write((const uint8_t *)size, 4) == 4;
  for (int y = 0; y < BOARD_PREVIEW_SIZE && ok; y++) {  // nearest pixel: the handheld's pixels stay sharp
    const uint16_t *source = image + (size_t)(y * h / BOARD_PREVIEW_SIZE) * w;
    for (int x = 0; x < BOARD_PREVIEW_SIZE; x++)
      row[x] = source[x * w / BOARD_PREVIEW_SIZE];
    ok = f.write((const uint8_t *)row, sizeof row) == sizeof row;
  }
  f.close();
  return ok;
}

bool boardPreviewLoad(const BoardGame &g, uint16_t *image) {
  char path[96];
  boardPreviewPath(g, path, sizeof path);
  File f = SD.open(path, FILE_READ);
  if (!f)
    return false;
  uint8_t head[8];
  const size_t bytes = (size_t)BOARD_PREVIEW_SIZE * BOARD_PREVIEW_SIZE * 2;
  const bool ok = f.read(head, 8) == 8 && !memcmp(head, PREVIEW_MAGIC, 4) && head[4] == BOARD_PREVIEW_SIZE && head[6] == BOARD_PREVIEW_SIZE &&
                  f.read((uint8_t *)image, bytes) == bytes;
  f.close();
  return ok;
}

// ---- what the list shows -----------------------------------------------------------------------------------------------------------

int boardGroupSize(const uint8_t *groupOf, int n, uint8_t group) {
  int size = 0;
  for (int i = 0; i < n; i++)
    size += boardViewHolds(group, groupOf[i]);
  return size;
}

// A family's or folder's place in a view: its own row with two or more games, its one game's row, nothing when it is empty.
static void addViewRow(const uint8_t *groupOf, int n, uint8_t view, int16_t *rows, int *count, int max) {
  const int size = boardGroupSize(groupOf, n, view);
  if (size >= 2 && *count < max) {
    rows[(*count)++] = (int16_t)-view;
  } else if (size == 1) {
    for (int i = 0; i < n && *count < max; i++) {
      if (boardViewHolds(view, groupOf[i]))
        rows[(*count)++] = (int16_t)i;
    }
  }
}

static bool namedAsFamily(const char *name) {
  for (uint8_t g = BOARD_GROUP_NONE + 1; g < BOARD_GROUP_COUNT; g++) {
    if (!strcasecmp(name, boardGroupName(g)))
      return true;
  }
  return false;
}

int boardGamesView(const uint8_t *groupOf, int n, uint8_t open, int16_t *rows, int max) {
  int count = 0;
  if (isFolderView(open)) {  // a card folder: the folders in it, then its games
    for (int f = 1; f <= folderCount; f++) {
      if (folders[f - 1].parent == open - BOARD_VIEW_FOLDER)
        addViewRow(groupOf, n, (uint8_t)(BOARD_VIEW_FOLDER + f), rows, &count, max);
    }
  }
  if (open != BOARD_GROUP_NONE) {
    for (int i = 0; i < n && count < max; i++) {
      if (groupOf[i] == open)
        rows[count++] = (int16_t)i;
    }
    return count;
  }
  for (uint8_t g = BOARD_GROUP_NONE + 1; g < BOARD_GROUP_COUNT; g++) {
    if (g == BOARD_GROUP_SMART) {  // after the ROMs' families: the card's other folders, then the games of no family; then the apps
      for (int f = 1; f <= folderCount; f++) {
        if (!folders[f - 1].parent && !namedAsFamily(folders[f - 1].name))
          addViewRow(groupOf, n, (uint8_t)(BOARD_VIEW_FOLDER + f), rows, &count, max);
      }
      for (int i = 0; i < n && count < max; i++) {
        if (groupOf[i] == BOARD_GROUP_NONE)
          rows[count++] = (int16_t)i;
      }
    }
    addViewRow(groupOf, n, g, rows, &count, max);
    for (int f = 1; f <= folderCount; f++) {  // a folder named as the family stands beside it
      if (!folders[f - 1].parent && !strcasecmp(folders[f - 1].name, boardGroupName(g)))
        addViewRow(groupOf, n, (uint8_t)(BOARD_VIEW_FOLDER + f), rows, &count, max);
    }
  }
  return count;
}

void boardGamesRowText(const BoardGame *games, int n, int16_t row, uint8_t open, char *name, size_t nameSize, char *tag, size_t tagSize) {
  if (row < 0) {
    const uint8_t view = (uint8_t)-row;
    int size = 0;
    for (int i = 0; i < n; i++)
      size += boardViewHolds(view, boardGameView(games[i]));
    strlcpy(name, boardViewName(view), nameSize);
    snprintf(tag, tagSize, isFolderView(view) ? "%d games >" : "%d versions >", size);
    return;
  }
  const BoardGame &g = games[row];
  const bool inFamily = open != BOARD_GROUP_NONE && open < BOARD_GROUP_COUNT;  // its family's name is the title: the short name
  const char *shown = inFamily ? g.name : g.full;
  strlcpy(name, shown, nameSize);
  tag[0] = 0;
  // A tamaemu save (board_games.h) has its game's name, in its game's list, and "Emu" at the end of the row (the owner, 4 December:
  // the save and the ".bin" beside it could not be told apart). It is no twin of the ".bin": that row stays as it was.
  const bool emu = boardRomEnding(g.path) == 8;
  bool twin = false, sameBuild = false;  // another row reads the same: each says its firmware version, or (the same build) its file
  for (int i = 0; i < n; i++) {
    if (i != row && boardGameView(games[i]) == boardGameView(g) && !strcmp(inFamily ? games[i].name : games[i].full, shown) &&
        (boardRomEnding(games[i].path) == 8) == emu) {
      twin = true;
      if (!g.build[0] || !strcmp(games[i].build, g.build))
        sameBuild = true;
    }
  }
  if (twin)
    strlcpy(tag, sameBuild ? g.file : g.build, tagSize);
  else if (emu)
    strlcpy(tag, "Emu", tagSize);
  if (!tag[0] && g.file[0] && !strcmp(g.name, g.file))  // called by its file: say what it is
    strlcpy(tag, g.tag, tagSize);
}

static void add(BoardGame *out, int *count, const char *path, const char *title, const uint8_t head[4], uint32_t build) {
  boardGameFill(&out[(*count)++], title, path, boardGameGroup(title, path, head, build), build);
}

struct ScanTarget {
  BoardGame *out;
  int *count;
  int max;
  void (*progress)(int filesSeen, int gamesFound);
  int seen;
};

static bool listRomFile(File &f, void *context) {
  ScanTarget &t = *(ScanTarget *)context;
  t.seen++;
  const char *name = f.name();
  const size_t ending = boardRomEnding(name);
  if (ending && strlen(f.path()) < sizeof t.out[0].path) {
    uint32_t vectorAtStart = 0, vectorAt4M = 0;
    const size_t size = f.size();
    if (size >= 4) {
      f.seek(0);
      f.read((uint8_t *)&vectorAtStart, 4);
    }
    if (size >= 0x400004) {
      f.seek(0x400000);
      f.read((uint8_t *)&vectorAt4M, 4);
    }
    const char *title = titleOf(size, vectorAtStart, vectorAt4M);
    if (!title && ending == 4)  // (a ".bin.sav" is a game only where the save is part of the flash: board_games.h)
      title = titleOfSmallRom(f, size);
    uint32_t build = 0;
    if (title && !strcmp(title, "Meets") && size >= BOARD_MEETS_BUILD_OFFSET + 4) {
      f.seek(BOARD_MEETS_BUILD_OFFSET);
      f.read((uint8_t *)&build, 4);
    }
    if (title)  // files that are not a ROM the Tamagotchi app knows are not listed
      add(t.out, t.count, f.path(), title, (const uint8_t *)&vectorAtStart, build);
  }
  if (t.progress)
    t.progress(t.seen, *t.count);
  return *t.count < t.max;
}

// An app's slot, only if an app image is really in it. The Pix slot (app2) has been part of other areas (the end of app0, then the
// end of "smartrom") and may still hold what they left: there the image's description block must be readable too (as the Tamagotchi app checks it).
static const esp_partition_t *appPartition(BoardApp app) {
  const esp_partition_subtype_t subtype = app == BOARD_APP_SMART ? ESP_PARTITION_SUBTYPE_APP_OTA_1
                                          : app == BOARD_APP_PIX ? ESP_PARTITION_SUBTYPE_APP_OTA_2
                                                                 : ESP_PARTITION_SUBTYPE_APP_OTA_0;
  const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_APP, subtype, NULL);
  uint8_t first = 0;
  if (!p || esp_partition_read(p, 0, &first, 1) != ESP_OK || first != IMAGE_MAGIC)
    return NULL;
  esp_app_desc_t description;
  if (app == BOARD_APP_PIX && esp_ota_get_partition_description(p, &description) != ESP_OK)
    return NULL;
  return p;
}

int boardGamesList(BoardGame *out, int max, void (*progress)(int filesSeen, int gamesFound)) {
  int count = 0;
  const int romsMax = min(max, ROMS_MAX);
  const esp_partition_t *rom = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ROM_SUBTYPE, "rom");
  uint32_t vectorAtStart = 0, vectorAt4M = 0;
  if (rom && count < romsMax && esp_partition_read(rom, 0, &vectorAtStart, 4) == ESP_OK) {
    if (rom->size >= 0x400004)
      esp_partition_read(rom, 0x400000, &vectorAt4M, 4);
    const char *title = titleOf(rom->size, vectorAtStart, vectorAt4M);
    if (title)
      add(out, &count, FLASH_ROM_PATH, title, (const uint8_t *)&vectorAtStart, 0);
  }
  ScanTarget target = {out, &count, romsMax, progress, 0};
  if (count < romsMax)
    boardScanCard(listRomFile, &target, ".bin");
  boardGamesAddApps(out, &count, max, boardPixFiles());
  boardGamesSort(out, count);
  return count;
}

// The Pix app's games, as its game.cpp has them: the "pxgame" choice is the index here.
struct PixVersion {
  const char *name, *path;
};
static const PixVersion PIX_VERSIONS[] = {{"Pix Party", "/pix_party.bin"}, {"Pix", "/pix_v3.bin"}};
constexpr const char *PIX_GAME_KEY = "pxgame";
constexpr const char *SMART_ROM_PATH = "/smart.bin";  // the Smart app's ROM (its romcache.cpp)

uint8_t boardPixFiles() {
  uint8_t files = 0;
  for (int i = 0; i < 2; i++) {
    if (SD.exists(PIX_VERSIONS[i].path))
      files |= (uint8_t)(1 << i);
  }
  if (SD.exists(SMART_ROM_PATH))
    files |= BOARD_SMART_ROM;
  return files;
}

static void addApp(BoardGame *out, int *count, BoardApp app, const char *name, uint8_t version, const char *path) {
  BoardGame &g = out[(*count)++];
  memset(&g, 0, sizeof g);
  strlcpy(g.name, name, sizeof g.name);
  strlcpy(g.full, name, sizeof g.full);
  strlcpy(g.tag, app == BOARD_APP_SMART ? "Smart" : "Pix", sizeof g.tag);
  strlcpy(g.path, path, sizeof g.path);
  g.app = app;
  g.group = app == BOARD_APP_SMART ? BOARD_GROUP_SMART : BOARD_GROUP_PIX;
  g.version = version;
  g.order = version;  // Pix Party before Pix
}

void boardGamesAddApps(BoardGame *out, int *count, int max, uint8_t pixFiles) {
  // An app is listed for its ROM on the card, as every other game is: installed but without the file it has no row. (The Pix had a
  // plain "Pix" row then and the Smart its row whatever the card held: both only led to the app's "no ROM" screen. The owner, 30 November.)
  if ((pixFiles & BOARD_SMART_ROM) && *count < max && appPartition(BOARD_APP_SMART))
    addApp(out, count, BOARD_APP_SMART, "Smart", BOARD_PIX_AS_LEFT, "");
  if (!(pixFiles & (BOARD_PIX_PARTY | BOARD_PIX_V3)) || !appPartition(BOARD_APP_PIX))
    return;
  for (int i = 0; i < 2; i++) {
    if ((pixFiles & (1 << i)) && *count < max)
      addApp(out, count, BOARD_APP_PIX, PIX_VERSIONS[i].name, (uint8_t)i, PIX_VERSIONS[i].path);
  }
}

bool boardGamesInstalled(const BoardGame &game) {
  return appPartition(game.app) != NULL;
}

bool boardUsbHandOver(Preferences &prefs, uint8_t from) {
  const esp_partition_t *p = appPartition(BOARD_APP_TAMA);
  if (!p || esp_ota_set_boot_partition(p) != ESP_OK)
    return false;
  prefs.putUChar(BOARD_USB_FROM_KEY, from);
  return true;
}

bool boardUsbHandBack(uint8_t from) {
  const esp_partition_t *p = NULL;
  if (from == BOARD_USB_FROM_SMART || from == BOARD_USB_FROM_PIX) {
    p = appPartition(from == BOARD_USB_FROM_SMART ? BOARD_APP_SMART : BOARD_APP_PIX);
  } else if (from == BOARD_USB_FROM_MEETS) {  // the Meets / On app (app3): an image must really be there, as for the Pix slot
    p = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_3, NULL);
    uint8_t first = 0;
    esp_app_desc_t description;
    if (p && (esp_partition_read(p, 0, &first, 1) != ESP_OK || first != IMAGE_MAGIC ||
              esp_ota_get_partition_description(p, &description) != ESP_OK))
      p = NULL;
  }
  return p && esp_ota_set_boot_partition(p) == ESP_OK;
}

bool boardGamesStart(const BoardGame &game, Preferences &prefs) {
  const esp_partition_t *p = appPartition(game.app);
  if (!p || esp_ota_set_boot_partition(p) != ESP_OK)
    return false;
  prefs.putBool("pickgame", false);  // straight into the game: the list has been shown here
  prefs.putBool("fromsmart", false);
  prefs.putBool("frompix", false);
  if (game.app == BOARD_APP_PIX && game.version != BOARD_PIX_AS_LEFT)
    prefs.putUChar(PIX_GAME_KEY, game.version);  // which of its games the Pix app starts (its game.cpp reads this)
  // A ROM other than the one the Tamagotchi app played last starts with a reset-button press, as when that app switches games
  // itself (its lifecycleBootPick); the one it played last goes on from where it was left.
  if (game.app == BOARD_APP_TAMA && prefs.getString("sdpath", "") != game.path) {
    prefs.putString("sdpath", game.path);
    prefs.putBool("rst", true);
  }
  return true;
}
