#include "game.h"

#include "../core/pc_waitfix.h"
#include "bezel.h"
#include "core_exports.h"
#include "display.h"
#include "romcard.h"

// Plus Color: native redraws are charged 175% of their counted cycles, measured against the full timing model
// (core/inc/cpu.h tm_set) and a real unit on 2026-10-17.
constexpr uint16_t PLUS_COLOR_REDRAW_PERCENT = 175;

const GameConfig GAME_CONFIGS[7] = {
    // Plus Color: real instruction and memory timing (C33 PE manual cycle counts, waits measured against a real unit),
    // redraws at 175%, link 25 / 35 ms (pulse protocol).
    {"Plus Color", 2, PLUS_COLOR_REDRAW_PERCENT, {1, 3, 7, 1, 7, 1, 10, 2, 0}, 25000, 35000, 25000, 35000},
    // iD L: 1 cycle per instruction, redraws at 100%. Link 4 / 8 ms for the connect handshake (its 40 ms request has to
    // start within ~20 ms of the beacon's end or it lands on the other board's own transmission), relaxed to 25 / 35 ms
    // for the image exchange that follows.
    {"IDLE", 1, 100, {0, 0, 0, 0, 0, 0, 0, 0, 0}, 4000, 8000, 25000, 35000},
    // P's: starts as a copy of IDLE's values (same 18.432 MHz clock and engine) but is its own row so they can be tuned apart.
    {"P's", 1, 100, {0, 0, 0, 0, 0, 0, 0, 0, 0}, 4000, 8000, 25000, 35000},
    // Meets: its own ARM core runs it (meets_glue.cpp); only the screen / brightness / bezel settings of this row matter.
    {"Meets", 0, 100, {0, 0, 0, 0, 0, 0, 0, 0, 0}, 4000, 8000, 25000, 35000},
    // iD L 15th, Princess Spacey, iD, iD Melody, 4U, 4U+: IDLE's values, with the native renderer of their own layout (HLE_LAYOUTS in core/inc/hle.h).
    {"iD / 4U", 1, 100, {0, 0, 0, 0, 0, 0, 0, 0, 0}, 4000, 8000, 25000, 35000},
    // Tama-Go: its own 6502 core (tamago.cpp); only the brightness / bezel settings of this row matter.
    {"Tama-Go", 0, 100, {0, 0, 0, 0, 0, 0, 0, 0, 0}, 4000, 8000, 25000, 35000},
    // First-generation handhelds: their own E0C6 core (e0c6.cpp); only the brightness / bezel settings of this row matter.
    {"Classic", 0, 100, {0, 0, 0, 0, 0, 0, 0, 0, 0}, 4000, 8000, 25000, 35000},
};

CurrentGame game;
GameSettings gameSettings = {SCREEN_TIMER, 3, 1};

void gameSelect(const char *path) {
  strlcpy(game.path, path, sizeof game.path);
  romLabelOf(path, game.label, sizeof game.label);
  game.hash = romPathHash(path);
}

void gameSetProfile(int profile) {
  const RomProfile &p = ROM_PROFILES[profile];
  game.profile = profile;
  game.configRow = p.configRow;
  game.isIdlFamily = strncmp(p.device, "plus-color", 10) != 0;
  game.isMeets = !strcmp(p.device, "meets");
  game.isTamago = !strcmp(p.device, "tamago") || !strcmp(p.device, "friends");
  game.isE0c6 = !strcmp(p.device, "e0c6");
}

const char *gameName() {
  return game.label;
}

bool gameIsIdl() {
  return game.profile >= 0 && !strncmp(ROM_PROFILES[game.profile].device, "idl", 3);  // with the 15th and Princess Spacey: their stores are the same
}

bool gameIsId() {
  return game.profile >= 0 && (!strcmp(ROM_PROFILES[game.profile].device, "id") || !strcmp(ROM_PROFILES[game.profile].device, "id-melody"));
}

bool gameIs4U() {
  return game.profile >= 0 && !strncmp(ROM_PROFILES[game.profile].device, "4u", 2);
}

bool gameIsPs() {
  return game.profile >= 0 && !strcmp(ROM_PROFILES[game.profile].device, "ps");
}

// "scr<hash>", "brt<hash>", ...: one NVS key per setting and ROM.
static const char *settingKey(const char *name) {
  static char key[24];
  snprintf(key, sizeof key, "%s%08x", name, (unsigned)game.hash);
  return key;
}

void gameSaveSetting(const char *name, uint8_t value) {
  prefs.putUChar(settingKey(name), value);
}

// The border ("bez") and its brightness ("bzl") are kept per game, or, with "bzall" set (Settings > Border for: All games), once for the
// whole board under the bare names.
bool gameBorderShared() {
  return prefs.getUChar("bzall", 0) != 0;
}

