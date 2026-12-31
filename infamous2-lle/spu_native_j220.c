/*
 * spu_native_j220.c -- Native ARM64 NEON BSP polygon clipper for inFAMOUS 2
 * (jobmod_9cb47b0cc0eb_e60c0, LS 0x68D8 + 0x60A0 + 0x5A98 + 0x4A88).
 *
 * Adapted for AArch64 NEON from ThiagoFraga761/infamous2-pc
 * (work/port/job220_native.c, MIT).
 *
 * Compiled as region-style code (-O3 -frounding-math -ffp-contract=off):
 * callers enter under SPR_CSR_RZ (ARM64 FPCR = FZ | RZ). Every store goes
 * through a copy-on-first-write journal; any exponent-255 operand, ARM64
 * FPSR overflow/invalid sticky bit, misaligned pointer, or runaway walk
 * undoes all stores cleanly and falls back to the lifted SPU region.
 *
 * Runtime switches:
 *   PS3_SPU_NATIVE_J220=0|1|2|stats   default 1 (infamous2_android.cpp overrides until proven).
 *       2 = live compare: native runs on a copy of LS and GPRs, then the region runs on the
 *       real state and its result stands. All 256 KB of LS, pc and r0/r1/r3/r80-r127 are
 *       compared; mismatches are logged (first 8) and totals every 20000 calls and at exit.
 *   PS3RECOMP_AB_PERIOD with PS3RECOMP_AB_SCOPE=new: in-run A/B of mode 1.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spu_region.h"

#if SPU_REGIONS_OK && defined(__aarch64__)
#include <arm_neon.h>
#ifndef INF2_J220_HOST_TEST
#include "rsx_ab.h"                 /* PS3RECOMP_AB_PERIOD, PS3RECOMP_AB_SCOPE=new */
#endif

#define LSQ 0x3FFF0u

static inline __attribute__((unused)) void j220_unused(void)
{
    (void)spu_regions_const_changed;
    (void)spu_regions_init;
}

typedef uint32x4_t NV;

/* Copy-on-first-write journal of local-store quads, to undo an abandoned run */
typedef struct {
    uint64_t bm[SPU_LS_SIZE / 16 / 64];
    uint32_t n;
    uint16_t list[SPU_LS_SIZE / 16];
    uint8_t  save[SPU_LS_SIZE];
} J220Journal;

typedef struct {
    uint8_t*     ls;
    J220Journal* j;
    int          bad;    /* 1 float, 2 layout, 3 runaway */
} J220B;

static inline NV j220_lq(const J220B* b, uint32_t a)
{
    return vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(b->ls + (a & LSQ))));
}

static inline void j220_sq(J220B* b, uint32_t a, NV v)
{
    const uint32_t q = a & LSQ, i = q >> 4;
    J220Journal* j = b->j;
    if (!((j->bm[i >> 6] >> (i & 63)) & 1ull)) {
        j->bm[i >> 6] |= 1ull << (i & 63);
        j->list[j->n++] = (uint16_t)i;
        memcpy(j->save + q, b->ls + q, 16);
    }
    vst1q_u8(b->ls + q, vrev32q_u8(vreinterpretq_u8_u32(v)));
}

static void j220_undo(J220Journal* j, uint8_t* ls)
{
    for (uint32_t k = j->n; k-- > 0;) {
        const uint32_t i = j->list[k];
        memcpy(ls + 16u * i, j->save + 16u * i, 16);
        j->bm[i >> 6] = 0;
    }
    j->n = 0;
}

static void j220_clear(J220Journal* j)
{
    for (uint32_t k = 0; k < j->n; k++) j->bm[j->list[k] >> 6] = 0;
    j->n = 0;
}

#define W(v, i)       vgetq_lane_u32((v), (i))
#define SETW(v, i, x) vsetq_lane_u32((uint32_t)(x), (v), (i))
#define ROT1(v)       vextq_u32((v), (v), 1)
#define ROT2(v)       vextq_u32((v), (v), 2)
#define ROT3(v)       vextq_u32((v), (v), 3)
#define SPLAT(v, i)   vdupq_laneq_u32((v), (i))
#define ADDI(v, k)    vaddq_u32((v), vdupq_n_u32((uint32_t)(int32_t)(k)))
#define FV(v)         vreinterpretq_f32_u32(v)
#define IV(v)         vreinterpretq_u32_f32(v)

