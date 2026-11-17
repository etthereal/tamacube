#include <stdio.h>
/* ESP32 port of the IR link (experimental).
 * Same record format and wire-time delivery as tamaemu's link.c, but the records travel over a
 * transport supplied by the sketch (USB serial to a PC bridge, or ESP-NOW to another board)
 * instead of TCP sockets. Each record is 16 bytes: sender id, byte, type, wire duration, send time. */
#include "emu.h"
#include <string.h>
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_cpu.h"
/* profiling (serial '+' timeline): CPU cycles spent in 0 rx_pending, 1 net_pump, 2 should_wait */
uint32_t lkprof_cyc[6], lkprof_n[6];
#define LKP_BEGIN uint32_t lkp_c0 = esp_cpu_get_cycle_count()
#define LKP_END(k) do { lkprof_cyc[k] += esp_cpu_get_cycle_count() - lkp_c0; lkprof_n[k]++; } while (0)

/* provided by tama216.ino */
int  linkxport_start(void);                       /* 1 when the transport is up */
void linkxport_send(const uint8_t *rec);          /* one LINK_REC_N record */
int  linkxport_recv(uint8_t *rec);                /* 1 if a record was copied out */
int  linkxport_avail(void);                       /* 1 if a record is waiting (cheap) */

uint64_t link_now_us(void) { return (uint64_t)esp_timer_get_time(); }

/* Elastic link clock: records carry the sender's EMULATED time, delivery happens on our emulated time,
 * and whichever side runs ahead waits for the other's heartbeats (see link_should_wait). The game only
 * ever sees emulated time, so the link works even when the board can't emulate the IR driver in real time. */
uint32_t link_id_override;                          /* 0 = pick one from the clock */
uint64_t (*link_clock)(void) = 0;                   /* set by the sketch: our emulated time in us */
/* Pending records live outside the Link struct (whose layout is part of the saved state) so there can be more
 * than LINK_PEND_MAX of them: a side paused by link_should_wait must keep reading, or it never sees the
 * heartbeat that ends the pause. */
#define PEND_BIG 512
static uint8_t (*g_pend)[LINK_REC_N]; static int g_pend_h, g_pend_n;   /* live records are g_pend[g_pend_h .. g_pend_n): a queue, the peer's records arrive in time order (a 511-byte block used to be rescanned in full on every tick) */   /* PEND_BIG records in PSRAM, see link_auto_begin */
static int pump_nosample;
#define ORG_FREEZE_N 8                                  /* elastic: samples used to learn a peer's clock offset */
static uint8_t org_cnt[LINK_ORG_N], org_fresh[LINK_ORG_N];
/* restart offset learning for entry i, keeping the old offset for delivery until the new one is known */
static void org_relearn(int i) { org_cnt[i] = 0; org_fresh[i] = 1; }
static uint64_t lclock(void) { return link_clock ? link_clock() : link_now_us(); }
#define LINK_HB_US     2000                            /* heartbeat every 2 emulated ms during a session (data records count too) */
/* how far ahead of the peer we may run, and the delivery delay (must exceed slack + the longest single jump (linkff <= 2 ms) + jitter; every ms of lead is added to each request-reply round trip twice, and the game has a reply deadline). Plus Color: 25 / 35 ms. iD L: set by the sketch - its connect handshake has the reply land 70 ms late with 35, i.e. inside the other board's own transmission (2026-10-21) */
uint32_t link_slack_us = 25000, link_lead_us = 35000;
#define REC_HEARTBEAT  3
static uint64_t hb_last, peer_t_latest; static uint32_t peer_id_latest; static uint64_t peer_heard_wall;   /* the peer heard last (debug lines, and the 'has anyone been heard' gate) */
/* Several peers (a P's host with two or three guests): what is known of each is kept by its slot in the clock-offset table (l->org_*). Hold decisions look at all of them. */
static uint64_t peer_t_arr[LINK_ORG_N], peer_wall_arr[LINK_ORG_N]; static uint8_t peer_end_arr[LINK_ORG_N];
int link_hb_enable;                                   /* set by the sketch while a link session is active */

