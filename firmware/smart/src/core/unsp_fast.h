/* Fast interpreter loop: predecoded, direct-threaded. The first time an instruction in the firmware's flash code is reached it is decoded once into a 4-byte descriptor (handler number,
 * opcode); after that each step is "load descriptor, jump to its handler". Hooks (the host's replacements of firmware functions) and the entry points of
 * the ahead-of-time translated code are resolved at decode time too, so the per-instruction checks of the plain interpreter disappear. Instructions the fast handlers do not cover
 * (the rarer groups) run through the plain interpreter's code. Included into unsp_core.c (same translation unit: the handlers use the same inlined memory system).
 * State between instructions: lpc = the program counter (22 bit) in a local, d = its descriptor; c->r[U_PC] is only written when leaving the loop or calling the plain code,
 * c->r[U_SR] always has the right code-page bits. */
#ifndef UNSP_FAST_H
#define UNSP_FAST_H
#ifndef UNSP_FAST_ATTR
#define UNSP_FAST_ATTR UNSP_HOT
#endif
typedef struct { uint16_t op; uint8_t hid, aux; } FDesc;           /* 4 bytes: the working set of descriptors has to stay small (it lives in the slow external RAM) */
#define FBASE 0x9000u
#define FRANGE 0x97000u                     /* words of code covered (the firmware's code ends below 0xa0000) */
static FDesc *fdesc; static int fast_on;
uint64_t unsp_fast_instr;
#ifdef UNSP_FASTPROF
uint32_t fast_hist[FRANGE];
#endif
#ifdef UNSP_FASTVERIFY
static int fast_hook_hit, fast_verifying;
#endif
enum { H_UNDEC = 0, H_GEN, H_HOOK, H_TR, H_CALL, H_GOTO, H_POPPC, H_DSI, H_DSR, H_RDS, H_JCC0 = 12 /* .. +14 */, H_REM0 = 28 };
/* handlers of the "remaining" group: the most frequent (op0, op1) combinations have a handler of their own (XS), the others one per addressing form (op1) with the ALU operation switched inside; push / pop have theirs */
#define FAST_SPEC_LIST(X) X(9,0) X(13,0) X(9,4) X(9,3) X(0,1) X(0,4) X(9,1) X(4,1) X(1,1) X(13,3) X(4,4) X(9,5) X(12,4) X(2,1) X(1,4) X(9,6) X(12,5) X(11,4) X(11,1) X(2,4)
#define FAST_REM_LIST(X) X(0) X(1) X(3) X(4) X(5) X(6) X(7) XPP(9, 2) XPP(13, 2)
static int8_t fast_idx_tab[16][8];
static int fast_rem_index(unsigned op0, unsigned op1)
{
    int s = fast_idx_tab[op0][op1]; if (s > 0) return s - 1;                  /* specialised combination (stored +1 + 9) */
    switch (op1) { case 0: return 0; case 1: return 1; case 3: return 2; case 4: return 3; case 5: return 4; case 6: return 5; case 7: return 6; case 2: return op0 == 9 ? 7 : (op0 == 13 ? 8 : -1); default: return -1; }
}
int unsp_fast_init(UnspCore *c, int enable)
{
    (void)c; fast_on = 0; if (!enable) return 0;
#ifdef UNSP_FASTVERIFY
    if (!tr_log) tr_log = (uint32_t *)malloc(tr_logcap * 4);
#endif
    if (!fdesc) { fdesc = (FDesc *)UNSP_FAST_ALLOC((size_t)FRANGE * sizeof(FDesc)); if (!fdesc) return 0; }
    memset(fdesc, 0, (size_t)FRANGE * sizeof(FDesc));
    { int k = 9 + 1;
#define X(A, B) fast_idx_tab[A][B] = (int8_t)k++;
      FAST_SPEC_LIST(X)
#undef X
    }
    fast_on = 1; return 1;
}
static inline unsigned fast_cost(uint16_t op)                     /* the plain interpreter's cycle counts of the "remaining" group */
{
    unsigned op0 = (op >> 12) & 15, op1 = (op >> 6) & 7, opn = (op >> 3) & 7; unsigned lower = (op1 << 4) | op0;
    if (lower == 0x2d || lower == 0x29) return 4 + 2 * opn;
    switch (op1) { case 0: return 6; case 1: return 2; case 3: return 6; case 4: return opn == 0 ? 3 : (opn == 1 ? 4 : (opn <= 3 ? 7 : 3)); case 5: case 6: return 3; case 7: return 5; default: return 0; }
}
static void fast_decode(UnspCore *c, uint32_t lpc, FDesc *d)
{
    uint16_t op = rd16(c, lpc); d->op = op; d->aux = 0; d->hid = H_GEN;
    if (c->hook && c->hookmask[lpc & 0xff] && c->hookhi[((lpc >> 8) ^ (lpc >> 16)) & 0xff]) { d->hid = H_HOOK; return; }
#ifdef UNSP_TR
    if (tr_on) { uint32_t fi, ei; if (tr_find_idx(lpc, &fi, &ei) && ei < 256) { d->hid = H_TR; d->op = (uint16_t)fi; d->aux = (uint8_t)ei; return; } }
#endif
    unsigned op0 = op >> 12, opa = (op >> 9) & 7, op1 = (op >> 6) & 7, opn = (op >> 3) & 7, opb = op & 7;
    unsigned pageleft = 0x10000u - (lpc & 0xffff);                    /* an instruction whose successor would cross a code page boundary is left to the plain code (it carries into the page bits) */
    if (op0 == 0xf) {
        unsigned g = (op & 0x01c0) >> 6;
        if (g == 1 && (op & 0xf3c0) == 0xf040 && pageleft >= 3) d->hid = H_CALL;
        else if (g == 2 && (op & 0xffc0) == 0xfe80 && pageleft >= 2) d->hid = H_GOTO;
        else if (pageleft > 1 && (op & 0xffc0) == 0xfe00) d->hid = H_DSI;
        else if (pageleft > 1 && (op & 0xf1f8) == 0xf028 && (op & 7) < 6) d->hid = H_DSR;
        else if (pageleft > 1 && (op & 0xf1f8) == 0xf020 && (op & 7) < 6) d->hid = H_RDS;
        return;
    }
    if (op0 < 0xf && opa == 7 && op1 < 2) { if (pageleft <= 1) return; d->hid = (uint8_t)(H_JCC0 + op0); return; }
    if (op0 == 0xe || op == 0x9a98) return;
    unsigned lower = (op1 << 4) | op0;
    if (lower == 0x29 && opn >= 1 && opa + opn == 7) { d->hid = H_POPPC; return; }
    if (opa == 7 || (op1 >= 3 && op1 <= 6 && opb == 7)) return;
    if (lower == 0x29 && opa + opn >= 6) return;
    int idx = fast_rem_index(op0, op1); if (idx < 0) return;
    if (op1 == 4 && opn >= 1 && opn <= 3) { if (pageleft <= 2) return; } else if (pageleft <= 1) return;
    d->hid = (uint8_t)(H_REM0 + idx);
}

