// A sampling profiler of the loop task (serial P), for finding where the core's time goes on the chip.
//
// How it sees the loop task: the emulation runs on core 1. A timer interrupt on core 0, 10,000 times a second, reads core 1's program
// counter from the chip's debug block (ASSIST_DEBUG_CORE_1_RCD_PDEBUGPC: the PC core 1 is executing, read from outside it) and which
// task core 1 is running. Sampling from the other core sees everything core 1 does, also what a timer interrupt on core 1 itself could
// not: the window overflow / underflow handlers and other exception code, and code running with interrupts masked. (The Smart's
// profiler reads EPC1 inside an interrupt on its own core, which hides exactly those.) Core 1 is not interrupted at all: the toy's
// frames run as normal throughout.
//
// After 3 s it prints, with "[prof]" in front:
//   the totals by region: the core's IRAM code (hot.ld's .iram_pix), the IDF's IRAM code, the exception and interrupt vectors (window
//   spills land here), flash-mapped code, ROM, other; and by task on core 1 (the loop task, its idle task, others);
//   the 40 most frequent exact addresses with their share (decode: xtensa-esp32s3-elf-addr2line -pfiaC -e build/pix/pix.ino.elf ADDR);
//   the 20 most frequent 256-byte blocks;
//   the share inside ppu_picture (the renderer, by its bounds from hot.ld), to tell it from the interpreter without decoding.
#pragma once
#include <Arduino.h>

void profilerStart(TaskHandle_t loopTask);  // from the loop task
void profilerPoll();                        // from the loop task: prints the result once it is complete
bool profilerBusy();