static void rec_put(uint8_t *r, uint32_t id, uint8_t b, uint16_t dur, uint64_t t)
{
    r[0] = (uint8_t)id; r[1] = (uint8_t)(id >> 8); r[2] = (uint8_t)(id >> 16); r[3] = (uint8_t)(id >> 24);
    r[4] = b; r[5] = 0; r[6] = (uint8_t)dur; r[7] = (uint8_t)(dur >> 8);
    for (int i = 0; i < 8; i++) r[8 + i] = (uint8_t)(t >> (8 * i));
}
static uint32_t rec_id(const uint8_t *r) { return (uint32_t)r[0] | ((uint32_t)r[1] << 8) | ((uint32_t)r[2] << 16) | ((uint32_t)r[3] << 24); }
static uint8_t  rec_byte(const uint8_t *r) { return r[4]; }
static uint16_t rec_dur(const uint8_t *r)  { return (uint16_t)(r[6] | (r[7] << 8)); }
static uint64_t rec_t(const uint8_t *r) { uint64_t t = 0; for (int i = 7; i >= 0; i--) t = (t << 8) | r[8 + i]; return t; }

static int coll_overlaps(Link *l, uint32_t id, uint64_t t0, uint64_t t1, int skip)
{
    for (int i = 0; i < l->seen_n; i++) {
        if (l->seen_id[i] == id) continue;
        if (t0 < l->seen_t1[i] && l->seen_t0[i] < t1) return 1;
    }
    for (int i = g_pend_h; i < g_pend_n && i < g_pend_h + 32; i++) {   /* (only the near term can overlap) */
        if (i == skip || rec_id(g_pend[i]) == id) continue;
        uint64_t o0 = rec_t(g_pend[i]), o1 = o0 + rec_dur(g_pend[i]);
        if (t0 < o1 && o0 < t1) return 1;
    }
    return 0;
}

#define LINK_OFF_DECAY_SHIFT 10
static int org_find(Link *l, uint32_t id) { for (int i = 0; i < l->org_n; i++) if (l->org_id[i] == id) return i; return -1; }
static void send_offset(Link *l, int i);
static void org_sample(Link *l, uint32_t id, uint64_t t_us, uint64_t now)
{
    int64_t s = (int64_t)(now - t_us);
    int i = org_find(l, id);
    if (i < 0) {
        if (l->org_n < LINK_ORG_N) i = l->org_n++;
        else { i = 0; for (int k = 1; k < LINK_ORG_N; k++) if (l->org_upd[k] < l->org_upd[i]) i = k; }
        l->org_id[i] = id; l->org_off[i] = s; l->org_upd[i] = now; org_cnt[i] = 1; org_fresh[i] = 0;
        peer_t_arr[i] = 0; peer_wall_arr[i] = 0; peer_end_arr[i] = 0;
        return;
    }
    if (link_clock) {
        /* Elastic: the two sides must agree on ONE clock offset, or both can believe they're ahead and wait on
         * each other. The higher-id side learns it (min over the first samples), freezes it and publishes it;
         * the lower-id side uses exactly its negative. Until then the lower side just tracks the min for delivery. */
        if (org_cnt[i] >= ORG_FREEZE_N) { l->org_upd[i] = now; return; }
        if (org_fresh[i]) { org_fresh[i] = 0; l->org_off[i] = s; }
        if (s < l->org_off[i]) l->org_off[i] = s;
        l->org_upd[i] = now;
        if (l->my_id > id && ++org_cnt[i] == ORG_FREEZE_N) send_offset(l, i);
        return;
    }
    l->org_off[i] += (int64_t)(now - l->org_upd[i]) >> LINK_OFF_DECAY_SHIFT;
    if (s < l->org_off[i]) l->org_off[i] = s;
    l->org_upd[i] = now;
}
static int64_t rec_due(Link *l, const uint8_t *r)
{
    int i = org_find(l, rec_id(r));
    if (i < 0) return 0;
    return (int64_t)rec_t(r) + l->org_off[i] + (link_clock ? link_lead_us : LINK_LEAD_US);
}
static void coll_remember(Link *l, uint32_t id, uint64_t t0, uint64_t t1)
{
    int i;
    if (l->seen_n < LINK_COLL_HIST) i = l->seen_n++;
    else {
        for (int k = 1; k < LINK_COLL_HIST; k++) { l->seen_t0[k - 1] = l->seen_t0[k]; l->seen_t1[k - 1] = l->seen_t1[k]; l->seen_id[k - 1] = l->seen_id[k]; }
        i = LINK_COLL_HIST - 1;
    }
    l->seen_t0[i] = t0; l->seen_t1[i] = t1; l->seen_id[i] = id;
}