void gameSaveBorder(const char *name, uint8_t value) {
  if (gameBorderShared())
    prefs.putUChar(name, value);
  else
    gameSaveSetting(name, value);
}

// Switching keeps what is on screen: the border shown now becomes the shared one, or this game's own.
void gameSetBorderShared(bool shared) {
  prefs.putUChar("bzall", shared ? 1 : 0);
  gameSaveBorder("bez", bezelTheme);
  gameSaveBorder("bzl", bezelLevel);
}

void gameApplyConfig() {
  const GameConfig &c = GAME_CONFIGS[game.configRow];
  E->hle = c.hle;
  if (game.configRow == CONFIG_ID_4U && !hle_select_layout(ROM_PROFILES[game.profile].device))
    E->hle = 0;  // looking for a renderer the ROM doesn't have costs more than half of the emulator's time
  // The 4U family talks to its NFC chip all the time, which the board link would take for the Link screen: the radio kept
  // starting and stopping, took the CPU's time and the memory screenshots need.
  if (E->dev.nfc_pn512)
    E->auto_link = false;
  E->hle_pct = c.hlePercent;
  E->hle_quick = 0;
  tm_set(c.timing[0], c.timing[1], c.timing[2], c.timing[3], c.timing[4], c.timing[5], c.timing[6], c.timing[7],
         c.timing[8]);
  link_slack_us = c.linkSlackUs;
  link_lead_us = c.linkLeadUs;

  gameSettings.screenMode = prefs.getUChar(settingKey("scr"), SCREEN_TIMER);
  E->stay_awake = gameSettings.screenMode == SCREEN_ALWAYS_ON;
  const bool borderShared = gameBorderShared();
  bezelTheme = prefs.getUChar(borderShared ? "bez" : settingKey("bez"), 0);
  if (bezelTheme >= BEZEL_COUNT)
    bezelTheme = 0;
  bezelDirty = true;
  // "bzl": index into the five levels (20..100%). The older "bzd" counted from 60% (60, 80, 100): taken over as it was.
  const uint8_t oldLevel = prefs.getUChar(settingKey("bzd"), 1);  // (settingKey's text is overwritten by its next call)
  bezelLevel = prefs.getUChar(borderShared ? "bzl" : settingKey("bzl"), oldLevel + 2);
  if (bezelLevel >= BEZEL_LEVEL_COUNT)
    bezelLevel = 3;
  gameSettings.brightness = prefs.getUChar(settingKey("brt"), 3);
  if (gameSettings.brightness < BRIGHTNESS_MIN || gameSettings.brightness > BRIGHTNESS_MAX)
    gameSettings.brightness = 3;
  gfx->setBrightness((uint8_t)(gameSettings.brightness * 51));
  // "mts" = Manually select time (1: the firmware never touches the game's clock). Games that had the older "tft" (follow) switched off stay manual.
  const uint8_t legacyFollow = prefs.getUChar(settingKey("tft"), 1);
  gameSettings.followTime = prefs.getUChar(settingKey("mts"), legacyFollow ? 0 : 1) ? 0 : 1;

  Serial.printf("[game] %s: hle %u, redraw %u%%, timing model %s, link slack %u / lead %u us, screen %s\n", c.name,
                c.hle, c.hlePercent, c.timing[0] ? "on" : "off", (unsigned)c.linkSlackUs, (unsigned)c.linkLeadUs,
                gameSettings.screenMode ? "always on" : "timer");
}

// Plus Color's clock "Please wait" bubble (see core/pc_waitfix.h) is patched in the ROM overlay at boot, never on the card.
void gameApplyRomPatches() {
  if (strcmp(E->dev.name, "plus-color") != 0)
    return;
  if (memcmp(rom_ptr(E, PCWF_STUB_OFF), pcwf_orig, sizeof pcwf_orig) != 0)
    return;  // not the ROM this was made for (or already patched)
  for (size_t i = 0; i < sizeof pcwf_new; i++) {
    if (rom_ptr(E, PCWF_NEW_OFF)[i] != 0xFF)
      return;  // the free area is not free
  }
  uint8_t *stub = rom_wptr(E, PCWF_STUB_OFF), *block = rom_wptr(E, PCWF_NEW_OFF);
  if (!stub || !block) {
    Serial.println("[rom] wait-screen text patch: no memory");
    return;
  }
  memcpy(stub, pcwf_stub, sizeof pcwf_stub);
  memcpy(block, pcwf_new, sizeof pcwf_new);
  for (uint32_t offset : {PCWF_STUB_OFF, PCWF_NEW_OFF}) {  // rom_wptr marks them for writing back: not wanted
    E->ovl_pages[offset >> ROM_GRAN_SHIFT] = 0;
    E->ovl_dirty[offset >> ROM_GRAN_SHIFT] = 0;
  }
  Serial.println("[rom] Plus Color wait-screen text patched (Please / Wait!)");
}
