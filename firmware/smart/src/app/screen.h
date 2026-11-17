// The panel: the Smart's 128x128 picture drawn 3x in the middle, redrawn up to 20 times a second by a task on core 0 when it has
// changed. The same task polls the keys and the touch screen.
#pragma once
#include <Arduino_GFX_Library.h>

extern Arduino_CO5300 *gfx;

bool screenBegin();      // panel init, buffers; false when out of memory
void screenStartTask();  // starts the renderer / input task
// While a menu has the panel, the renderer stays off it (two tasks must not use the display bus at once).
void screenSetMenuOpen(bool open);
bool screenMenuOpen();
// While the game sleeps the panel is off and the task stops, input polling included (the caller of screenSetAsleep polls instead).
void screenSetAsleep(bool asleep);
bool screenAsleepDone();  // the panel is off and the task has stopped
void screenMessage(const char *text);      // a line of text on a black panel
void screenCapturePicture(uint16_t *out);  // the 128x128 picture on the panel, as RGB565
bool screenInPicture(int x, int y);        // panel coordinates: is this on the picture, not its black border?
void screenSetPace(uint32_t frameMs, bool skipIfUnchanged);  // testing: how often to make a picture, and whether to send repeats

// The picture is drawn from a copy the game's core takes at a frame interrupt, not from live memory (which drew black lines). Testing: off
// draws from live memory as before. Not saved: on at every start.
void screenSetFrameSnapshot(bool on);
bool screenFrameSnapshot();

struct ScreenStats {
  uint32_t frames, drawn, renderUs, pictureUs;  // pictures made, those sent to the panel, the time of the last of each
  uint32_t snapWaitUs, snapMisses;              // the last wait for the frame copy; how often none came in time
};
ScreenStats screenStats();
uint16_t *screenBand();            // a DMA buffer of at least 480 x 8 pixels: only for the task that has the panel
const uint16_t *screenPicture();   // the last 128x128 picture made, RGB565
TaskHandle_t screenTask();