/* link debugging: IR records that ARRIVED after their due time (radio slower than the hold allows) vs. ones released
 * late although they were here (nobody pumped in time); shown in the [el] line (serial Q) */
static uint32_t lk_arr_late_n, lk_rel_late_n; static int64_t lk_arr_late_max, lk_rel_late_max;
static void net_release(Link *l, int flush, uint64_t now)
{
    for (;;) {
        if (g_pend_h >= g_pend_n) return;
        int best = g_pend_h;                              /* records come in time order: the oldest is the only one that can be due first */
        if (!flush && rec_due(l, g_pend[best]) > (int64_t)now) return;
        uint8_t *r = g_pend[best];
        { int64_t ld = (int64_t)now - rec_due(l, r); if (!flush && ld > 1000) { lk_rel_late_n++; if (ld > lk_rel_late_max) lk_rel_late_max = ld; } }
        uint32_t id = rec_id(r);
        uint64_t t0 = rec_t(r), t1 = t0 + rec_dur(r);
        uint8_t b = rec_byte(r);
        if (coll_overlaps(l, id, t0, t1, best)) { uint8_t was = b; b = (uint8_t)(b | 0xA5); if (b == was) b = (uint8_t)~was; l->collisions++; }
        coll_remember(l, id, t0, t1);
        if (t0 > l->released_t_max) l->released_t_max = t0;
        unsigned used = l->tail[0] - l->head[0];
        if (used < LINK_FIFO_N) {
            l->rxq[0][l->tail[0] % LINK_FIFO_N] = b; l->tail[0]++; l->bytes_ba++;
            if (used + 1 > l->backlog_max) l->backlog_max = used + 1;
        } else l->overflows++;
        /* shift, don't swap: records sharing one timestamp (an IR event's 4 bytes in emulated time) must keep arrival order */
        g_pend_h++; if (g_pend_h >= g_pend_n) g_pend_h = g_pend_n = 0;
    }
}