static inline NV splat(uint32_t x) { return vdupq_n_u32(x); }

static inline void j220_sw(J220B* b, uint32_t a, int i, uint32_t x)
{
    NV q = j220_lq(b, a);
    switch (i) {
    case 0: q = SETW(q, 0, x); break;
    case 1: q = SETW(q, 1, x); break;
    case 2: q = SETW(q, 2, x); break;
    default: q = SETW(q, 3, x); break;
    }
    j220_sq(b, a, q);
}

static inline float32x4_t j_fs(NV x, NV y) { return vsubq_f32(FV(x), FV(y)); }
static inline float32x4_t j_fm(NV x, NV y) { return vmulq_f32(FV(x), FV(y)); }
static inline float32x4_t j_fma(NV x, NV y, NV z) { return vfmaq_f32(FV(z), FV(x), FV(y)); }
static inline float32x4_t j_fnms(NV x, NV y, NV z) { return vfmsq_f32(FV(z), FV(x), FV(y)); }

static inline NV j_canon(float32x4_t r)
{
    const NV v = IV(r);
    const NV nz = vtstq_u32(v, splat(0x7F800000u));
    return vandq_u32(v, nz);
}

static inline void j_e255(J220B* b, NV v, int xyz_only)
{
    const NV s = xyz_only ? vsetq_lane_u32(0u, vshlq_n_u32(v, 1), 3) : vshlq_n_u32(v, 1);
    if (SPR_UNLIKELY(vmaxvq_u32(s) >= 0xFF000000u)) b->bad = 1;
}

static inline int j_fgt0(NV x, NV y)
{
    return vgetq_lane_f32(FV(x), 0) > vgetq_lane_f32(FV(y), 0);
}

static inline NV j_vabs(NV x) { return vandq_u32(x, splat(0x7FFFFFFFu)); }

static inline NV j_frest_fi(NV x)
{
    return spr_fi(x, spr_frest(x));
}

static inline uint32_t j_fix32(uint32_t x)
{
    const uint32_t e = (x >> 23) & 0xFFu;
    if ((x & 0x80000000u) || e == 0u) return 0u;
    uint32_t u;
    if (e >= 127u) u = 0xFFFFFFFFu;
    else {
        const uint32_t m = (x & 0x7FFFFFu) | 0x800000u;
        u = e >= 118u ? (m << (e - 118u)) : (118u - e >= 32u ? 0u : (m >> (118u - e)));
    }
    if (!u) return 0u;
    const int n = 31 - __builtin_clz(u);
    const uint32_t mant = n >= 23 ? (u >> (n - 23)) : (u << (23 - n));
    return ((uint32_t)(n + 127 - 32) << 23) | (mant & 0x7FFFFFu);
}

static inline NV j_vfix32(NV x)
{
    const uint32_t a[4] = { j_fix32(W(x, 0)), j_fix32(W(x, 1)), j_fix32(W(x, 2)), j_fix32(W(x, 3)) };
    return vld1q_u32(a);
}

static inline NV j_dot3(NV x, NV y)
{
    const float32x4_t p = vmulq_f32(FV(SETW(x, 3, 0u)), FV(SETW(y, 3, 0u)));
    const float s = (vgetq_lane_f32(p, 0) + vgetq_lane_f32(p, 1)) + vgetq_lane_f32(p, 2);
    return IV(vsetq_lane_f32(s, vdupq_n_f32(0.0f), 0));
}

static inline NV j_pdist(J220B* b, NV pl, NV v, NV dsp)
{
    j_e255(b, v, 1);
    const float d = vgetq_lane_f32(FV(j_dot3(pl, v)), 0) - vgetq_lane_f32(FV(dsp), 0);
    return IV(vsetq_lane_f32(d, vdupq_n_f32(0.0f), 0));
}

