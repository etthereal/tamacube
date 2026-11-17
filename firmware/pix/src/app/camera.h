// What the toy's camera sees: a picture from the microSD card, in /pix_camera/. Each file is the 320 x 240 frame exactly as the toy's
// camera chip sends it (Y Cb Y Cr, 2 bytes a pixel, 153,600 bytes, no header), so the board loads it with no decoder and hands it to
// pix_set_camera() as it is. tools/pix/camera_picture.py makes one from any picture (name.yuv).
// The menu row "Camera picture" steps through the files, then "random" (with two files or more: another picture of the folder after
// every use of the camera), then none; the choice is kept in NVS ("pxcam") and loaded at start (else the first file).
// With no file the camera sends nothing: the toy's camera view and photos are black (its capture runs on, the picture data stays 0).
#pragma once
#include <Arduino.h>

constexpr const char *CAMERA_FOLDER = "/pix_camera";
constexpr uint32_t CAMERA_BYTES = 320 * 240 * 2;

bool cameraBegin();          // the buffer (PSRAM) and the picture chosen last; call on the loop task, the card mounted
void cameraApply();          // hands the picture to the core: again after every pix_init() (which forgets it)
void cameraNext();           // the next choice: the files in order, random, red, yellow, blue, white, black (a flat colour), none
void cameraPoll();           // from the loop task, between the toy's frames: "random" changes the picture while the camera is off
void cameraChooseRandom();   // chooses "random" at once (the serial command R), without stepping through the files
// A colour dot was tapped on the screen (0..4: red, yellow, blue, white, black): for this use of the camera it sees that colour, and
// a moment later, once the toy's screen shows it, the shutter is pressed (cameraShutterHeld). When the camera goes off the choice of
// the menu row is back. Loop task only.
void cameraTapColour(int which);
bool cameraShutterHeld();     // the shutter press that follows a tapped colour is down now
bool cameraOn();              // the toy's camera is sending frames (the colour dots show)
bool cameraRandom();         // "random" is chosen (cameraName() is then the picture in use at the moment)
const char *cameraName();    // the file in use, "" for none
int cameraCount();           // pictures in the folder when it was last looked at