#define LINK_QUIET_US 3000000                        /* peer silent this long: stop waiting on it (was 0.5 s: a short stall of the Wi-Fi/BLE board let the other run seconds ahead and broke the exchange) */
#define LINK_RELEARN_US 3000000                      /* silent this long: the clocks may have drifted, learn the offset again */
#define REC_END 6                                      /* "my sync window closed": stop waiting for my heartbeats (until one arrives again) */
#define REC_RELEARN 5                                  /* follower -> learner: our clocks drifted, learn the offset again */
/* A record from a peer. has_time: its t field is the peer's emulated time (data and heartbeat records; not offset records). */
static void peer_heard(Link *l, const uint8_t *r, int has_time)
{
    const uint32_t id = rec_id(r);
    const uint64_t w = link_now_us();
    const int i = org_find(l, id);
    if (i >= 0) {
        peer_end_arr[i] = 0;                           /* any record means the peer is syncing again */
        if (peer_wall_arr[i] && w - peer_wall_arr[i] > LINK_RELEARN_US) {
            org_relearn(i);                            /* coupling was off: learn / receive a new offset */
            if (link_clock && l->my_id < id) {
                uint8_t q[LINK_REC_N]; memset(q, 0, sizeof q); q[0] = (uint8_t)l->my_id; q[1] = (uint8_t)(l->my_id >> 8);
                q[2] = (uint8_t)(l->my_id >> 16); q[3] = (uint8_t)(l->my_id >> 24); q[5] = REC_RELEARN; linkxport_send(q);
            }
        }
        peer_wall_arr[i] = w;
        if (has_time) peer_t_arr[i] = rec_t(r);
    }
    if (has_time) { peer_t_latest = rec_t(r); peer_id_latest = id; }
    peer_heard_wall = w;
}
static void peer_close(Link *l, const uint8_t *r)   /* REC_END: the peer's sync window closed, it will not send heartbeats */
{
    peer_heard(l, r, 0);
    const int i = org_find(l, rec_id(r));
    if (i >= 0) peer_end_arr[i] = 1;
}
#define REC_OFFSET 4                                   /* elastic: t field = the sender's frozen offset for us */
static void send_offset(Link *l, int i)
{
    uint8_t r[LINK_REC_N]; rec_put(r, l->my_id, 0, (uint16_t)l->org_id[i], (uint64_t)l->org_off[i]); r[5] = REC_OFFSET; linkxport_send(r);   /* dur: whom it is for (several peers each need their own offset) */
}
static void offset_in(Link *l, const uint8_t *r, uint64_t now)
{
    if (l->my_id > rec_id(r)) return;
    if (rec_dur(r) != 0 && rec_dur(r) != (uint16_t)l->my_id) return;     /* meant for another peer (0: sent by an older build, for the only peer) */
    int i = org_find(l, rec_id(r));
    if (i < 0) { org_sample(l, rec_id(r), 0, now); i = org_find(l, rec_id(r)); if (i < 0) return; }
    l->org_off[i] = -(int64_t)rec_t(r); org_cnt[i] = ORG_FREEZE_N; org_fresh[i] = 0; l->org_upd[i] = now;
}
static void net_pump_impl(Link *l, uint64_t now);
static void net_pump(Link *l, uint64_t now) { LKP_BEGIN; net_pump_impl(l, now); LKP_END(1); }
static uint64_t g_next_due = 0;                     /* earliest due time among g_pend (0 = rescan) */
static void net_pump_impl(Link *l, uint64_t now)
{
    uint8_t rec[LINK_REC_N];
    static uint64_t last_pump; static unsigned quiet_calls;
    /* fast path (this runs on every emulator tick): nothing arrived and nothing is due yet */
    if (!linkxport_avail() && (g_pend_h >= g_pend_n || (g_next_due && (int64_t)now < (int64_t)g_next_due))) {
        if ((++quiet_calls & 255) == 0) last_pump = link_now_us();
        return;
    }
    {   /* records queued while nobody was pumping (game not linking yet) are stale: drop them, or the clock
         * offset gets learned from seconds-old timestamps */
        uint64_t w = link_now_us();
        if (!last_pump || w - last_pump > 500000) while (linkxport_recv(rec)) {}
        last_pump = w;
    }
    while (linkxport_recv(rec)) {
        if (rec_id(rec) == l->my_id) continue;            /* our own broadcast echoed back */
        if (rec[5] == REC_RELEARN) { int q = org_find(l, rec_id(rec)); if (q >= 0) org_relearn(q); continue; }
        if (rec[5] == REC_OFFSET) {                         /* its t field is an offset, not the peer's time: don't take it as peer_t */
            peer_heard(l, rec, 0);
            offset_in(l, rec, now); continue;
        }
        if (rec[5] == REC_END) { peer_close(l, rec); continue; }
        if (rec[5] == REC_HEARTBEAT) {
            if (!pump_nosample) org_sample(l, rec_id(rec), rec_t(rec), now);
            peer_heard(l, rec, 1);
            continue;
        }
        if (rec[5] != 0) continue;                         /* NFC records: not used by the colour models */
        if (!pump_nosample) org_sample(l, rec_id(rec), rec_t(rec), now);
        peer_heard(l, rec, 1);
        if (rec_t(rec) < l->released_t_max) l->reorder_late++;
        if (g_pend_n >= PEND_BIG && g_pend_h > 0) { memmove(g_pend, g_pend + g_pend_h, (size_t)(g_pend_n - g_pend_h) * LINK_REC_N); g_pend_n -= g_pend_h; g_pend_h = 0; }
        if (g_pend_n >= PEND_BIG) { l->overflows++; continue; }
        { int64_t od = (int64_t)now - rec_due(l, rec); if (od > 1000) { lk_arr_late_n++; if (od > lk_arr_late_max) lk_arr_late_max = od; } }
        memcpy(g_pend[g_pend_n++], rec, LINK_REC_N);
        {   /* records of one peer arrive in time order, but with several peers they interleave: keep the queue in due order (stable: the records of one IR event keep their order) */
            int k = g_pend_n - 1; const int64_t d = rec_due(l, g_pend[k]);
            while (k > g_pend_h && rec_due(l, g_pend[k - 1]) > d) {
                uint8_t tmp[LINK_REC_N]; memcpy(tmp, g_pend[k - 1], LINK_REC_N); memcpy(g_pend[k - 1], g_pend[k], LINK_REC_N); memcpy(g_pend[k], tmp, LINK_REC_N); k--;
            }
        }
        if (g_pend_n - g_pend_h > (int)l->pend_max) l->pend_max = (uint32_t)(g_pend_n - g_pend_h);
        g_next_due = 0;
    }
    net_release(l, 0, now);
    /* cache the earliest due time so the fast path can skip until then */
    g_next_due = 0;
    if (g_pend_h < g_pend_n) { int64_t d = rec_due(l, g_pend[g_pend_h]); if (d < 1) d = 1; g_next_due = (uint64_t)d; }   /* the oldest record is the earliest */
}

