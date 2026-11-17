/* the Smart's RAM as the emulator sees it: words 0x0000..0x27ff are its main RAM, 0x2800..0x6fff more RAM, 0x7000..0x8fff the video registers and more RAM.
 * With SM_RAMSPLIT (the ESP32 build) 0x0000..0x27ff and 0x2800..0x8fff are separate arrays (the second in PSRAM there). RAM(a) is the word at CPU address a (< 0x10000). */
#ifndef SMART_RAM_H
#define SMART_RAM_H
#include <stdint.h>
#include <string.h>
#ifdef SM_RAMSPLIT
extern uint16_t ram_lo[0x2800], ram_hi[0x6800], ram_dummy;
#define RAMP(a) ((a) < 0x2800u ? &ram_lo[(a)] : ((a) < 0x9000u ? &ram_hi[(a) - 0x2800u] : &ram_dummy))
#define RAM_FAST_N 0x2800u                       /* addresses below this are plain RAM reads / writes for the translated code and the interpreter */
#define RAM_FAST_RD(a) ram_lo[(a)]
#define RAM_FAST_WR(a, v) (ram_lo[(a)] = (v))
#define RAM_SIZE_BYTES (sizeof(uint16_t) * (0x2800 + 0x6800))
#else
extern uint16_t ram[];
#define RAMP(a) (&ram[(a)])
#define RAM_FAST_N 0x7000u
#define RAM_FAST_RD(a) ram[(a)]
#define RAM_FAST_WR(a, v) (ram[(a)] = (v))
#endif
#define RAM(a) (*RAMP(a))
#ifdef SM_RAMSPLIT
#define RAM_CLEAR() do { memset(ram_lo, 0, sizeof ram_lo); memset(ram_hi, 0, sizeof ram_hi); ram_dummy = 0; } while (0)
#else
#define RAM_CLEAR() memset(ram, 0, 0x10000 * sizeof(uint16_t))
#endif
#endif
