// The panel: the handheld's picture, drawn scaled 3x into the middle of the AMOLED in 4-row bands.
#pragma once
#include <Arduino_GFX_Library.h>

#include "app.h"
#include "devkit_panel.h"

#if defined(TAMA_BOARD_DEVKIT) || defined(TAMA_BOARD_LCD154)
typedef DevkitPanel PanelGfx;  // the breadboard test unit's TFT, behind the same calls
#else
typedef Arduino_CO5300 PanelGfx;
#endif
extern PanelGfx *gfx;
extern uint16_t *displayBand;  // internal DMA-capable band buffer; the menus borrow it as their push buffer

void displayApplyRotation();   // sends the stored screen direction to the panel
bool displayBegin();           // panel init, rotated 180 degrees, black
bool displayAllocBand();       // the internal DMA band buffer (allocated early: DMA RAM fragments)
bool displayAllocFrameCopy();  // the "previous frame" copy in PSRAM (allocated after the ROM, which needs most of PSRAM)

// Is the handheld's own screen showing? (Stay-awake draws it even when the game turned its display off.)
// In "Timer" screen mode a screen the game lights by itself (no key press, no sound) is kept dark, see below.
bool panelOn();
bool displayPictureLit();   // the game's screen is lit and its picture has been painted since it came on
bool displayPaintHidden();  // the screen is coming on and being painted with the panel's brightness at nothing (display.cpp)
void displayResumeOutOfSight();  // a menu closed over a classic game or the Tama-Go: the repaint after it is done out of sight
void displayHideMenuPush(bool hide);  // true before pushing a whole menu screen over the game, false once it is out: no wipe is seen

// Call once per main-loop pass. The Plus Color game lights its screen on its own about once an hour, silently and for a few seconds; a
// real handheld's owner never sees that in a pocket, and on battery it costs power. So when the game's screen goes on without a key press
// or a sound in the 3 s before, it is not shown until the owner presses a key or the game calls (a sound). "Always on" shows everything.
void displayUpdateWakePolicy();
// The Meets / On drive a backlight of their own (meets.cpp): the panel is lit exactly while the toy lights it, so no wake-up is second-guessed.
void displayShowWhenLit();
void displayPanelWake();  // the panel out of its sleep without the driver's 240 ms of waiting
// What the game makes of its own backlight, 0 to 255 of the chosen brightness (255: the game has no say). The panel takes it at once.
void displaySetGameBacklight(uint8_t scale);
bool displayBacklightChanged();  // true once after it changed (power.cpp writes the brightness)
void displayFollowGameBacklight(uint8_t scale);  // sets it, and writes the panel's brightness at once when it changed on a lit screen
uint8_t displayBrightnessFull();  // the panel brightness for the Brightness setting and the game's backlight together

// The Tama-Go, Friends and first-generation games, once per loop pass before the keys are read. Their toys' LCD never turns off; in "Timer"
// screen mode it goes dark after a minute without a key, and comes back on with a key (which only wakes it: the game does not get it) or
// when the attention icon comes on. Returns true while dark.
bool displayMonoScreenTick();

// The handheld's colour word -> the panel's, honouring the LCD controller's inversion and BGR flags.
inline uint16_t lcdToPanelColour(uint16_t p, bool inverted, bool bgr) {
  if (inverted)
    p = ~p;
  if (bgr)
    p = ((p & 0x1F) << 11) | (p & 0x07E0) | (p >> 11);
  return p;
}

// The web manager is connected: a full-screen notice replaces the picture (even when the handheld's own screen is off) until it is told
// to go. The game keeps running underneath. Turning it off repaints the picture and the frame.
void displayShowWebSession(bool on);
bool displayWebSession();

// Draws the picture (only the bands that changed, unless `force`), then lets the overlay paint on each band.
void renderLcd(bool force);

// The same, on the other core: returns at once and the game can go on running while the picture goes out (a whole picture takes the
// panel about 23 ms, and in a game that redraws all the time that was a fifth to a quarter of this core's time, with the sound held
// during each one). Only one task may talk to the panel at a time: from displayPushStart until displayPushBusy is false again nothing
// else may draw, so the caller keeps the rest of its pass waiting. Main task only.
void displayPushStart(bool force);
bool displayPushBusy();
// Microseconds the pushes took since the last call, and the longest of them.
uint32_t displayPushTakeUs(uint32_t *longest);

// One screen-sized message in white on black: for card and ROM problems.
void displayMessage(const char *line1, const char *line2);

// An overlay gets every band right before it is pushed: `bandTop` is the panel row of the band's first row.
typedef void (*BandOverlay)(uint16_t *band, int bandTop);
void displaySetOverlay(BandOverlay overlay, bool *active);  // painted only while *active is true

// Screenshot of the picture area (384x384 RGB565): arm, call renderLcd until done, read the buffer.
void displayCaptureStart(uint16_t *dst);
bool displayCaptureDone();
void displayCaptureStop();
