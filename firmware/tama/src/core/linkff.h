/* Fast-forward for the IR link driver's busy-waits (used while a link is active).
 * The driver samples the IR envelope from a ~30 kHz timer interrupt and spins in tiny loops
 *   kind 1:  ld.w r4,[rX] ; cmp r4,0 ; jreq self        (wait for the tick flag the ISR sets)
 *   kind 2:  ld.w r5,[r4] ; cmp r5,r6 ; jrule self      (wait for the tick counter to pass r6)
 * Nothing can change their outcome before the next timer compare / IR edge, so when the CPU sits
 * at a loop head with the condition still false we jump the clock straight to that event. */
#ifndef LINKFF_H
#define LINKFF_H
typedef struct { uint32_t pc; uint8_t kind; } LinkFFHead;
static LinkFFHead linkff_heads[24];
static int linkff_n;
static uint32_t linkff_lo, linkff_hi;
#ifdef __cplusplus
extern "C" { int link_data_pending(Link *l); uint64_t periph_t16_event_cycles(Emu *e, int x, uint32_t n); long long link_safe_us(Link *l);
             uint32_t periph_t16_events_before(Emu *e, int x, int which, uint64_t limit, uint32_t maxn, uint64_t *last); uint64_t periph_next_irq_cycles(Emu *e, int skip_x, uint64_t cap); }
#else
int link_data_pending(Link *l); uint64_t periph_t16_event_cycles(Emu *e, int x, uint32_t n); long long link_safe_us(Link *l);
uint32_t periph_t16_events_before(Emu *e, int x, int which, uint64_t limit, uint32_t maxn, uint64_t *last); uint64_t periph_next_irq_cycles(Emu *e, int skip_x, uint64_t cap);
#endif
static int linkff_txhle = 1, linkff_rxhle = 0;   /* the two IR shortcuts below (serial G cycles them). RX OFF: even the 2026-10-17 exact-tick rewrite failed constantly in the user's real use (old board: leader/bit too long = pulses seen late), though harness runs passed 6/7 */

static int linkff_is_k1(Emu *e, uint32_t a)
{
    uint8_t b0 = mem_read8(e, a);
    return (b0 & 0x0F) == 4 && mem_read8(e, a + 1) == 0x30 && mem_read8(e, a + 2) == 0x04 &&
           mem_read8(e, a + 3) == 0x68 && mem_read8(e, a + 4) == 0xFE && mem_read8(e, a + 5) == 0x18;
}
static int linkff_is_k2(Emu *e, uint32_t a)
{
    static const uint8_t p[6] = {0x45, 0x30, 0x65, 0x2A, 0xFE, 0x16};
    for (int k = 0; k < 6; k++) if (mem_read8(e, a + k) != p[k]) return 0;
    return 1;
}
static void linkff_init(Emu *e)
{
    linkff_n = 0; linkff_lo = e->dev.ir_code_lo; linkff_hi = e->dev.ir_code_hi;
    if (!linkff_lo) return;
    for (uint32_t a = linkff_lo; a < linkff_hi && linkff_n < 20; a += 2) {
        if (linkff_is_k1(e, a)) { linkff_heads[linkff_n].pc = a; linkff_heads[linkff_n++].kind = 1; }
        else if (linkff_is_k2(e, a)) { linkff_heads[linkff_n].pc = a; linkff_heads[linkff_n++].kind = 2; }
    }
    /* timing helpers the driver copies into RAM (checked against the pattern when hit) */
    linkff_heads[linkff_n].pc = 0x1E; linkff_heads[linkff_n++].kind = 3;
    linkff_heads[linkff_n].pc = 0x28; linkff_heads[linkff_n++].kind = 3;
}
/* call after each instruction while a link is active; returns cycles skipped */
/* link debugging (serial 'R'): the v040 receiver's outcomes - 0xC31DF6 = error exit (code in r6: 6 timeout, 7 leader,
 * 8/2 bit too long, 3 carrier off), 0xC31E28 = a whole 160-pulse message decoded (val = seq << 8 | checksum ok) */
