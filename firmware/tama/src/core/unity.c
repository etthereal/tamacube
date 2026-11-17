/* Single translation unit for the hot emulator core so the compiler can inline
 * memory accessors into the CPU loop; deep call chains thrash Xtensa register windows. */
#pragma GCC optimize("O3")
#include "inc/mem.h"
#include "inc/lcd.h"
#include "inc/periph.h"
#include "inc/cpu.h"
