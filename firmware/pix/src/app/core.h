// The Pix emulator core as the app sees it: pix_machine.h (tools/pix/pc_core, copied into ../../pc_core by tools/build.py) plus the
// few names the board app uses for it. Every pix_* call is made from the loop task (core 1): the machine is one global, not safe to
// call from two tasks. The renderer and the sound task get the picture and the samples by copy (screenPresent, soundPush).
#pragma once
#include <Arduino.h>

#include "../../pc_core/pix_machine.h"

constexpr int PIX_PICTURE_W = PIX_W, PIX_PICTURE_H = PIX_H;
constexpr uint32_t PIX_FRAME_HZ = 75;     // pix_frame() is 1/75 s of the toy (measured against a real toy, 12 November)
// The camera's frames a second (pix_camera_fps; the core's own rate is 30, of which the toy shows every second one). The board's camera
// is a still picture, and each camera frame costs the board its 240 lines, 120 interrupts, the scaler's 27648 pixels and the game's
// copies: at 30 the camera view (EXPLORE, TAKE PHOTO) ran at 0.7 of real time (measured 12 November), about a third of each frame going
// to the camera. At 4 the toy shows all 4; EXPLORE, photos and the code readers go the same way (tried in the PC machine).
constexpr int PIX_CAMERA_FPS = 4;
constexpr uint32_t PIX_SOUND_RATE = 48000;  // PixHost.audio_rate: divides the toy's 96 and 48 MHz clocks, so samples fall on whole cycles
// What the core is told its samples are played at. The owner's real Pix plays every note 0.9% sharp of the firmware's note table (its
// E5 measured 665.5 Hz against 659.6 Hz here, same recording, 12 November: the toy's own oscillator), and side by side the two beat
// against each other. Samples made for this rate and played at PIX_SOUND_RATE come out that much higher; the 0.9% of samples a sound
// is then short of, the sound task's stretcher makes up. PIX_SOUND_RATE here again plays the nominal notes.
constexpr uint32_t PIX_CORE_SOUND_RATE = 47574;  // PIX_SOUND_RATE / 1.00895
constexpr uint32_t PIX_PAGE_BYTES = 4096;

// The toy's buttons as pix_buttons() takes them.
constexpr unsigned PIX_KEY_A = PIX_BUTTON_A, PIX_KEY_B = PIX_BUTTON_B, PIX_KEY_C = PIX_BUTTON_C, PIX_KEY_SHUTTER = PIX_SHUTTER;

// arm_core.h has no extern "C" of its own. From it: arm_flash_writes() (stores into the flash so far: the toy is writing while this
// moves), arm_fault_addr() / arm_fault_pc() (where a stop happened), and the ARM_COUNT_* numbers pix_count() takes.
extern "C" {
#include "../../pc_core/arm_core.h"
int pix_board_nat_log_alloc(void);  // core_board_after.h: the native routines' write log in PSRAM; 0 = no memory
}
