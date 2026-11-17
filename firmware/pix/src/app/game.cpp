#include "game.h"

#include <Preferences.h>

constexpr const char *GAME_KEY = "pxgame";
static const PixGame GAMES[] = {
    {"Pix Party", "/pix_party.bin", "/pix.sav", ""},
    {"Pix", "/pix_v3.bin", "/pix_v3.sav", "3"},
};
constexpr int GAME_COUNT = sizeof GAMES / sizeof GAMES[0];
static int chosen = 0;

void gameBegin() {
  Preferences p;  // its own handle: pix.ino opens the shared one after the card (read-only here; no namespace yet reads as 0)
  if (p.begin("tama", true)) {
    chosen = p.getUChar(GAME_KEY, 0);
    p.end();
  }
  if (chosen < 0 || chosen >= GAME_COUNT)
    chosen = 0;
}

const PixGame &game() {
  return GAMES[chosen];
}
int gameIndex() {
  return chosen;
}
int gameCount() {
  return GAME_COUNT;
}
const PixGame &gameAt(int index) {
  return GAMES[index < 0 || index >= GAME_COUNT ? 0 : index];
}

void gameChoose(int index) {
  if (index < 0 || index >= GAME_COUNT)
    return;
  Preferences p;
  if (p.begin("tama", false)) {
    p.putUChar(GAME_KEY, (uint8_t)index);
    p.end();
  }
}

const char *gameKey(const char *base) {
  static char keys[4][16];  // NVS keys are 15 characters at most
  static int next = 0;
  char *key = keys[next];
  next = (next + 1) % 4;
  snprintf(key, sizeof keys[0], "%s%s", base, GAMES[chosen].keyTail);
  return key;
}