static inline void j_lappend(J220B* b, uint32_t l, NV e)
{
    const NV h = j220_lq(b, l);
    const uint32_t c = W(h, 0);
    j220_sq(b, l, SETW(h, 0, c + 1u));
    j220_sq(b, c * 16u + l + 16u, e);
}

static inline NV j_psize(NV c) { return ADDI(vshlq_n_u32(ADDI(c, 2), 4), 32); }

static inline void j_qcopy(J220B* b, uint32_t dst, uint32_t src, int32_t n)
{
    for (int32_t k = 0; k < n; k++) j220_sq(b, dst + 16u * (uint32_t)k, j220_lq(b, src + 16u * (uint32_t)k));
}

static inline void j_crossings(J220B* b, NV pl, NV A, NV Bv, NV C, NV D, NV* nv1, NV* nv2)
{
    const NV nx = SPLAT(pl, 0), ny = SPLAT(pl, 1), nz = SPLAT(pl, 2), dsp = SPLAT(pl, 3), one = splat(0x3F800000u);
    j_e255(b, A, 0); j_e255(b, Bv, 0); j_e255(b, C, 0); j_e255(b, D, 0);
    const NV CA = IV(j_fs(C, A)), DB = IV(j_fs(D, Bv));
    const uint32_t xa[4] = { W(C, 0), W(A, 0), W(D, 0), W(Bv, 0) };
    const uint32_t ya[4] = { W(C, 1), W(A, 1), W(D, 1), W(Bv, 1) };
    const uint32_t za[4] = { W(C, 2), W(A, 2), W(D, 2), W(Bv, 2) };
    const NV X = vld1q_u32(xa), Y = vld1q_u32(ya), Z = vld1q_u32(za);
    const NV dd = j_canon(j_fs(IV(j_fma(Z, nz, IV(j_fma(X, nx, IV(j_fm(Y, ny)))))), dsp));
    const NV dr = ROT1(dd);
    NV den = j_canon(j_fs(dr, dd));
    den = SETW(SETW(den, 1, 0x3F800000u), 3, 0x3F800000u);
    const NV e = j_frest_fi(den);
    j_e255(b, e, 0);
    const NV rcp = IV(j_fma(IV(j_fnms(e, den, one)), e, e));
    const NV t = j_vfix32(IV(j_fm(rcp, dr)));
    *nv1 = j_canon(j_fma(SPLAT(t, 0), CA, A));
    *nv2 = j_canon(j_fma(SPLAT(t, 2), DB, Bv));
}

