/*
 * spu_hle_cull.c -- the visibility test of SPU job jobmod_867e5d2348b3 in host code.
 *
 * The job walks a list of draw records. For the three record kinds that carry
 * a box it calls
 *
 *   0x66F8 (r3 = out, r4 = record + 4)
 *       unpacks the box: one shift byte and three signed bytes (centre), one
 *       shift byte and three unsigned bytes (half extent), each scaled by
 *       2^-18; writes min at out, max at out + 0x10.
 *   0x4030 (r3 = box, r4 = matrix, r5 = camera, r6 = view block, r7 = plane tree)
 *       0x6650  the box through the matrix: centre' = M * centre + M3,
 *               extent' = |M| * extent; min/max into its frame
 *               the near clamp, the size and the distance thresholds of the
 *               view block (+0x70, +0x80)
 *       0x6220  the box against the plane tree: four planes in a row (out if
 *               the far corner is behind any), then nodes of 32 bytes -- a
 *               plane, the "outside" link at +0x10 and the "next" link at
 *               +0x14, both counted in nodes from the node itself -- with a
 *               stack of pending nodes in its frame
 *       returns 0 (not drawn) or 1 in r3.
 *
 * Those two functions are what this file computes. They are leaves: no DMA,
 * no channel, no call out of the image. Everything else of the job (the
 * record walk, its DMA, the WWS job manager protocol) stays the lifted code.
 *
 * What "the same" means here
 *   - r3 and every byte of local store are what the lifted code leaves,
 *     the functions' own stack frames included: the frame saves, the box, the
 *     pending-node stack and the back chain are written to local store in the
 *     program's order, so a later read of stale stack sees the same bytes and
 *     an overlap between a node and the stack behaves as it does there.
 *   - r0, r1 and r80-r82 are restored as the program restores them (r0 and
 *     r80-r82 from the frame).
 *   - r2 and r4-r79 are NOT what the lifted code leaves in them: they are
 *     its scratch values. Nothing reads them: liveness over the whole image
 *     (README, tools/live.py) finds no volatile register live at the six
 *     return sites.
 *
 * Arithmetic: the regions' model (runtime/spu/spu_region.h), because the
 * regions are what runs this job in every build, the PORT_SPU_APPROX_FLOAT
 * ones too (that switch is for spu_recomp.c only). FPCR is round toward zero
 * with flush to zero while a region runs, and the callers of this file are
 * regions. Under it the host's fmul/fadd/fmla give the SPU's result bit for
 * bit unless a value reaches FLT_MAX or an operand has exponent 255; those
 * go through the regions' exact forms (spr_r_*). Two ways to get there:
 *   - "fast": the inputs are bounded so far below that limit that no
 *     intermediate can reach it (the bounds and the sums are at
 *     cull_4030_fast_ok); then the plain operations are used, unchecked;
 *   - "slow": every operation is the checked one. Same code, one constant.
 * A plane that is out of bounds makes its own node slow, nothing else.
 *
 * Knob: PS3_SPU_HLE_CULL = 1 (default) | 0 (the regions' own code) |
 *       check (both, every call; any difference in r3, the registers above
 *       or local store is printed and the process aborts) | stats (1 plus
 *       counters). PS3_SPU_HLE_CULL_FULL=<n>: in check, every n-th call
 *       compares all 256 KB of local store instead of the stack window
 *       (default 64; 1 = always).
 *
 * AArch64 only. Elsewhere, and with the regions off, the wrappers are not
 * referenced and the lifted code runs.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spu_region.h"

typedef uint32_t (*inf2_region_fn)(spu_context* ctx, uint8_t* ls, uint32_t csr);
uint32_t inf2_spu_hle_cull_4030(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted);
uint32_t inf2_spu_hle_cull_66f8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted);
void inf2_spu_hle_cull_set_mode(int m);

#if SPU_REGIONS_OK && defined(__aarch64__)

/* spu_region.h's, for the generated files */
static inline __attribute__((unused)) void cull_unused(void) { (void)spu_regions_const_changed; }

#define CULL_LIKELY(x)   __builtin_expect(!!(x), 1)
#define CULL_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define CULL_I static inline __attribute__((always_inline))

/* ---- mode and counters ---- */
enum { CULL_OFF = 0, CULL_ON = 1, CULL_CHECK = 2, CULL_STATS = 3 };
static int s_mode = -1;
static uint32_t s_full_every = 64;
static struct {
    uint64_t calls4030, native4030, bail4030, slow4030, nodes, slow_nodes, first4_slow, pushes, vis, culled;
    uint64_t calls66f8, native66f8, bail66f8;
    uint64_t checked, checked_full, skipped, mismatch;
} s_st;
#define ST(f) (void)__atomic_fetch_add(&s_st.f, 1, __ATOMIC_RELAXED)

