// The game that is running: which ROM, how its handheld has to be emulated, and the settings the owner chose for it.
//
// Switching games restarts the board, and the new game starts from ITS row of GAME_CONFIGS and ITS saved settings:
// nothing carries over from the other one (the handhelds run differently: CPU timing, renderer shortcuts, link
// tolerances). Add a row for each new kind of handheld.
#pragma once
#include <Arduino.h>

struct GameConfig {
  const char *name;
  // Native renderer: 1 = iD L family, 2 = Plus Color (they only act when the expected code is in RAM), 0 = none.
  uint8_t hle;
  // Native redraws are charged this % of their counted CPU cycles.
  uint16_t hlePercent;
  // tm_set(): on, ROM-flash, ROM, I/O, LCD, other, IRQ, RAM, RAM-flash wait states. All 0 = 1 cycle per instruction.
  int8_t timing[9];
  // IR link: how far ahead of the peer we may run / the delivery delay.
  uint32_t linkSlackUs, linkLeadUs;
  // The same while a bulk data exchange runs (relaxed: a tight setting makes the boards wait for each other every few ms
  // and the transfer crawls).
  uint32_t linkSlackDataUs, linkLeadDataUs;
};
enum ConfigRow : uint8_t { CONFIG_PLUS_COLOR = 0, CONFIG_IDL = 1, CONFIG_PS = 2, CONFIG_MEETS = 3, CONFIG_ID_4U = 4, CONFIG_TAMAGO = 5, CONFIG_E0C6 = 6 };
extern const GameConfig GAME_CONFIGS[7];

struct CurrentGame {
  char path[64];   // ROM file on the card
  char label[24];  // file name without ".bin"
  uint32_t hash;   // of the path: keys the saved settings and the saved game
  int profile;     // row of ROM_PROFILES
  uint8_t configRow;
  bool isIdlFamily;  // iD L, iD, P's, 4U share one engine (idle skipper, UART infrared); Plus Color is the other
  bool isMeets;      // the ARM-based Meets has its own core and main loop
  bool isTamago;     // the 6502-based Tama-Go: own core, main loop and Load figure menu
  bool isE0c6;       // the first-generation handhelds (E0C6S46/48 core, e0c6.cpp): own core and main loop
};
extern CurrentGame game;

// Fills in path, label and hash from a ROM path.
void gameSelect(const char *path);
// Fills in everything that follows from the ROM's profile.
void gameSetProfile(int profile);
const char *gameName();  // the label shown in menus
bool gameIsPs();         // a P's ROM (downloads can be installed from the card)
bool gameIsIdl();        // an iD L ROM, the 15th and Princess Spacey too (likewise)
bool gameIsId();         // an iD or iD Melody ROM (likewise)
bool gameIs4U();         // a 4U or 4U+ ROM (likewise)

// ---- per-game settings (NVS, key = name + hash of the ROM path) ---------------------------------------------------------
enum ScreenMode : uint8_t { SCREEN_TIMER = 0, SCREEN_ALWAYS_ON = 1 };
constexpr uint8_t BRIGHTNESS_MIN = 1, BRIGHTNESS_MAX = 5;  // x51 = 51..255
struct GameSettings {
  uint8_t screenMode;  // SCREEN_TIMER: the handheld's own screen sleep, woken by an attention call; or always on
  uint8_t brightness;
  uint8_t followTime;  // 1: the game's clock follows the board's RTC (default), 0: "Manually select time" is ticked, the game keeps its own
  uint8_t touchOff;    // the 4U and 4U+: 1 = "Disable touch screen" is on, a finger on the screen is no store point (storepoint.cpp)
};
extern GameSettings gameSettings;
void gameSaveSetting(const char *name, uint8_t value);
uint8_t gameLoadSetting(const char *name, uint8_t otherwise);  // this game's value, or `otherwise` when it has none yet
uint8_t gameSavedBacklight();  // "gbl": the game's own backlight level when it last ran (255: none, or not seen yet)
bool gameBorderShared();                               // Settings > Border for: All games
void gameSaveBorder(const char *name, uint8_t value);
void gameSaveBorderName(const char *name);  // the card border's name ("bzf"), beside "bez" = BEZEL_CARD  // "bez" / "bzl": this game's, or the board's when shared
void gameSetBorderShared(bool shared);

// Loads the game's settings and applies its GAME_CONFIGS row to the emulator and the panel.
void gameApplyConfig();

// Fixes in the ROM image (done in memory, never written to the card).
void gameApplyRomPatches();