static void j_split(J220B* b, int both, uint32_t S, NV pl, uint32_t L, uint32_t ln, uint32_t lp, NV r1)
{
    const uint32_t sp = W(r1, 0);
    j220_sq(b, sp - 0x50u, r1);
    const int32_t cnt = (int32_t)W(j220_lq(b, L), 0);
    if (cnt <= 0) return;
    const NV dsp = SPLAT(pl, 3);
    j_e255(b, pl, 0);
    const NV c99 = splat(0x3F7FBE76u), c01 = splat(0x3DCCCCCCu), zero = splat(0u);
    uint32_t ea = L + 16u;
    for (int32_t k = 0; k < cnt && !b->bad; k++, ea += 16u) {
        const NV E = j220_lq(b, ea);
        const uint32_t p = W(E, 0);
        if (p & 15u) { b->bad = 2; return; }
        const NV pp = j220_lq(b, p);
        const NV v0 = j220_lq(b, W(j220_lq(b, p + 0x20u), 0));
        j_e255(b, pp, 1);
        const NV dn = j_dot3(pl, pp);
        const NV d0 = j_pdist(b, pl, v0, dsp);
        if (j_fgt0(j_vabs(dn), c99) && j_fgt0(c01, j_vabs(d0))) {
            j_lappend(b, lp, E);
            if (both) j_lappend(b, ln, E);
            continue;
        }
        const int32_t n = (int32_t)W(j220_lq(b, p + 0x10u), 1);
        if (n <= 0 || n > 4096) { b->bad = 2; return; }
        const uint32_t vb = p + 0x20u;
        int32_t slot[3] = { -1, -1, -1 };
        int prev = j_fgt0(zero, j_pdist(b, pl, j220_lq(b, W(j220_lq(b, vb + 16u * (uint32_t)(n - 1)), 0)), dsp));
        int cur = prev;
        for (int32_t i = 0; i < n; i++) {
            cur = j_fgt0(zero, j_pdist(b, pl, j220_lq(b, W(j220_lq(b, vb + 16u * (uint32_t)i), 0)), dsp));
            slot[cur + (prev ^ 1)] = i;
            prev = cur;
        }
        j220_sq(b, sp - 0x30u, splat((uint32_t)slot[0]));
        j220_sq(b, sp - 0x20u, splat((uint32_t)slot[1]));
        j220_sq(b, sp - 0x10u, splat((uint32_t)slot[2]));
        if (b->bad) return;
        const int32_t s0 = slot[0], s2 = slot[2];
        if (s0 < 0) {
            if (!cur) j_lappend(b, lp, E);
            else if (both) j_lappend(b, ln, E);
            continue;
        }
        const int32_t a0 = (s0 + n - 1) % n, a2 = (s2 + n - 1) % n;
        const NV sq = j220_lq(b, S + 0x50u);
        const NV t32 = ADDI(ROT3(sq), -32), t16 = ADDI(ROT3(sq), -16);
        if (W(t32, 0) & 15u) { b->bad = 2; return; }
        j220_sq(b, S + 0x50u, SETW(sq, 3, W(t32, 0)));
        const uint32_t ea0 = W(j220_lq(b, vb + 16u * (uint32_t)a0), 0);
        const uint32_t ea2 = W(j220_lq(b, vb + 16u * (uint32_t)a2), 0);
        const uint32_t ec  = W(j220_lq(b, vb + 16u * (uint32_t)s0), 0);
        const uint32_t ed  = W(j220_lq(b, vb + 16u * (uint32_t)s2), 0);
        const NV A = j220_lq(b, ea0), Bv = j220_lq(b, ea2), C = j220_lq(b, ec), D = j220_lq(b, ed);
        NV nv1, nv2;
        j_crossings(b, pl, A, Bv, C, D, &nv1, &nv2);
        if (b->bad) return;
        j220_sq(b, W(t32, 0), nv1);
        j220_sq(b, W(t16, 0), nv2);
        NV P1, P2 = zero;
        if (s2 > s0) {
            const int32_t c1 = s2 - s0;
            P1 = ADDI(t32, -(32 + 16 * (c1 + 2)));
            const uint32_t q1 = W(P1, 0);
            const NV h = j220_lq(b, p + 0x10u);
            j220_sq(b, S + 0x50u, SETW(j220_lq(b, S + 0x50u), 3, q1));
            j220_sw(b, q1 + 0x10u, 0, W(h, 0));
            j220_sw(b, q1 + 0x10u, 1, (uint32_t)(c1 + 2));
            j_qcopy(b, q1 + 0x20u, vb + 16u * (uint32_t)s0, c1);
            j220_sq(b, q1 + 16u * (uint32_t)c1 + 0x30u, t32);
            j220_sq(b, q1 + 16u * (uint32_t)c1 + 0x20u, t16);
            if (both) {
                const int32_t c2 = n - c1;
                const NV h2 = j220_lq(b, p + 0x10u), sq3 = j220_lq(b, S + 0x50u);
                P2 = vsubq_u32(ROT3(sq3), j_psize(ADDI(ROT1(h2), -c1)));
                const uint32_t q2 = W(P2, 0);
                j220_sq(b, S + 0x50u, SETW(sq3, 3, q2));
                j220_sw(b, q2 + 0x10u, 0, W(h2, 0));
                j220_sw(b, q2 + 0x10u, 1, (uint32_t)(c2 + 2));
                j_qcopy(b, q2 + 0x20u, vb, s0);
                j_qcopy(b, q2 + 0x20u + 16u * (uint32_t)(s0 + 2), vb + 16u * (uint32_t)s2, n - s2);
                j220_sq(b, q2 + 16u * (uint32_t)s0 + 0x30u, t16);
                j220_sq(b, q2 + 16u * (uint32_t)s0 + 0x20u, t32);
            }
        } else {
            const int32_t c1 = n - (s0 - s2);
            const NV h = j220_lq(b, p + 0x10u);
            P1 = vsubq_u32(t32, j_psize(ADDI(ROT1(h), -(s0 - s2))));
            const uint32_t q1 = W(P1, 0);
            j220_sq(b, S + 0x50u, SETW(j220_lq(b, S + 0x50u), 3, q1));
            j220_sw(b, q1 + 0x10u, 0, W(h, 0));
            j220_sw(b, q1 + 0x10u, 1, (uint32_t)(c1 + 2));
            j_qcopy(b, q1 + 0x20u, vb, s2);
            j_qcopy(b, q1 + 0x20u + 16u * (uint32_t)(s2 + 2), vb + 16u * (uint32_t)s0, n - s0);
            if (both) {
                j220_sq(b, q1 + 16u * (uint32_t)s2 + 0x30u, t32);
                j220_sq(b, q1 + 16u * (uint32_t)s2 + 0x20u, t16);
                const int32_t c2 = s0 - s2;
                const NV sq3 = j220_lq(b, S + 0x50u), h2 = j220_lq(b, p + 0x10u);
                P2 = ADDI(ROT3(sq3), -(32 + 16 * (c2 + 2)));
                const uint32_t q2 = W(P2, 0);
                j220_sq(b, S + 0x50u, SETW(sq3, 3, q2));
                j220_sw(b, q2 + 0x10u, 0, W(h2, 0));
                j220_sw(b, q2 + 0x10u, 1, (uint32_t)(c2 + 2));
                j_qcopy(b, q2 + 0x20u, vb + 16u * (uint32_t)s2, c2);
                j220_sq(b, q2 + 16u * (uint32_t)c2 + 0x30u, t16);
                j220_sq(b, q2 + 16u * (uint32_t)c2 + 0x20u, t32);
            } else {
                j220_sq(b, q1 + 16u * (uint32_t)s2 + 0x20u, t16);
                j220_sq(b, q1 + 16u * (uint32_t)s2 + 0x30u, t32);
            }
        }
        j220_sq(b, W(P1, 0), j220_lq(b, p));
        j_lappend(b, lp, P1);
        if (both) {
            j220_sq(b, W(P2, 0), j220_lq(b, p));
            j_lappend(b, ln, P2);
        }
    }
}