static void cull_stats_print(const char* why)
{
    fprintf(stderr, "[cull hle] %s: 4030 calls=%llu native=%llu bail=%llu slow=%llu vis=%llu culled=%llu nodes=%llu slow_nodes=%llu "
            "first4_slow=%llu pushes=%llu | 66F8 calls=%llu native=%llu bail=%llu | checked=%llu (full LS %llu) skipped=%llu MISMATCH=%llu\n",
            why, (unsigned long long)s_st.calls4030, (unsigned long long)s_st.native4030, (unsigned long long)s_st.bail4030,
            (unsigned long long)s_st.slow4030, (unsigned long long)s_st.vis, (unsigned long long)s_st.culled,
            (unsigned long long)s_st.nodes, (unsigned long long)s_st.slow_nodes, (unsigned long long)s_st.first4_slow, (unsigned long long)s_st.pushes,
            (unsigned long long)s_st.calls66f8, (unsigned long long)s_st.native66f8, (unsigned long long)s_st.bail66f8,
            (unsigned long long)s_st.checked, (unsigned long long)s_st.checked_full, (unsigned long long)s_st.skipped,
            (unsigned long long)s_st.mismatch);
}
static void cull_stats_atexit(void) { cull_stats_print("exit"); }

static __attribute__((cold, noinline)) int cull_mode_init(void)
{
    const char* e = getenv("PS3_SPU_HLE_CULL");
    int m = CULL_ON;
    if (e && *e) {
        if (!strcmp(e, "0") || !strcmp(e, "off")) m = CULL_OFF;
        else if (!strcmp(e, "check") || !strcmp(e, "2")) m = CULL_CHECK;
        else if (!strcmp(e, "stats") || !strcmp(e, "3")) m = CULL_STATS;
    }
    const char* f = getenv("PS3_SPU_HLE_CULL_FULL");
    if (f && *f) { const long v = strtol(f, NULL, 0); s_full_every = v > 0 ? (uint32_t)v : 0; }
    int was = -1;
    if (__atomic_compare_exchange_n(&s_mode, &was, m, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        static const char* const names[] = { "off (regions)", "on", "check (native and regions, abort on a difference)", "on, with counters" };
        fprintf(stderr, "[cull hle] jobmod_867e5d2348b3 0x4030/0x66F8: %s\n", names[m]);
        if (m >= CULL_CHECK) atexit(cull_stats_atexit);
    }
    return s_mode;
}
/* for the tests: 0 off, 1 on, 2 check, 3 stats */
void inf2_spu_hle_cull_set_mode(int m) { if (s_mode < 0) (void)cull_mode_init(); __atomic_store_n(&s_mode, m, __ATOMIC_SEQ_CST); }
CULL_I int cull_mode(void) { const int m = s_mode; return CULL_LIKELY(m >= 0) ? m : cull_mode_init(); }

/* ---- small things ---- */
#define CULL_ONE  0x3F800000u
#define CULL_HALF 0x3F000000u
#define cull_lane(v, k) vdupq_laneq_u32((v), (k))                        /* every lane lane k */
CULL_I V cull_rot4(V v) { return vextq_u32(v, v, 1); }                 /* rotqbyi 4:  (y, z, w, x) */
CULL_I V cull_rot8(V v) { return vextq_u32(v, v, 2); }                 /* rotqbyi 8:  (z, w, x, y) */
CULL_I V cull_lane2(void) { return spr_c(0u, 0u, 0xFFFFFFFFu, 0u); }   /* fsmbi 0x00F0 */
CULL_I V cull_lane3(void) { return spr_c(0u, 0u, 0u, 0xFFFFFFFFu); }   /* fsmbi 0x000F */
/* 2 * |x|'s bits of the largest lane */
CULL_I uint32_t cull_maxmag(V v) { return vmaxvq_u32(vshlq_n_u32(v, 1)); }
/* 2 * the bits of 2^e */
#define CULL_LIM(e) ((uint32_t)(127 + (e)) << 24)

/* the single precision operations: plain, or checked and exact */
CULL_I V o_fm(V a, V b, const int slow)  { return slow ? spr_r_fm(a, b) : spr_fm(a, b); }
CULL_I V o_fa(V a, V b, const int slow)  { return slow ? spr_r_fa(a, b) : spr_fa(a, b); }
CULL_I V o_fs(V a, V b, const int slow)  { return slow ? spr_r_fs(a, b) : spr_fs(a, b); }
CULL_I V o_fma(V a, V b, V c, const int slow) { return slow ? spr_r_fma(a, b, c) : spr_fma(a, b, c); }
CULL_I V o_fms(V a, V b, V c, const int slow) { return slow ? spr_r_fms(a, b, c) : spr_fms(a, b, c); }
CULL_I V o_fcgt(V a, V b, const int slow) { return slow ? spr_r_fcgt(a, b) : spr_fcgt(a, b); }

/* ---- 0x6220: the first four planes ----
 * 0x6240-0x6400. The far corner's products are the larger of plane * min and
 * plane * max per axis (fcgt, selb), summed (x + y) + z; out if plane.w is
 * greater. Returns nonzero if any of the four says out. */
CULL_I uint32_t cull_first4(const V p[4], V bmin, V bmax, const int slow)
{
    const V one = spr_splat(CULL_ONE);
    const V minw = spr_k(spr_selw(bmin, one, cull_lane3()));
    const V maxw = spr_k(spr_selw(bmax, one, cull_lane3()));
    V any = spr_splat(0u);
    for (int k = 0; k < 4; k++) {
        const V pl = spr_k(p[k]);
        const V a = o_fm(pl, minw, slow);
        const V b = o_fm(pl, maxw, slow);
        const V g = o_fcgt(a, b, slow);
        const V m = spr_selw(b, a, g);
        const V s = o_fa(o_fa(spr_k(cull_lane(m, 0)), spr_k(cull_lane(m, 1)), slow), spr_k(cull_lane(m, 2)), slow);
        any = spr_or(any, o_fcgt(spr_k(cull_lane(pl, 3)), s, slow));
    }
    return spr_w0(any);
}

/* ---- 0x6220: one node of the loop (0x644C-0x64D0) ----
 * Low word nonzero: the box is wholly in front (smallest corner's distance
 * > 0). Else high word nonzero: wholly behind (0 > largest corner's). Else
 * it straddles the plane. */
static __attribute__((noinline, cold)) uint64_t cull_node_slow(V p, V bmin, V bmax)
{
    p = spr_k(p);
    const V a = spr_r_fm(p, spr_k(bmin));
    const V b = spr_r_fm(p, spr_k(bmax));
    const V g = spr_r_fcgt(a, b);
    const V hi = spr_selw(b, a, g);                 /* r47: the larger products */
    const V lo = spr_selw(a, b, g);                 /* r49: the smaller */
    const V shi = spr_r_fa(spr_r_fa(spr_k(cull_lane(hi, 0)), spr_k(cull_lane(hi, 1))), spr_k(cull_lane(hi, 2)));    /* r36 */
    const V slo = spr_r_fa(spr_r_fa(spr_k(cull_lane(lo, 0)), spr_k(cull_lane(lo, 1))), spr_k(cull_lane(lo, 2)));    /* r35 */
    const V d = spr_r_fs(spr_k(spr_selw(slo, shi, spr_c(0u, 0xFFFFFFFFu, 0u, 0u))), spr_k(cull_lane(p, 3)));         /* r3 */
    const V zero = spr_k(spr_splat(0u));
    const uint32_t in = spr_w0(spr_r_fcgt(spr_k(cull_lane(d, 0)), zero));
    const uint32_t out = spr_w0(spr_r_fcgt(zero, spr_k(cull_lane(d, 1))));
    return (uint64_t)in | (uint64_t)out << 32;
}
CULL_I uint64_t cull_node_fast(V p, float32x4_t bmin, float32x4_t bmax)
{
    const float32x4_t pf = vreinterpretq_f32_u32(p);
    const float32x4_t a = vmulq_f32(pf, bmin), b = vmulq_f32(pf, bmax);
    const uint32x4_t g = spr_k(vcgtq_f32(a, b));
    const float32x4_t hi = vbslq_f32(g, a, b), lo = vbslq_f32(g, b, a);
    /* lane 0 the smaller products' sum, lane 1 the larger's: (x + y) + z, as the program adds */
    const float32x2_t x = vzip1_f32(vget_low_f32(lo), vget_low_f32(hi));
    const float32x2_t y = vzip2_f32(vget_low_f32(lo), vget_low_f32(hi));
    const float32x2_t z = vzip1_f32(vget_high_f32(lo), vget_high_f32(hi));
    float32x2_t s = vadd_f32(x, y);
    __asm__("" : "+w"(s));
    s = vadd_f32(s, z);
    __asm__("" : "+w"(s));
    float32x2_t d = vsub_f32(s, vdup_laneq_f32(pf, 3));
    __asm__("" : "+w"(d));
    const uint32x2_t r = vbsl_u32(vcreate_u32(0xFFFFFFFFull), vcgtz_f32(d), vcltz_f32(d));
    return vget_lane_u64(vreinterpret_u64_u32(r), 0);
}

/* ---- 0x6220: the loop over the tree (0x640C-0x64FC) ----
 * sp19 is r19, the top of the pending stack in the function's frame; the
 * count is r24. Every load and store goes to local store when the program's
 * does. Returns r3: 1 the box is in, 0 it is out. */
#define CULL_LIM_PLANE CULL_LIM(60)
CULL_I uint32_t cull_walk(uint8_t* ls, uint32_t n, V bmin, V bmax, uint32_t sp19, const int slow, const int stats)
{
    const float32x4_t fmin = vreinterpretq_f32_u32(bmin), fmax = vreinterpretq_f32_u32(bmax);
    uint32_t cnt = 0;
    for (;;) {
        const V p = spr_ld(ls, n);                                  /* 0x644C */
        uint64_t x;
        if (CULL_UNLIKELY(slow || cull_maxmag(p) >= CULL_LIM_PLANE)) {
            if (stats) ST(slow_nodes);
            x = cull_node_slow(p, bmin, bmax);
        } else
            x = cull_node_fast(p, fmin, fmax);
        if (stats) ST(nodes);
        if ((uint32_t)x == 0) {
            if ((x >> 32) != 0) {                                   /* 0x64D0: behind this plane */
                const uint32_t l = spr_ldk(ls, n + 0x10u, 0);
                n += l << 5;
                if (l) continue;
                if (!cnt) return 0;                                 /* 0x6404 */
                sp19 -= 4;                                          /* 0x64E8 */
                cnt--;
                n = spr_ldw(ls, sp19, sp19);
                continue;
            }
            const uint32_t l = spr_ldk(ls, n + 0x10u, 0);           /* 0x640C: straddles */
            if (l) {
                const V old = spr_ld(ls, sp19);
                cnt++;
                if (stats) ST(pushes);
                spr_st(ls, sp19, spr_insw1(n + (l << 5), old, sp19));
                sp19 += 4;
            }
        }
        const uint32_t l2 = spr_ldk(ls, n + 0x10u, 1);              /* 0x6438 */
        if (!l2) return 1;                                          /* 0x6230 */
        n += l2 << 5;
    }
}

/* ---- 0x4030 from its first instruction after the frame saves ----
 * The fixed inputs are loaded by the caller (they do not overlap what is
 * written before the program reads them: cull_4030). */
typedef struct {
    V bmin, bmax;           /* [r3], [r3 + 0x10] */
    V m0, m1, m2, m3;       /* [r4 ...] */
    V cam;                  /* [r5] */
    V d70;                  /* [r6 + 0x70] */
    uint32_t d80w0;         /* word 0 of [r6 + 0x80] */
    uint32_t flag;          /* word 0 of [r6 + 0x30] */
    uint32_t sp, tree;      /* r1 at entry, r7 */
    V r1;
} cull_in;

CULL_I uint32_t cull_4030_body(uint8_t* ls, const cull_in* in, const int slow, const int stats)
{
    const V sign = spr_splat(0x80000000u);
    const V half = spr_k(spr_splat(CULL_HALF));
    const uint32_t sp1 = in->sp - 112u;         /* 0x4030's frame */
    const uint32_t out = sp1 + 32u;             /* the box: min at +0, max at +0x10 */

    /* 0x6650 */
    const V bmin0 = spr_k(in->bmin), bmax0 = spr_k(in->bmax);
    const V sum = o_fa(bmin0, bmax0, slow);                                     /* r38 */
    const V c = o_fm(sum, half, slow);                                          /* r35 */
    const V e = o_fs(bmax0, c, slow);                                           /* r27 */
    const V cw = spr_selw(spr_canon(c), spr_splat(CULL_ONE), cull_lane3());     /* r33 */
    const V m0 = spr_k(in->m0), m1 = spr_k(in->m1), m2 = spr_k(in->m2), m3 = spr_k(in->m3);
    const V a0 = spr_k(spr_andc(in->m0, sign)), a1 = spr_k(spr_andc(in->m1, sign)), a2 = spr_k(spr_andc(in->m2, sign));
    const V t11 = o_fm(m0, spr_k(cull_lane(cw, 0)), slow);                      /* r11 */
    const V t13 = o_fma(m1, spr_k(cull_lane(cw, 1)), t11, slow);                /* r13 */
    const V t10 = o_fm(spr_k(cull_lane(e, 1)), a1, slow);                       /* r10 */
    const V t7 = o_fma(m2, spr_k(cull_lane(cw, 2)), t13, slow);                 /* r7 */
    const V t5 = o_fma(spr_k(cull_lane(e, 0)), a0, t10, slow);                  /* r5 */
    const V t4 = o_fa(t7, m3, slow);                                            /* r4 */
    const V t6 = o_fma(spr_k(cull_lane(e, 2)), a2, t5, slow);                   /* r6 */
    V bmax = spr_canon(o_fa(t4, t6, slow));                                     /* r2 */
    V bmin = spr_canon(o_fs(t4, t6, slow));                                     /* r8 */
    spr_st(ls, out + 0x10u, bmax);
    spr_st(ls, out, bmin);

    /* 0x4070: the near clamp, when the view block asks for it */
    const V d70 = in->d70;
    if (((in->d80w0 >> 16) & 0xFFu) != 0) {
        const V w = spr_k(cull_lane(d70, 3));
        if (spr_w0(o_fcgt(w, spr_k(cull_lane(bmax, 2)), slow)) != 0) return 0;   /* 0x40B0: all of it nearer */
        /* 0x4190: min.z = d70.w where that is greater */
        const V minz = spr_k(cull_lane(bmin, 2));
        const V g = o_fcgt(w, minz, slow);
        bmin = spr_selw(bmin, spr_selw(minz, w, g), cull_lane2());
        spr_st(ls, sp1 + 0x20u, bmin);
    }

    /* 0x40D8: the diagonal against the size threshold */
    const V d = o_fs(spr_k(bmax), spr_k(bmin), slow);                           /* r33 */
    const V dd = o_fm(d, d, slow);                                              /* r30 */
    const V len2 = spr_k(cull_lane(o_fa(o_fa(dd, spr_k(cull_rot4(dd)), slow), spr_k(cull_rot8(dd)), slow), 0));  /* r11 */
    if (spr_w0(o_fcgt(spr_k(cull_rot4(d70)), len2, slow)) != 0) return 0;      /* d70.y > len2 */
    const V s2 = o_fa(spr_k(bmin), spr_k(bmax), slow);                          /* r8 */
    const V dz = spr_k(cull_rot8(d70));                                         /* r10: (z, w, x, y) */
    if (spr_w0(o_fcgt(dz, spr_k(spr_splat(0u)), slow)) != 0) {                  /* d70.z > 0: the distance threshold */
        const V rel = o_fms(s2, half, spr_k(in->cam), slow);                    /* r45 */
        const V relz = o_fm(spr_k(cull_lane(rel, 2)), spr_k(cull_lane(d70, 0)), slow);     /* r47 */
        const V v = spr_k(spr_selw(rel, relz, cull_lane2()));                   /* r44 */
        const V vv = o_fm(v, v, slow);                                          /* r42 */
        const V dist2 = spr_k(cull_lane(o_fa(o_fa(vv, spr_k(cull_rot4(vv)), slow), spr_k(cull_rot8(vv)), slow), 0));   /* r38 */
        /* lane 0 is dist2 * d70.z. The other lanes (d70.w, .x, .y) are computed by the program too and read by
         * nothing; here they are left out, so the plain form cannot leave its range in them. */
        const V lod = o_fm(dist2, spr_k(cull_lane(dz, 0)), slow);               /* r37, lane 0 */
        if (spr_w0(o_fcgt(lod, len2, slow)) != 0) return 0;
    }

    /* 0x4180 -> 0x6220 (r3 = tree, r4 = the box, r5 = [r6 + 0x30]) */
    spr_st(ls, sp1 + 0xFFFFFEE0u, spr_ai(in->r1, -112));
    if (in->flag == 0) return 1;                                                /* 0x6230 */
    const uint32_t n0 = in->tree;
    V p[4];
    const uint32_t n1 = n0 + (spr_ldk(ls, n0 + 0x10u, 1) << 5);
    p[0] = spr_ld(ls, n0);
    p[1] = spr_ld(ls, n1);
    const uint32_t n2 = n1 + (spr_ldk(ls, n1 + 0x10u, 1) << 5);
    p[2] = spr_ld(ls, n2);
    const uint32_t n3 = n2 + (spr_ldk(ls, n2 + 0x10u, 1) << 5);
    p[3] = spr_ld(ls, n3);
    const uint32_t n4 = n3 + (spr_ldk(ls, n3 + 0x10u, 1) << 5);
    uint32_t any;
    if (!slow && CULL_UNLIKELY(cull_maxmag(spr_max(spr_max(spr_abs(p[0]), spr_abs(p[1])), spr_max(spr_abs(p[2]), spr_abs(p[3])))) >= CULL_LIM_PLANE)) {
        extern uint32_t inf2_cull_first4_slow(const V p[4], V bmin, V bmax);
        if (stats) ST(first4_slow);
        any = inf2_cull_first4_slow(p, bmin, bmax);
    } else
        any = cull_first4(p, bmin, bmax, slow);
    if (any) return 0;                                                          /* 0x6404 */
    return cull_walk(ls, n4, bmin, bmax, sp1 - 288u + 32u, slow, stats);
}
__attribute__((noinline, cold)) uint32_t inf2_cull_first4_slow(const V p[4], V bmin, V bmax) { return cull_first4(p, bmin, bmax, 1); }

static __attribute__((noinline, cold)) uint32_t cull_4030_slow(uint8_t* ls, const cull_in* in, int stats) { return cull_4030_body(ls, in, 1, stats); }

/* The plain operations are the SPU's when no value reaches FLT_MAX (2^128) and no operand has exponent 255.
 * With
 *     |box| < 2^24, |M0..M2| < 2^8, |M3| < 2^24, |cam| < 2^24,
 *     |d70.x|, |d70.z| < 2^16, |d70.w| < 2^36, d70.y's exponent < 255
 * (every lane), and truncation, which never grows a magnitude:
 *     sum < 2^25, c < 2^24, e < 2^25
 *     M * c terms < 2^32 each, three of them and M3: t4 < 2^35; |M| * e terms < 2^33, three: t6 < 2^35
 *     bmin, bmax < 2^36 (and with d70.w in min.z still < 2^36)
 *     d < 2^37, dd < 2^74, len2 < 2^76
 *     s2 < 2^37, rel < 2^36 + 2^24 < 2^37, relz < 2^53, vv < 2^106, dist2 < 2^108, dist2 * d70.z < 2^124
 *     plane * box < 2^96 for |plane| < 2^60 (checked where the plane is loaded), (x + y) + z < 2^98, - w < 2^99
 * All below 2^127. The compares' operands are those results, d70.y, d70.w and plane.w. */
CULL_I int cull_4030_fast_ok(const cull_in* in)
{
    const V box = spr_max(vshlq_n_u32(in->bmin, 1), vshlq_n_u32(in->bmax, 1));
    const V big = spr_max(spr_max(box, vshlq_n_u32(in->m3, 1)), vshlq_n_u32(in->cam, 1));
    const V rot = spr_max(spr_max(vshlq_n_u32(in->m0, 1), vshlq_n_u32(in->m1, 1)), vshlq_n_u32(in->m2, 1));
    const V dlim = spr_c(CULL_LIM(16), 0xFF000000u, CULL_LIM(16), CULL_LIM(36));
    const V bad = spr_or(spr_or(vcgeq_u32(big, spr_splat(CULL_LIM(24))), vcgeq_u32(rot, spr_splat(CULL_LIM(8)))),
                         vcgeq_u32(vshlq_n_u32(in->d70, 1), dlim));
    return vmaxvq_u32(bad) == 0;
}

/* One quad of local store that the program reads at [x] must not be one that 0x4030 writes before it reads it:
 * its frame saves, the box and the saved link, [sp - 0x70, sp + 0x20). */
CULL_I int cull_clear(uint32_t x, uint32_t quads, uint32_t sp)
{
    const uint32_t q = x & 0x3FFF0u;
    return q + 16u * quads <= sp - 0x70u || (q >= sp + 0x20u && q + 16u * quads <= 0x40000u);
}

static const uint8_t s_k60[32] = { 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13,
                                   0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17 };

/* 1 and *ret (the address returned to, as the region returns it): done. 0: nothing was touched, run the region. */
CULL_I int cull_4030(spu_context* ctx, uint8_t* ls, uint32_t* ret, const int stats)
{
    cull_in in;
    const uint32_t sp = ctx->gpr[1]._u32[0];
    const uint32_t box = ctx->gpr[3]._u32[0], mat = ctx->gpr[4]._u32[0], cam = ctx->gpr[5]._u32[0];
    const uint32_t blk = ctx->gpr[6]._u32[0];
    /* the frame where the program's code expects it, the inputs clear of it, and the two shuffle patterns of
     * 0x40D8 (rotate by one and by two words) still what they are in the image */
    if (CULL_UNLIKELY((sp & 0xFu) || sp < 0x1000u || sp > 0x3FFE0u ||
                      !cull_clear(box, 2, sp) || !cull_clear(mat, 4, sp) || !cull_clear(cam, 1, sp) ||
                      !cull_clear(blk + 0x30u, 1, sp) || !cull_clear(blk + 0x70u, 2, sp) || !cull_clear(0x6B60u, 2, sp) ||
                      ((box | mat | cam | blk) & 0xFFFC0000u) ||
                      memcmp(ls + 0x6B60, s_k60, 32)))
        return 0;
    in.sp = sp;
    in.tree = ctx->gpr[7]._u32[0];
    in.r1 = spr_v(ctx->gpr[1]);
    in.bmin = spr_ld(ls, box);
    in.bmax = spr_ld(ls, box + 0x10u);
    in.m0 = spr_ld(ls, mat);
    in.m1 = spr_ld(ls, mat + 0x10u);
    in.m2 = spr_ld(ls, mat + 0x20u);
    in.m3 = spr_ld(ls, mat + 0x30u);
    in.cam = spr_ld(ls, cam);
    in.d70 = spr_ld(ls, blk + 0x70u);
    in.d80w0 = spr_ldk(ls, blk + 0x80u, 0);
    in.flag = spr_ldk(ls, blk + 0x30u, 0);

    /* 0x4030: the frame */
    spr_st(ls, sp + 0xFFFFFFF0u, spr_v(ctx->gpr[80]));
    spr_st(ls, sp + 0xFFFFFFE0u, spr_v(ctx->gpr[81]));
    spr_st(ls, sp + 0xFFFFFFD0u, spr_v(ctx->gpr[82]));
    spr_st(ls, sp + 0x10u, spr_v(ctx->gpr[0]));
    spr_st(ls, sp + 0xFFFFFF90u, in.r1);

    uint32_t r3;
    if (CULL_LIKELY(cull_4030_fast_ok(&in))) r3 = cull_4030_body(ls, &in, 0, stats);
    else { if (stats) ST(slow4030); r3 = cull_4030_slow(ls, &in, stats); }

    /* 0x40B4: r0 and r80-r82 from the frame, as the program takes them */
    const V r0 = spr_ld(ls, sp + 0x10u);
    ctx->gpr[80] = spr_u(spr_ld(ls, sp + 0xFFFFFFF0u));
    ctx->gpr[81] = spr_u(spr_ld(ls, sp + 0xFFFFFFE0u));
    ctx->gpr[82] = spr_u(spr_ld(ls, sp + 0xFFFFFFD0u));
    ctx->gpr[0] = spr_u(r0);
    ctx->gpr[3] = spr_u(spr_splat(r3));
    ctx->pc = spr_w0(r0);
    *ret = (uint32_t)ctx->pc;
    if (stats) { if (r3) ST(vis); else ST(culled); }
    return 1;
}

/* ---- 0x66F8 ---- */
CULL_I uint32_t cull_shl(uint32_t a, uint32_t n) { n &= 0x3Fu; return n > 31u ? 0u : a << n; }
CULL_I int cull_66f8(spu_context* ctx, uint8_t* ls, uint32_t* ret)
{
    const uint32_t sp = ctx->gpr[1]._u32[0];
    /* the program builds its vectors with cwd on the stack pointer: words 0..3 only when it is a multiple of 16 */
    if (CULL_UNLIKELY(sp & 0xCu)) return 0;
    const uint32_t out = ctx->gpr[3]._u32[0], rec = ctx->gpr[4]._u32[0];
#define CULL_B(k) ((uint32_t)ls[(rec + (k)) & 0x3FFFFu])
#define CULL_S(k) ((uint32_t)(int32_t)(int8_t)ls[(rec + (k)) & 0x3FFFFu])
    const uint32_t sc = CULL_B(0), se = CULL_B(4);
    const uint32_t cz = cull_shl(CULL_S(3), sc), ez = cull_shl(CULL_B(7), se);
    const V ci = spr_c(cull_shl(CULL_S(1), sc), cull_shl(CULL_S(2), sc), cz, cz);
    const V ei = spr_c(cull_shl(CULL_B(5), se), cull_shl(CULL_B(6), se), ez, ez);
#undef CULL_B
#undef CULL_S
    const V c = spr_k(spr_csflt(ci, 155)), e = spr_k(spr_csflt(ei, 155));
    const V hi = spr_canon(spr_r_fa(c, e));
    const V lo = spr_canon(spr_r_fs(c, e));
    spr_st(ls, out + 0x10u, hi);
    spr_st(ls, out, lo);
    ctx->pc = ctx->gpr[0]._u32[0];
    *ret = (uint32_t)ctx->pc;
    return 1;
}

/* ---- check: the native code and the region on the same input ---- */
#define CULL_WLO 0x1C0u         /* below r1: 0x6220's frame ends at r1 - 400, its back chain */
#define CULL_WHI 0x20u          /* above: the saved link at r1 + 0x10 */
static __attribute__((cold, noinline)) void cull_fail(const char* fn, const char* what, spu_context* ctx, const u128* gpr_in, uint32_t a, uint32_t b)
{
    ST(mismatch);
    fprintf(stderr, "[cull hle] MISMATCH in %s: %s (native 0x%08X, region 0x%08X) img=%d r1=0x%X r3=0x%X r4=0x%X r5=0x%X r6=0x%X r7=0x%X\n",
            fn, what, a, b, ctx->image_id, gpr_in[1]._u32[0], gpr_in[3]._u32[0], gpr_in[4]._u32[0], gpr_in[5]._u32[0],
            gpr_in[6]._u32[0], gpr_in[7]._u32[0]);
    cull_stats_print("mismatch");
    const char* dump = getenv("PS3_SPU_HLE_CULL_DUMP");
    if (dump && *dump) {
        FILE* f = fopen(dump, "wb");
        if (f) { fwrite(gpr_in, sizeof(u128), 128, f); fwrite(ctx->ls, 1, 0x40000, f); fclose(f); }
    }
    abort();
}
static const int s_cmp_regs[] = { 0, 1, 3, 80, 81, 82 };

static __attribute__((noinline)) uint32_t cull_check(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted, const int is4030)
{
    static _Thread_local uint8_t* t_full[2];
    const char* fn = is4030 ? "0x4030" : "0x66F8";
    if ((sprn_fpcr() & 0x1C00000u) != 0x1C00000u)       /* RMode toward zero, FZ */
        cull_fail(fn, "FPCR is not round toward zero with flush to zero", ctx, ctx->gpr, (uint32_t)sprn_fpcr(), 0x1C00000u);
    const uint32_t sp = ctx->gpr[1]._u32[0], out = ctx->gpr[3]._u32[0];
    uint32_t wlo, wn;
    if (is4030) { wlo = sp - CULL_WLO; wn = CULL_WLO + CULL_WHI; }
    else { wlo = out & 0x3FFF0u; wn = 0x20u; }
    const uint64_t k = __atomic_fetch_add(&s_st.checked, 1, __ATOMIC_RELAXED);
    const int full = s_full_every && k % s_full_every == 0;
    if (!full && (wlo > 0x40000u || wlo + wn > 0x40000u || (is4030 && sp < CULL_WLO))) {
        ST(skipped);
        return lifted(ctx, ls, csr);
    }
    if (full && !t_full[0]) { t_full[0] = malloc(0x40000); t_full[1] = malloc(0x40000); }
    uint8_t w0[CULL_WLO + CULL_WHI], w1[CULL_WLO + CULL_WHI];
    u128 gpr_in[128], gn[6];
    memcpy(gpr_in, ctx->gpr, sizeof gpr_in);
    const uint32_t pc_in = (uint32_t)ctx->pc;
    if (full) memcpy(t_full[0], ls, 0x40000); else memcpy(w0, ls + wlo, wn);

    uint32_t ret_n = 0;
    const int done = is4030 ? cull_4030(ctx, ls, &ret_n, 1) : cull_66f8(ctx, ls, &ret_n);
    if (is4030) { ST(calls4030); if (done) ST(native4030); else ST(bail4030); }
    else { ST(calls66f8); if (done) ST(native66f8); else ST(bail66f8); }
    /* a refusal must have touched nothing */
    if (!done) {
        if (memcmp(gpr_in, ctx->gpr, sizeof gpr_in) || (full ? memcmp(t_full[0], ls, 0x40000) : memcmp(w0, ls + wlo, wn)))
            cull_fail(fn, "the native code refused after writing", ctx, gpr_in, 0, 0);
        return lifted(ctx, ls, csr);
    }
    for (int i = 0; i < 6; i++) gn[i] = ctx->gpr[s_cmp_regs[i]];
    const uint32_t pc_n = (uint32_t)ctx->pc;
    /* the native result aside, the input back */
    if (full) { memcpy(t_full[1], ls, 0x40000); memcpy(ls, t_full[0], 0x40000); }
    else { memcpy(w1, ls + wlo, wn); memcpy(ls + wlo, w0, wn); }
    memcpy(ctx->gpr, gpr_in, sizeof gpr_in);
    ctx->pc = pc_in;

    const uint32_t ret_l = lifted(ctx, ls, csr);
    if (ret_l != ret_n) cull_fail(fn, "return address", ctx, gpr_in, ret_n, ret_l);
    if ((uint32_t)ctx->pc != pc_n) cull_fail(fn, "pc", ctx, gpr_in, pc_n, (uint32_t)ctx->pc);
    for (int i = 0; i < 6; i++)
        if (memcmp(&gn[i], &ctx->gpr[s_cmp_regs[i]], 16)) {
            static const char* const names[] = { "r0", "r1", "r3", "r80", "r81", "r82" };
            cull_fail(fn, names[i], ctx, gpr_in, gn[i]._u32[0], ctx->gpr[s_cmp_regs[i]]._u32[0]);
        }
    if (full) {
        ST(checked_full);
        if (memcmp(t_full[1], ls, 0x40000)) {
            uint32_t a = 0;
            while (t_full[1][a] == ls[a]) a++;
            memcpy(ls, t_full[0], 0x40000);     /* the dump is the input */
            cull_fail(fn, "local store, first byte that differs at", ctx, gpr_in, a, a);
        }
    } else if (memcmp(w1, ls + wlo, wn)) {
        uint32_t a = 0;
        while (w1[a] == ls[wlo + a]) a++;
        cull_fail(fn, "stack window, first byte that differs at", ctx, gpr_in, wlo + a, wlo + a);
    }
    if ((k & 0xFFFFFu) == 0xFFFFFu) cull_stats_print("check");
    return ret_l;
}

uint32_t inf2_spu_hle_cull_4030(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    const int mode = cull_mode();
    uint32_t ret;
    if (CULL_LIKELY(mode == CULL_ON)) {
        if (CULL_LIKELY(cull_4030(ctx, ls, &ret, 0))) return ret;
        return lifted(ctx, ls, csr);
    }
    if (mode == CULL_OFF) return lifted(ctx, ls, csr);
    if (mode == CULL_CHECK) return cull_check(ctx, ls, csr, lifted, 1);
    const uint64_t k = __atomic_fetch_add(&s_st.calls4030, 1, __ATOMIC_RELAXED);
    if ((k & 0xFFFFFu) == 0xFFFFFu) cull_stats_print("stats");
    if (cull_4030(ctx, ls, &ret, 1)) { ST(native4030); return ret; }
    ST(bail4030);
    return lifted(ctx, ls, csr);
}

uint32_t inf2_spu_hle_cull_66f8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    const int mode = cull_mode();
    uint32_t ret;
    if (CULL_LIKELY(mode == CULL_ON)) {
        if (CULL_LIKELY(cull_66f8(ctx, ls, &ret))) return ret;
        return lifted(ctx, ls, csr);
    }
    if (mode == CULL_OFF) return lifted(ctx, ls, csr);
    if (mode == CULL_CHECK) return cull_check(ctx, ls, csr, lifted, 0);
    ST(calls66f8);
    if (cull_66f8(ctx, ls, &ret)) { ST(native66f8); return ret; }
    ST(bail66f8);
    return lifted(ctx, ls, csr);
}

#else  /* no regions on this host: the wrappers are never emitted into a build that runs them */

uint32_t inf2_spu_hle_cull_4030(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted) { return lifted(ctx, ls, csr); }
uint32_t inf2_spu_hle_cull_66f8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted) { return lifted(ctx, ls, csr); }
void inf2_spu_hle_cull_set_mode(int m) { (void)m; }

#endif
