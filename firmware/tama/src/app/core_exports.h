// Functions and variables the emulator cores (src/core, src/meets) define but emu.h does not declare. The app uses them to
// tune the cores per game and to read their diagnostics.
#pragma once
#include "../core/emu.h"

#ifdef __cplusplus
extern "C" {
#endif

// ---- timing model (core/inc/cpu.h) ----------------------------------------------------------------------------------
// Instruction and memory timing: on, ROM-flash, ROM, I/O, LCD, other, IRQ, RAM, RAM-flash wait states. All zero = one
// cycle per instruction.
void tm_set(int on, int romf, int rom, int io, int lcd, int other, int irq, int ram, int ramf);
extern uint32_t hle_big_cyc;  // native redraws bigger than this many cycles are charged hle_big_pct instead
extern uint16_t hle_big_pct;
int hle_select_layout(const char *device);  // core/inc/hle.h: the native renderer of iD and 4U; 0 if this device has none

// ---- memory (core/inc/mem.h) -----------------------------------------------------------------------------------------
extern uint8_t *rom_ff_page;         // the shared all-0xFF page erased ROM granules point at
extern const uint8_t *fetch_shadow;  // a copy of the IR driver's code in internal RAM (it is fetched ~1M times/s)
extern uint32_t fetch_shadow_lo, fetch_shadow_n;
extern uint64_t (*rtc_wall_us)(void);  // the game's calendar follows this wall clock

// ---- Plus Color renderer (core/inc/hle_pc.h) -------------------------------------------------------------------------
void hlepc_get_cfg(uint32_t *objcnt, uint32_t *objtab);  // address of the picture-object count and table
void hlepc_get_tabs(uint32_t *hi, uint32_t *lo);         // the colour tables (high and low byte of each RGB565 entry)
void hlepc_repaint(Emu *e, int y0, int y1, int x0,
                   int x1);  // draws rows y0..y1 of the room with the game's own routine

// ---- link (core/link_esp.c, core/linkff.h) ---------------------------------------------------------------------------
extern uint64_t (*link_clock)(void);
extern int link_hb_enable;
extern uint32_t link_slack_us, link_lead_us;  // how far ahead of the peer we may run / delivery delay
extern double ir_data_emu;
void link_close(Link *l);
int link_should_wait(Link *l);
void link_window_end(Link *l);
int link_data_pending(Link *l);
int link_ahead_dbg(Link *l, long long *ahead, long long *heard_ago, int *frozen);
int link_elastic_dbg(Link *l, char *out, int n);
extern uint32_t lkprof_cyc[6], lkprof_n[6];

// ---- IR diagnostics (core/inc/periph.h) ------------------------------------------------------------------------------
struct IrbEv {  // one byte of the UART IR byte ring
  double t;
  uint8_t k, b, pad[2];
  uint32_t w;
};
extern struct IrbEv *irb;
extern unsigned irb_mask, irb_n;
extern double irg_code_at;
extern uint16_t *irlog;
extern uint32_t irlog_n_tx, irlog_n_rx, *irlog_t;
extern uint32_t irg_late_n, irg_late_max_us, irg_late_span, irg_late_pc, irg_late_hz;

#ifdef __cplusplus
}
#endif