static int j_add_nodes(J220B* b, uint32_t S, uint32_t l)
{
    int32_t i = (int32_t)W(j220_lq(b, l), 0) - 1;
    if (i < 0) return 1;
    const uint32_t base = W(j220_lq(b, S + 0x30u), 1);
    if (base & 15u) { b->bad = 2; return 0; }
    for (;; i--) {
        const uint32_t cap = W(j220_lq(b, S + 0x40u), 1);
        const NV s30 = j220_lq(b, S + 0x30u);
        const NV e = j220_lq(b, l + 16u + 16u * (uint32_t)i);
        if (!((int32_t)cap > (int32_t)W(s30, 2))) {
            const NV q = j220_lq(b, S + 0x30u);
            j220_sq(b, S + 0x30u, SETW(q, 0, (W(q, 0) & 0x00FFFFFFu) | 0x01000000u));
            return 0;
        }
        const uint32_t c = W(s30, 2);
        j220_sq(b, S + 0x30u, SETW(s30, 2, c + 1u));
        const uint32_t rec = c * 32u + base;
        j220_sq(b, rec, j220_lq(b, W(e, 0)));
        j220_sw(b, rec + 0x10u, 0, i != 0 ? 1u : 0u);
        j220_sw(b, rec + 0x10u, 1, 0u);
        if (i == 0) return 1;
    }
}