/* The game opened its IR port: bring the transport up and treat the bus as connected. */
int link_auto_begin(Link *l, int port)
{
    (void)port;
    if (!g_pend) g_pend = heap_caps_calloc(PEND_BIG, LINK_REC_N, MALLOC_CAP_SPIRAM);
    if (!g_pend) return 0;
    if (!linkxport_start()) return 0;
    l->net = 1;
    return 1;
}
int  link_auto_poll(Link *l) { (void)l; return 0; }
void link_close(Link *l) { l->net = 0; l->listening = 0; l->joining = 0; }

void link_reset(Link *l)
{
    for (int i = 0; i < LINK_PEERS_MAX; i++) l->head[i] = l->tail[i] = 0;
    l->npeers = 2; l->bytes_ab = l->bytes_ba = 0; l->overflows = 0;
    l->net = 0; l->listening = 0; l->hub = 0; l->nsock = 0; l->listener = 0; l->joiner = 0; l->joining = 0; l->join_port = 0;
    for (int i = 0; i < LINK_PEERS_MAX; i++) { l->peer[i] = 0; l->part_n[i] = 0; }
    l->my_id = (uint32_t)(link_now_us() * 2654435761u) ^ (uint32_t)(uintptr_t)l;
    if (link_id_override) l->my_id = link_id_override;   /* the web partner's ids (it must not be re-rolled when the game opens its IR port) */
    if (!l->my_id) l->my_id = 1;
    l->tx_byte_us = 0; l->seen_n = 0; g_pend_h = g_pend_n = 0; l->collisions = 0;
    l->backlog_max = 0; l->pend_max = 0; l->send_fails = 0;
    l->org_n = 0; memset(peer_t_arr, 0, sizeof peer_t_arr); memset(peer_wall_arr, 0, sizeof peer_wall_arr); memset(peer_end_arr, 0, sizeof peer_end_arr); peer_heard_wall = 0; peer_id_latest = 0; l->released_t_max = 0; l->reorder_late = 0; l->test_now = 0; l->test_now_set = 0;
}

void link_set_tx_byte_us(Link *l, unsigned us) { l->tx_byte_us = us; }