#ifdef UNSP_FASTVERIFY
#define IRQ_NOTVER && !fast_verifying
#else
#define IRQ_NOTVER
#endif
__attribute__((optimize("Os"))) UNSP_FAST_ATTR uint64_t unsp_run_fast(UnspCore *c, uint32_t count, uint64_t limit)
{
    TrRegs *t = (TrRegs *)c->r;
    uint32_t lpc = LPC(c); uint64_t ni = 0; uint32_t cyc = 0; FDesc *d;
    static const void *htab[H_REM0 + 40]; static int htab_init;
    if (!htab_init) {
        htab[H_UNDEC] = &&L_UNDEC; htab[H_GEN] = &&L_GEN; htab[H_HOOK] = &&L_HOOK; htab[H_TR] = &&L_TR; htab[H_CALL] = &&L_CALL; htab[H_GOTO] = &&L_GOTO; htab[H_POPPC] = &&L_POPPC;
        htab[H_JCC0 + 0] = &&L_J0; htab[H_JCC0 + 1] = &&L_J1; htab[H_JCC0 + 2] = &&L_J2; htab[H_JCC0 + 3] = &&L_J3; htab[H_JCC0 + 4] = &&L_J4; htab[H_JCC0 + 5] = &&L_J5; htab[H_JCC0 + 6] = &&L_J6;
        htab[H_JCC0 + 7] = &&L_J7; htab[H_JCC0 + 8] = &&L_J8; htab[H_JCC0 + 9] = &&L_J9; htab[H_JCC0 + 10] = &&L_J10; htab[H_JCC0 + 11] = &&L_J11; htab[H_JCC0 + 12] = &&L_J12; htab[H_JCC0 + 13] = &&L_J13; htab[H_JCC0 + 14] = &&L_J14;
        htab[H_REM0 + 0] = &&L_REM_0; htab[H_REM0 + 1] = &&L_REM_1; htab[H_REM0 + 2] = &&L_REM_3; htab[H_REM0 + 3] = &&L_REM_4; htab[H_REM0 + 4] = &&L_REM_5; htab[H_REM0 + 5] = &&L_REM_6; htab[H_REM0 + 6] = &&L_REM_7;
        htab[H_REM0 + 7] = &&L_REM_9_2; htab[H_REM0 + 8] = &&L_REM_13_2;
        htab[H_DSI] = &&L_DSI; htab[H_DSR] = &&L_DSR; htab[H_RDS] = &&L_RDS;
        { int k_ = 9;
#define X(A, B) htab[H_REM0 + k_++] = &&L_S_##A##_##B;
          FAST_SPEC_LIST(X)
#undef X
        }
        htab_init = 1;
    }
    if (lpc - FBASE >= FRANGE) return 0;
    if (c->sirq && (c->enable_irq | c->enable_fiq) IRQ_NOTVER) { check_irqs(c); lpc = LPC(c); if (lpc - FBASE >= FRANGE) return 0; }
    d = fdesc + (lpc - FBASE);
#ifdef UNSP_FASTPROF
#define NEXT() do { fast_hist[lpc - FBASE]++; goto *htab[d->hid]; } while (0)
#else
#define NEXT() goto *htab[d->hid]
#endif
#define SETPAGE(nl) do { if (((nl) ^ lpc) & 0x3f0000u) c->r[U_SR] = (c->r[U_SR] & 0xffc0u) | ((nl) >> 16); } while (0)
#define ADV(n) do { lpc += (n); d += (n); } while (0)
#define FLUSH() do { c->cycles += cyc; cyc = 0; } while (0)
#define JUMP(nl) do { uint32_t j_ = (nl) & 0x3fffffu; SETPAGE(j_); lpc = j_; FLUSH(); if (__builtin_expect(c->cycles >= limit || ni >= count || lpc - FBASE >= FRANGE, 0)) goto exit_sync; d = fdesc + (lpc - FBASE); } while (0)
    NEXT();
L_UNDEC: fast_decode(c, lpc, d); NEXT();
L_HOOK:
    FLUSH(); c->r[U_PC] = lpc & 0xffff;
#ifdef UNSP_FASTVERIFY
    if (ni) goto exit_sync;                      /* verify build: end the verified stretch before the host's function replacement runs */
    fast_hook_hit = 1;
#endif
    if (c->hook(c, lpc)) { ni++; if (c->stop) goto exit_from_c; lpc = LPC(c); goto reload; }
    goto gen_body;
L_TR:
    FLUSH();
#ifdef UNSP_TR
    c->r[U_PC] = lpc & 0xffff; unsp_tr_calls++; tr_fns[d->op](c, d->aux);
    if (LPC(c) != lpc) { if (c->sirq && (c->enable_irq | c->enable_fiq) IRQ_NOTVER) check_irqs(c); lpc = LPC(c); if (c->cycles >= limit) goto exit_from_c; goto reload; }
#endif
    goto gen_body;
L_GEN:
    FLUSH(); c->r[U_PC] = lpc & 0xffff;
gen_body: {
        uint16_t op = rd16(c, lpc);
        add_lpc(c, 1);
        unsigned op0 = op >> 12, opa = (op >> 9) & 7, op1 = (op >> 6) & 7;
        if (op0 == 0xf) execute_fxxx(c, op);
        else if (op0 < 0xf && opa == 7 && op1 < 2) execute_jumps(c, op);
        else if (op0 == 0xe) execute_exxx(c, op);
        else if (fast_rem_ok(op)) fast_rem(c, op);
        else execute_remaining(c, op);
        ni++;
        if (c->sirq && (c->enable_irq | c->enable_fiq) && op != 0x9a98 IRQ_NOTVER) check_irqs(c);
        if (c->stop || c->cycles >= limit || ni >= count) goto exit_from_c;
        lpc = LPC(c);
    }
reload:
    if (lpc - FBASE >= FRANGE) goto exit_from_c;
    d = fdesc + (lpc - FBASE); NEXT();
exit_sync:
    FLUSH(); c->r[U_PC] = lpc & 0xffff;
exit_from_c:
    c->instr += ni; unsp_fast_instr += ni;
    return ni;

#define REM_FETCH(B) unsigned len_ = 1; uint16_t e0_ = 0; if ((B) == 4) { unsigned n_ = (op >> 3) & 7; if (n_ - 1u < 3u) { len_ = 2; e0_ = rd16(c, lpc + 1); } }
#define REM_COST(B) ((B) == 0 ? 6u : (B) == 1 ? 2u : (B) == 3 ? 6u : (B) == 4 ? (((op >> 3) & 7) == 0 ? 3u : (((op >> 3) & 7) == 1 ? 4u : (((op >> 3) & 7) <= 3 ? 7u : 3u))) : ((B) == 5 || (B) == 6) ? 3u : (B) == 7 ? 5u : 0u)
#define X(B) L_REM_##B: { uint16_t op = d->op; REM_FETCH(B) t_rem_k(c, t, op, e0_, 15, (op >> 12) & 15, B); cyc += REM_COST(B); ni++; ADV(len_); NEXT(); }
#define XPP(A, B) L_REM_##A##_##B: { uint16_t op = d->op; t_rem_k(c, t, op, 0, 15, A, B); cyc += 4 + 2 * ((op >> 3) & 7); ni++; ADV(1); NEXT(); }
    FAST_REM_LIST(X)
#undef X
#undef XPP
#define XS(A, B) L_S_##A##_##B: { uint16_t op = d->op; REM_FETCH(B) t_rem_k(c, t, op, e0_, 15, A, B); cyc += REM_COST(B); ni++; ADV(len_); NEXT(); }
    FAST_SPEC_LIST(XS)
#undef XS
L_DSI: { c->r[U_SR] = (c->r[U_SR] & 0x03ff) | ((uint32_t)(d->op & 0x3f) << 10); cyc += 1; ni++; ADV(1); NEXT(); }
L_DSR: { c->r[U_SR] = (c->r[U_SR] & 0x03ff) | ((c->r[d->op & 7] & 0x3f) << 10); cyc += 1; ni++; ADV(1); NEXT(); }
L_RDS: { c->r[d->op & 7] = (c->r[U_SR] >> 10) & 0x3f; cyc += 1; ni++; ADV(1); NEXT(); }
L_CALL: {
        uint16_t op = d->op; uint16_t e0 = rd16(c, lpc + 1); uint32_t ret = lpc + 2;
        t_push(c, t, (uint16_t)ret, U_SP); t_push(c, t, c->r[U_SR], U_SP);
        cyc += 10; ni++;
        JUMP((((uint32_t)(op & 0x3f)) << 16) | e0); NEXT();
    }
L_GOTO: { uint16_t op = d->op; uint16_t e0 = rd16(c, lpc + 1); cyc += 6; ni++; JUMP((((uint32_t)(op & 0x3f)) << 16) | e0); NEXT(); }
L_POPPC: {
        uint16_t op = d->op; unsigned n = (op >> 3) & 7, r = (op >> 9) & 7, opb = op & 7;
        while (n--) { ++r; RR(r) = t_pop(c, t, opb); }
        cyc += 4 + 2 * ((op >> 3) & 7); ni++; FLUSH();
        { uint32_t nl = ((c->r[U_SR] & 0x3f) << 16) | (c->r[U_PC] & 0xffff); lpc = nl; if (__builtin_expect(c->cycles >= limit || ni >= count || lpc - FBASE >= FRANGE, 0)) goto exit_sync; d = fdesc + (lpc - FBASE); }
        NEXT();
    }
#define JCC(K, COND) L_J##K: { uint32_t sr = c->r[U_SR]; if (COND) { cyc += 4; ni++; JUMP(lpc + 1 + (((d->op) & 0x40) ? -(int32_t)((d->op) & 0x3f) : (int32_t)((d->op) & 0x3f))); NEXT(); } cyc += 2; ni++; ADV(1); NEXT(); }
    JCC(0, !(sr & U_C)) JCC(1, (sr & U_C) != 0) JCC(2, !(sr & U_S)) JCC(3, (sr & U_S) != 0) JCC(4, !(sr & U_Z)) JCC(5, (sr & U_Z) != 0)
    JCC(6, !(sr & U_N)) JCC(7, (sr & U_N) != 0) JCC(8, (sr & (U_Z | U_C)) != U_C) JCC(9, (sr & (U_Z | U_C)) == U_C) JCC(10, (sr & (U_Z | U_S)) != 0)
    JCC(11, !(sr & (U_Z | U_S))) JCC(12, ((sr & U_N) >> 9) == ((sr & U_S) >> 7)) JCC(13, ((sr & U_N) >> 9) != ((sr & U_S) >> 7)) JCC(14, 1)
#undef JCC
}
#endif
