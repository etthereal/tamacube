// A PC sampling profiler for the emulator itself: serial command P starts a 10 kHz timer interrupt that records the interrupted program
// counter; when 30000 samples are in they are printed (tools/profpc.py maps them to function names).
#pragma once

void profilerStart();
void profilerPoll();  // from the main loop: prints the samples when they are complete