void link_tx(Link *l, int from_core, uint8_t byte)
{
    (void)from_core;
    if (!l->net) return;
    uint8_t rec[LINK_REC_N];
    unsigned dur = l->tx_byte_us ? l->tx_byte_us : 100;
    if (dur > 0xFFFF) dur = 0xFFFF;
    uint64_t t = lclock();
    rec_put(rec, l->my_id, byte, (uint16_t)dur, t);
    linkxport_send(rec);
    hb_last = t;                                        /* a data record tells the peer our time too */
    l->bytes_ab++;
}

int link_rx(Link *l, int for_core)
{
    (void)for_core;
    if (!l->net) return -1;
    net_pump(l, lclock());
    if (l->tail[0] == l->head[0]) return -1;
    uint8_t b = l->rxq[0][l->head[0] % LINK_FIFO_N]; l->head[0]++;
    return (int)b;
}
static int link_rx_pending_impl(Link *l, int for_core);
int link_rx_pending(Link *l, int for_core) { LKP_BEGIN; int r = link_rx_pending_impl(l, for_core); LKP_END(0); return r; }
static int link_rx_pending_impl(Link *l, int for_core)
{
    (void)for_core;
    if (!l->net) return 0;
    uint64_t now = lclock();
    if (link_hb_enable && (now - hb_last >= LINK_HB_US || now < hb_last)) {              /* heartbeat: tell the peer our time */
        uint8_t hb[LINK_REC_N]; rec_put(hb, l->my_id, 0, 0, now); hb[5] = REC_HEARTBEAT; linkxport_send(hb); hb_last = now;
        static unsigned hbn;
        if ((++hbn & 31) == 0)                          /* now and then again to every peer we publish an offset for (a lost one would leave it unfrozen) */
            for (int pi = 0; pi < l->org_n; pi++) if (org_cnt[pi] >= ORG_FREEZE_N && l->my_id > l->org_id[pi]) send_offset(l, pi);
    }
    net_pump(l, now);
    return l->tail[0] != l->head[0];
}

void link_ir_pc_sample(Emu *e) { (void)e; }
void link_nfc_tx(Link *l, const uint8_t *frame, int len) { (void)l; (void)frame; (void)len; }
int  link_nfc_rx(Link *l, uint8_t *out, int max) { (void)l; (void)out; (void)max; return 0; }

/* 1 = we are more than link_slack_us ahead of the peer's last known time: hold emulation for a moment. */
/* pump_nosample: reading while paused - our clock is frozen, so those reads don't feed the delay estimate */
static int link_should_wait_impl(Link *l);
int link_should_wait(Link *l) { LKP_BEGIN; int r = link_should_wait_impl(l); LKP_END(2); return r; }
/* 1 when we are more than link_slack_us ahead of at least one peer that is syncing with us (heard recently, window open, offset known). */
static int ahead_of_a_peer(Link *l, uint64_t now, int check_quiet)
{
    const uint64_t w = link_now_us();
    for (int i = 0; i < l->org_n; i++) {
        if (org_cnt[i] < ORG_FREEZE_N || peer_end_arr[i] || !peer_wall_arr[i]) continue;   /* offset still being learned / it closed its window (it will not send heartbeats: never wait on it) / never heard */
        if ((int64_t)now <= (int64_t)peer_t_arr[i] + l->org_off[i] + link_slack_us) continue;
        if (check_quiet && w - peer_wall_arr[i] > LINK_QUIET_US) continue;                  /* peer quiet (gone, or stalled): don't wait on it */
        return 1;
    }
    return 0;
}
static int link_should_wait_impl(Link *l)
{
    if (!l || !l->net || !peer_heard_wall || !link_clock) return 0;
    uint64_t now = lclock();
    if (!ahead_of_a_peer(l, now, 1)) return 0;                        /* cheap check first: this runs every step */
    pump_nosample = 1; net_pump(l, now); pump_nosample = 0;                                  /* maybe newer news from the peers */
    if (!ahead_of_a_peer(l, now, 1)) return 0;
    if (now - hb_last >= LINK_HB_US || now < hb_last) {               /* tell the peers where we stopped (rate-limited: a flood backs up the link) */
        uint8_t hb[LINK_REC_N]; rec_put(hb, l->my_id, 0, 0, now); hb[5] = REC_HEARTBEAT; linkxport_send(hb); hb_last = now;
    }
    return 1;
}

