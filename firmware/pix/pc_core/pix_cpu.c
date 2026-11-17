// The ARM core for the C machine: arm_core.c with its memory in pages handed out by pix_machine.c (arm_mem.h).
#define ARM_PAGED_MEM 1
#ifndef PIX_ARM_DEBUG           // -DPIX_ARM_DEBUG keeps the instruction trace and breakpoints (arm_trace, arm_break_add)
#define ARM_NO_DEBUG 1
#endif
#include "arm_core.c"