static __attribute__((noinline)) void j_bsp(J220B* b, const u128* g)
{
    const NV r0 = vld1q_u32(g[0]._u32), r1_in = vld1q_u32(g[1]._u32);
    const NV r3 = vld1q_u32(g[3]._u32);
    const uint32_t sp = W(r1_in, 0);
    const uint32_t S = W(r3, 0);
    j220_sq(b, sp - 0x30u, vld1q_u32(g[82]._u32));
    j220_sq(b, sp + 0x10u, r0);
    j220_sq(b, sp - 0x10u, vld1q_u32(g[80]._u32));
    j220_sq(b, sp - 0x20u, vld1q_u32(g[81]._u32));
    j220_sq(b, sp - 0x40u, vld1q_u32(g[83]._u32));
    j220_sq(b, sp - 0x50u, vld1q_u32(g[84]._u32));
    j220_sq(b, sp - 0x60u, vld1q_u32(g[85]._u32));
    j220_sq(b, sp - 0x70u, vld1q_u32(g[86]._u32));
    j220_sq(b, sp - 0x80u, vld1q_u32(g[87]._u32));
    j220_sq(b, sp - 0xA0u, r1_in);
    const NV r1 = ADDI(r1_in, -160);
    if (S & 15u) { b->bad = 2; return; }
    NV N = vld1q_u32(g[4]._u32), L = vld1q_u32(g[5]._u32);
    if (!W(N, 0)) return;
    unsigned steps = 0;
    const NV zero = splat(0u);
    while (!(W(j220_lq(b, S + 0x30u), 0) >> 24)) {
        if (++steps > (1u << 20)) { b->bad = 3; return; }
        const uint32_t n = W(N, 0);
        if (n & 15u) { b->bad = 2; return; }
        const NV lh = j220_lq(b, W(L, 0)), s50 = j220_lq(b, S + 0x50u);
        const NV Lp = vsubq_u32(ROT3(s50), ADDI(vshlq_n_u32(lh, 4), 16));
        j220_sq(b, S + 0x50u, SETW(s50, 3, W(Lp, 0)));
        if (W(Lp, 0) & 15u) { b->bad = 2; return; }
        j220_sw(b, W(Lp, 0), 0, 0u);
        const NV kids = j220_lq(b, n + 0x10u);
        if (!W(kids, 0)) {
            j_split(b, 0, S, j220_lq(b, n), W(L, 0), 0u, W(Lp, 0), r1);
        } else {
            const NV lh2 = j220_lq(b, W(L, 0)), s50b = j220_lq(b, S + 0x50u);
            const NV Ln = vsubq_u32(Lp, ADDI(vshlq_n_u32(lh2, 4), 16));
            j220_sq(b, S + 0x50u, SETW(s50b, 3, W(Ln, 0)));
            if (W(Ln, 0) & 15u) { b->bad = 2; return; }
            j220_sw(b, W(Ln, 0), 0, 0u);
            j_split(b, 1, S, j220_lq(b, n), W(L, 0), W(Ln, 0), W(Lp, 0), r1);
            if (b->bad) return;
            if ((int32_t)W(j220_lq(b, W(Ln, 0)), 0) > 0) {
                const NV s40 = j220_lq(b, S + 0x40u);
                const uint32_t c = W(s40, 3);
                j220_sq(b, S + 0x40u, SETW(s40, 3, c + 1u));
                const uint32_t rec = c * 32u + W(s40, 2);
                j220_sq(b, rec + 0x10u, Ln);
                const NV k = j220_lq(b, n + 0x10u);
                const NV z = vceqq_u32(k, zero);
                j220_sq(b, rec, vbicq_u32(vaddq_u32(N, vshlq_n_u32(k, 5)), z));
            }
        }
        if (b->bad) return;
        NV next = zero;
        if ((int32_t)W(j220_lq(b, W(Lp, 0)), 0) > 0) {
            const NV k = j220_lq(b, n + 0x10u);
            if (!W(k, 1)) {
                const uint32_t before = W(j220_lq(b, S + 0x30u), 2);
                if (j_add_nodes(b, S, W(Lp, 0))) {
                    const uint32_t base = W(j220_lq(b, S + 0x30u), 1);
                    const NV k2 = j220_lq(b, n + 0x10u);
                    j220_sq(b, n + 0x10u, SETW(k2, 1, before - (uint32_t)((int32_t)(n - base) >> 5)));
                }
            } else {
                next = vaddq_u32(N, vshlq_n_u32(ROT1(k), 5));
                if (W(next, 0)) { N = next; L = Lp; continue; }
            }
        }
        const NV s40 = j220_lq(b, S + 0x40u);
        if ((int32_t)W(s40, 3) > 0) {
            const uint32_t c = W(s40, 3);
            j220_sq(b, S + 0x40u, SETW(s40, 3, c - 1u));
            const uint32_t rec = c * 32u + W(s40, 2);
            L = j220_lq(b, rec - 0x10u);
            N = j220_lq(b, rec - 0x20u);
        } else N = next;
        if (!W(N, 0)) return;
    }
}