/* our sync window closed (the game has been out of the IR driver for a while): tell the peer so it stops waiting on us */
void link_window_end(Link *l)
{
    if (!l || !l->net) return;
    uint8_t r[LINK_REC_N]; uint64_t now = lclock(); rec_put(r, l->my_id, 0, 0, now); r[5] = REC_END; linkxport_send(r); hb_last = now;
}

/* How far (emulated us) we can run before any IR byte that hasn't arrived yet could be due: records come in order and are
 * delivered at their time + offset + lead, so nothing unseen lands before the peer's latest time + offset + lead. 0 = unknown. */
long long link_safe_us(Link *l)
{
    if (!l || !link_clock) return 0;
    long long best = -1;
    for (int i = 0; i < l->org_n; i++) {
        if (org_cnt[i] < ORG_FREEZE_N || !peer_wall_arr[i]) continue;
        long long s = (long long)peer_t_arr[i] + l->org_off[i] + link_lead_us - (long long)lclock();
        if (best < 0 || s < best) best = s;
    }
    return best > 0 ? best : 0;
}

/* 1 while IR data from the peer is queued or waiting to be played into the receiver */
int link_data_pending(Link *l) { return l && (g_pend_n > g_pend_h || l->tail[0] != l->head[0]); }

/* debug: how far our emulated clock is ahead of the peer's (us; negative = behind), heard_ago in us, frozen = offset known */
int link_ahead_dbg(Link *l, long long *ahead, long long *heard_ago, int *frozen)
{
    int i = l ? org_find(l, peer_id_latest) : -1;
    *heard_ago = peer_heard_wall ? (long long)(link_now_us() - peer_heard_wall) : -1LL;
    *frozen = i >= 0 && org_cnt[i] >= ORG_FREEZE_N;
    *ahead = i >= 0 ? (long long)((int64_t)lclock() - ((int64_t)peer_t_latest + l->org_off[i])) : 0;
    return i >= 0;
}

/* debug: one line describing the elastic state */
int link_elastic_dbg(Link *l, char *out, int n)
{
    int k = snprintf(out, n, "me=%08x peer=%08x heard_ago=%lldus now=%llu peer_t=%llu", (unsigned)l->my_id, (unsigned)peer_id_latest,
                     peer_heard_wall ? (long long)(link_now_us() - peer_heard_wall) : -1LL, (unsigned long long)lclock(), (unsigned long long)peer_t_latest);
    for (int i = 0; i < l->org_n && k < n; i++)
        k += snprintf(out + k, n - k, " [%08x off=%lld cnt=%d]", (unsigned)l->org_id[i], (long long)l->org_off[i], org_cnt[i]);
    int i = org_find(l, peer_id_latest);
    if (i >= 0 && k < n) k += snprintf(out + k, n - k, " ahead=%lld", (long long)((int64_t)lclock() - ((int64_t)peer_t_latest + l->org_off[i])));
    for (int q = 0; q < l->org_n && k < n; q++)
        k += snprintf(out + k, n - k, " {%08x ahead=%lld heard=%lldus end=%d}", (unsigned)l->org_id[q], (long long)((int64_t)lclock() - ((int64_t)peer_t_arr[q] + l->org_off[q])),
                      peer_wall_arr[q] ? (long long)(link_now_us() - peer_wall_arr[q]) : -1LL, peer_end_arr[q]);
    if (k < n) k += snprintf(out + k, n - k, " arrived_late=%lu(max %lldus) released_late=%lu(max %lldus)", (unsigned long)lk_arr_late_n,
                             (long long)lk_arr_late_max, (unsigned long)lk_rel_late_n, (long long)lk_rel_late_max);
    return k;
}