typedef struct { uint32_t t; uint16_t val; uint8_t code; } LinkRxEv;
static LinkRxEv linkff_rxev[32]; static uint32_t linkff_rxev_n;
static void linkff_rxev_put(Emu *e, uint8_t code, uint16_t val)
{
    LinkRxEv *v = &linkff_rxev[linkff_rxev_n++ & 31]; v->t = (uint32_t)(e->emu_secs * 10000.0); v->code = code; v->val = val;
}
static inline uint32_t linkff_step(Emu *e)
{
    uint32_t pc = e->pc;
    if (pc == 0xC31DF6u) linkff_rxev_put(e, (uint8_t)e->r[6], (uint16_t)mem_read32(e, 0x14c));
    else if (pc == 0xC31E28u) {
        uint8_t by[20] = {0};
        for (int q = 0; q < 160; q++) if (mem_read8(e, 0xa4 + q) > 22) by[q >> 3] |= (uint8_t)(1u << (q & 7));
        uint8_t sum = 0; for (int q = 0; q < 19; q++) sum += by[q];
        linkff_rxev_put(e, 0xEE, (uint16_t)(by[1] << 8 | (sum == by[19])));
    }
    /* IR TX carrier (2026-10-17): the driver bit-bangs the 38 kHz carrier from a RAM routine (copied to 0x1e..0x36):
     *   1e: wait [r7]!=0 (the timer ISR at RAM 0x44 sets it) ; [r7]=0 ; port[r8]=r9 (carrier pin on)
     *   28: wait [r7]!=0 ; [r7]=0 ; port[r8]=0 ; r6-- ; jrne 1e ; ret
     * ~76k ISR+loop runs per emulated second made links crawl (0.2x). After one full round shows the tick spacing H, the
     * rest of the burst is done here: pin on at the next tick, pin off at the last one, clock moved to the end, the ISR's
     * flag/IRQ-ack applied once. The IR model only sees the burst's first and last edge anyway (marks merge gaps <150 us). */
    if (linkff_txhle && pc - 0x24u <= 0x12u) {
        static uint64_t c24; static uint32_t txH;
        static const uint16_t pat[13] = {0x3074, 0x6804, 0x18fe, 0x3c75, 0x3489, 0x3074, 0x6804, 0x18fe, 0x3c75, 0x3485, 0x6416, 0x1af5, 0x0640};
        if (pc == 0x24) c24 = e->cycles;
        else if (pc == 0x2e && c24) { uint64_t h = e->cycles - c24; txH = (h > 20 && h < 20000) ? (uint32_t)h : 0; }
        else if (pc == 0x32 && txH && e->r[6] >= 3 && !(e->pending_irq && e->f_ie)) {
            int ok = 1;
            for (int k = 0; k < 13 && ok; k++) if ((e->a0ram[0x1e + 2 * k] | (e->a0ram[0x1f + 2 * k] << 8)) != pat[k]) ok = 0;
            if (ok && e->r[8] - e->dev.io_base < e->dev.io_size) {
                uint32_t left = e->r[6] - 1, port = e->r[8], flag = e->r[7];
                /* at most ~2 ms per step: a whole 9.6 ms leader in one jump let a board run past the link's sync limit and a
                 * pulse arrived overdue at the other board (merged -> link failed) */
                double mclk = e->cmu.mclk_hz > 0 ? e->cmu.mclk_hz : e->dev.osc3_hz;
                uint32_t maxm = (uint32_t)(mclk * 0.002 / (2.0 * txH)); if (maxm < 1) maxm = 1;
                uint32_t m = left < maxm ? left : maxm;
                /* the carrier ticks are timer 5's compare events: put the edges exactly on them */
                uint64_t t_on = periph_t16_event_cycles(e, 5, 1), t_off = periph_t16_event_cycles(e, 5, 2 * m);
                if (!t_on || t_off <= t_on || t_off - t_on > (uint64_t)(2 * m) * txH * 2) return 0;   /* not what we expect: run it for real */
                uint64_t c0 = e->cycles;
                e->cycles = c0 + t_on;  mem_write8(e, port, (uint8_t)e->r[9]);           /* carrier on */
                e->cycles = c0 + t_off; mem_write8(e, port, 0);                          /* carrier off - BEFORE the tick, or the */
                periph_tick(e, (uint32_t)(e->cycles - e->last_tick)); e->last_tick = e->cycles;   /* 150 us quiet rule ends the mark */
                mem_write32(e, flag, 0);
                mem_write16(e, 0x300284, 0x80);                                          /* the ISR's IRQ ack */
                if (m == left) { e->r[6] = 0; e->r[4] = 0; e->f_z = 1; e->pc = 0x36; c24 = 0; }   /* burst done -> ret */
                else e->r[6] = left - m + 1;         /* more to go: the real "sub r6,1 ; jrne" at 0x32 continues the loop */
                return (uint32_t)t_off;
            }
        }
    }
    /* IR RX (Plus Color v040 0xC31CBC): the receiver waits for each timer tick (timer 5's ~13 us interrupt; the ISR at RAM
     * 0x44 does [0x148]++), counts it in [0x14c], times out at 0x61a8 ticks, and compares the IR input (port bit 5) with
     * the last level [0x15b]. Between two IR edges every tick is identical, so jump straight to the last tick before the
     * next edge: the ticks before it are counted here, that one arrives as the normal (latched) interrupt.
     * 2026-10-17 rewrite: tick times come from the timer itself (periph_t16_events_before), not a learned spacing - a
     * stale spacing landed past the edge and the following bit loops miscounted (boards failed ~half the links). The jump
     * also stops before any other timer / RTC interrupt so the sound tick and the game's timeouts lose nothing. */
    if (linkff_rxhle && pc == 0xC31CBCu) {
        static int ok = -1;
        if (ok < 0) {
            static const uint16_t pat[8] = {0x3084, 0x6804, 0x18fe, 0x3074, 0x6014, 0x3c74, 0x6c04, 0x3c84};
            ok = 1; for (int k = 0; k < 8; k++) if (mem_read16(e, pc + 2 * k) != pat[k]) ok = 0;
        }
        if (ok && e->r[8] == 0x148 && e->r[7] == 0x14c && !(e->pending_irq && e->f_ie) && mem_read32(e, 0x148) == 0) {
            uint8_t p = mem_read8(e, 0x300380);
            uint8_t en = mem_read8(e, 0x300274);
            int which = ((en >> 6) & 1) | (((en >> 7) & 1) << 1);          /* timer 5's enabled interrupt flags */
            if ((p & 4) && (p & 0x20) == mem_read8(e, 0x15b) && which) {
                /* first unpack whatever the radio has already delivered: bytes still in the transport inbox are not
                 * "pending" yet, and jumping past one made its pulse play late (boards only) */
                if (e->link) link_rx_pending(e->link, e->core_id);
                if (!e->irg_rx_have && e->link && link_data_pending(e->link)) { periph_tick(e, (uint32_t)(e->cycles - e->last_tick)); e->last_tick = e->cycles; }
                double mclk = e->cmu.mclk_hz > 0 ? e->cmu.mclk_hz : e->dev.osc3_hz;
                uint64_t lim;
                if (e->irg_rx_have) { uint64_t edge = e->irg_rx_marking ? e->irg_rx_until : e->irg_rx_start; lim = edge > e->cycles ? edge - e->cycles : 0; }
                else if (e->link && link_data_pending(e->link)) lim = 0;     /* not loaded yet: no skip */
                else {                                       /* nothing queued: only as far as no unseen byte can be due */
                    long long su = e->link ? link_safe_us(e->link) : 0; if (su > 2000) su = 2000; if (su < 0) su = 0;
                    lim = (uint64_t)(mclk * (double)su * 1e-6);
                }
                if (lim) lim = periph_next_irq_cycles(e, 5, lim);
                uint32_t cnt = mem_read32(e, 0x14c);
                uint32_t maxn = cnt + 2 < 0x61a8u ? 0x61a8u - cnt - 2 : 0;   /* leave the timeout to the real loop */
                if (maxn > 4000) maxn = 4000;
                uint64_t last; uint32_t n = lim ? periph_t16_events_before(e, 5, which, lim, maxn, &last) : 0;
                if (n >= 3) {
                    e->cycles += last; periph_tick(e, (uint32_t)(e->cycles - e->last_tick)); e->last_tick = e->cycles;
                    mem_write32(e, 0x14c, cnt + n - 1);     /* ticks 1..n-1; tick n is the latched interrupt */
                    return (uint32_t)last;
                }
            }
        }
    }
    if (!(pc < 0x40 || pc - linkff_lo < linkff_hi - linkff_lo)) return 0;
    int i = 0;
    for (; i < linkff_n; i++) if (linkff_heads[i].pc == pc) break;
    if (i == linkff_n) return 0;
    if (e->pending_irq && e->f_ie) return 0;
    int kind = linkff_heads[i].kind;
    int wait;
    if (kind == 2) wait = mem_read32(e, e->r[4]) <= e->r[6];
    else {
        if (kind == 3 && !linkff_is_k1(e, pc)) return 0;
        wait = mem_read32(e, e->r[mem_read8(e, pc) >> 4]) == 0;
    }
    if (!wait) return 0;
    uint32_t n = periph_idle_cycles(e, 4096);
    n = (n + 2) / 3 * 3;                     /* whole 3-cycle loop iterations */
    e->cycles += n;
    periph_tick(e, (uint32_t)(e->cycles - e->last_tick));   /* deliver the event now (timer compare -> IRQ) */
    e->last_tick = e->cycles;
    return n;
}
#endif