static int s_j220_mode = -1;       /* 0 off, 1 on, 2 live compare */
static int s_j220_stats = 0;
static unsigned long long s_j220_calls, s_j220_fb, s_j220_cmp, s_j220_bad, s_j220_vol;
static _Thread_local J220Journal* t_j220;

typedef struct {
    uint8_t ls[SPU_LS_SIZE];
    u128    gpr[128];
} J220Cmp;
static _Thread_local J220Cmp* t_j220_cmp;

static void j220_atexit(void)
{
    if (s_j220_mode == 2)
        fprintf(stderr, "[j220 native] compared %llu (%llu differ, %llu declined, %llu volatile-only)\n",
                s_j220_cmp, s_j220_bad, s_j220_fb, s_j220_vol);
    else
        fprintf(stderr, "[j220 native] calls=%llu fallbacks=%llu\n", s_j220_calls, s_j220_fb);
}

static __attribute__((cold, noinline)) int j220_init(void)
{
    const char* e = getenv("PS3_SPU_NATIVE_J220");
    int m = 1, st = 0;
    if (e && *e) {
        if (!strcmp(e, "0") || !strcmp(e, "off")) m = 0;
        else if (!strcmp(e, "2") || !strcmp(e, "check")) { m = 2; st = 1; }
        else if (!strcmp(e, "stats")) { m = 1; st = 1; }
    }
    s_j220_stats = st;
    if (st) atexit(j220_atexit);
    if (m == 2) fprintf(stderr, "[j220 native] live compare on (PS3_SPU_NATIVE_J220=2)\n");
    __atomic_store_n(&s_j220_mode, m, __ATOMIC_RELEASE);
    return m;
}

static inline int j220_ab(void)
{
#ifndef INF2_J220_HOST_TEST
    return rsx_ab_period() <= 0.0 || rsx_ab_new_on();
#else
    return 1;
#endif
}

static int j220_run_into(const u128* gpr, uint8_t* ls)
{
    if (SPR_UNLIKELY(!t_j220)) {
        t_j220 = (J220Journal*)calloc(1, sizeof *t_j220);
        if (!t_j220) return 0;
    }
    J220B b = { ls, t_j220, 0 };
    uint64_t fpsr0 = 0, fpsr1 = 0;
    __asm__ volatile("mrs %0, fpsr" : "=r"(fpsr0));
    uint64_t cleared = fpsr0 & ~0x5ull;   /* clear IOC (bit 0) and OFC (bit 2) */
    __asm__ volatile("msr fpsr, %0" :: "r"(cleared));
    j_bsp(&b, gpr);
    __asm__ volatile("mrs %0, fpsr" : "=r"(fpsr1));
    if (fpsr1 & 0x5ull) b.bad = 1;
    if (b.bad) {
        j220_undo(t_j220, ls);
        if (s_j220_stats) __atomic_fetch_add(&s_j220_fb, 1, __ATOMIC_RELAXED);
        return 0;
    }
    j220_clear(t_j220);
    return 1;
}

int inf2_spu_native_j220(spu_context* ctx, uint8_t* ls)
{
    int m = __atomic_load_n(&s_j220_mode, __ATOMIC_ACQUIRE);
    if (SPR_UNLIKELY(m < 0)) m = j220_init();
    if (m != 1 || !j220_ab()) return 0;
    if (!j220_run_into(ctx->gpr, ls)) return 0;
    if (s_j220_stats) __atomic_fetch_add(&s_j220_calls, 1, __ATOMIC_RELAXED);
    return 1;
}

typedef uint32_t (*inf2_j220_region_fn)(spu_context* ctx, uint8_t* ls, uint32_t csr);

static __attribute__((noinline)) uint32_t j220_live_compare(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_j220_region_fn lifted)
{
    if (SPR_UNLIKELY(!t_j220_cmp)) {
        t_j220_cmp = (J220Cmp*)malloc(sizeof *t_j220_cmp);
        if (!t_j220_cmp) return lifted(ctx, ls, csr);
    }
    J220Cmp* c = t_j220_cmp;
    memcpy(c->ls, ls, SPU_LS_SIZE);
    memcpy(c->gpr, ctx->gpr, sizeof c->gpr);
    if (!j220_run_into(c->gpr, c->ls)) return lifted(ctx, ls, csr);
    const uint32_t want_pc = c->gpr[0]._u32[0] & 0x3FFFCu;
    const uint32_t pc = lifted(ctx, ls, csr);
    int bad = (pc & 0x3FFFCu) != want_pc || memcmp(c->ls, ls, SPU_LS_SIZE) != 0;
    /* 0x68D8 returns void and does not restore r0 into ctx->gpr[0] (r0 is scratch after bi $lr) */
    if (!bad) bad = memcmp(&c->gpr[1], &ctx->gpr[1], 16) != 0;
    if (!bad) bad = memcmp(&c->gpr[80], &ctx->gpr[80], 48 * 16) != 0;
    int vol = 0;
    if (!bad) vol = memcmp(&c->gpr[0], &ctx->gpr[0], 16) || memcmp(&c->gpr[2], &ctx->gpr[2], 78 * 16);
    const unsigned long long n = __atomic_add_fetch(&s_j220_cmp, 1, __ATOMIC_RELAXED);
    if (vol) __atomic_fetch_add(&s_j220_vol, 1, __ATOMIC_RELAXED);
    if (SPR_UNLIKELY(bad)) {
        const unsigned long long nb = __atomic_add_fetch(&s_j220_bad, 1, __ATOMIC_RELAXED);
        if (nb <= 8) {
            spr_csr(csr);
            uint32_t first_ls = 0xFFFFFFFFu, nls = 0;
            for (uint32_t a = 0; a < SPU_LS_SIZE; a += 16)
                if (memcmp(c->ls + a, ls + a, 16)) { if (first_ls == 0xFFFFFFFFu) first_ls = a; nls++; }
            fprintf(stderr, "[j220 native] MISMATCH #%llu (call %llu): pc got=0x%05X want=0x%05X ls_diff_q=%u first=0x%05X r3=0x%08X r4=0x%08X\n",
                    nb, n, want_pc, pc & 0x3FFFCu, nls, first_ls, c->gpr[3]._u32[0], c->gpr[4]._u32[0]);
            spr_csr(SPR_CSR_RZ);
        }
    }
    if (n % 20000ull == 0ull) {
        spr_csr(csr);
        j220_atexit();
        spr_csr(SPR_CSR_RZ);
    }
    return pc;
}

uint32_t inf2_spu_native_j220_068d8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_j220_region_fn lifted)
{
    int m = __atomic_load_n(&s_j220_mode, __ATOMIC_ACQUIRE);
    if (SPR_UNLIKELY(m < 0)) m = j220_init();
    if (!m) return lifted(ctx, ls, csr);
    if (SPR_UNLIKELY(m == 2)) return j220_live_compare(ctx, ls, csr, lifted);
    if (inf2_spu_native_j220(ctx, ls)) {
        ctx->pc = ctx->gpr[0]._u32[0] & 0x3FFFCu;
        return (uint32_t)ctx->pc;
    }
    return lifted(ctx, ls, csr);
}

#else
typedef uint32_t (*inf2_j220_region_fn)(spu_context* ctx, uint8_t* ls, uint32_t csr);
uint32_t inf2_spu_native_j220_068d8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_j220_region_fn lifted)
{
    return lifted(ctx, ls, csr);
}
#endif /* SPU_REGIONS_OK && __aarch64__ */
