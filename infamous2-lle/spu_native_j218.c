/* spu_native_j218.c -- host code for the pose blend of the animation job (jobmod_ab654d30fd90_efe70, function 0x16320).
 *
 * The animation job blends two poses per bone: B and C (48 bytes a bone: quaternion, translation, scale) with
 * per-bone weight bytes MB / MC (0 = "no weight": the bone is the other pose's raw bits; a null weight pointer = 255
 * for every bone) at the blend factor T. Out: the blended bones at A and the blended weight bytes at MA. A may be B.
 * The quaternions take a slerp (acos and sin as polynomials, the SPU's frest / frsqest / fi), with a plain lerp where
 * the two are nearly equal (|dot| > 0.999); translation and scale a lerp. Its only caller is 0x14760 (in 0x145C8),
 * which reads none of r2..r79 after it returns.
 *
 * Why: the profile of 2026-12-27 (inf2_work/native_crit/NOTES.md) puts the animation job's completions first among
 * what the PPU main thread waits for, and this one region at 30% of that job's SPU time. As region code the loop is
 * 448 SPU instructions per group of 4 bones, 143 of them shuffles, plus 108 registers in and out of the context and 30
 * red-zone stores per call; and a group with a zero weight pair or nearly equal poses sends its whole region
 * stretch to the per-lane exact forms. Here: 4x4 transposes in and out, one range verdict per group, and the two
 * cases above computed on values whose results the outputs never use (see j218_math), so they stay on the fast path.
 *
 * Every float operation is the region's own (spu_region.h: host NEON under round toward zero with flush to zero,
 * the same operation order as the SPU code) with the same rules: a result at FLT_MAX or beyond, or from an operand
 * with exponent 255, sends the group to the per-operation exact forms (spr_r_*); a zero result is +0 wherever its
 * bits are seen (stores, the estimate helpers, the conversions). So every output bit is the region's.
 * The formula is new-marais-recomp-android's natives/spu/job218_native.c (MIT; see CREDITS.md), here in the
 * regions' primitives, which makes it the regions' arithmetic on AArch64. Translation and scale per bone as they lie
 * (no transposes): SamiEnazi/infamous2-port's natives/spu/native_218.c (MIT).
 *
 * Declined (the region runs, nothing written): an address or count out of range, unaligned pointers, outputs that
 * overlap inputs (except A == B and MA == MB exactly), the red zone over any of them.
 *
 * PS3RECOMP_NATIVE_J218: 0 off (the default), 1 on, 2 check: the native into the local store, then the region on the
 * input again, and the two compared (outputs and red zone, the whole local store every PS3RECOMP_NATIVE_J218_FULL-th
 * call, default 64; r0, r1, r80..r127; the return): a difference prints the call and aborts. 3: on, with counters.
 * On (1) follows an in-run A/B (PS3RECOMP_AB_PERIOD, with PS3RECOMP_AB_SCOPE=new for this switch alone): the region
 * in the off half. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "spu_region.h"
#include "rsx_ab.h"         /* toolkit libs/video: PS3RECOMP_AB_PERIOD with PS3RECOMP_AB_SCOPE=new */

typedef uint32_t (*inf2_region_fn)(spu_context* ctx, uint8_t* ls, uint32_t csr);
uint32_t inf2_spu_native_j218_16320(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted);
void inf2_spu_native_j218_set_mode(int m);
void inf2_spu_native_j218_stats(uint64_t out[8]);

#if SPU_REGIONS_OK && defined(__aarch64__)

static inline __attribute__((unused)) void j218_unused(void) { (void)spu_regions_const_changed; }

#define J_LIKELY(x)   __builtin_expect(!!(x), 1)
#define J_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define J_I static inline __attribute__((always_inline))

#define J_LS     0x40000u
#define J_MAXN   4096u             /* bones: 1024 groups of 4 */
#define J_ZONE   0x1E0u            /* the prologue's red zone: r80..r109 at sp-0x10 .. sp-0x1E0 */

/* ---- mode and counters ---- */
enum { J_OFF = 0, J_ON = 1, J_CHECK = 2, J_STATS = 3 };
#define INF2_J218_DEFAULT J_OFF   /* off everywhere until proven on today's tree */
static int s_mode = -1;
static uint32_t s_full_every = 64;
static struct {
    uint64_t calls, native, declined, groups, exact_groups, checked, checked_full, mismatch;
} s_st;
#define ST(f) (void)__atomic_fetch_add(&s_st.f, 1, __ATOMIC_RELAXED)
#define STN(f, n) (void)__atomic_fetch_add(&s_st.f, (n), __ATOMIC_RELAXED)

static void j218_stats_print(const char* why)
{
    fprintf(stderr, "[j218 blend] %s: calls=%llu native=%llu declined=%llu groups=%llu exact_groups=%llu | checked=%llu (full LS %llu) MISMATCH=%llu\n",
            why, (unsigned long long)s_st.calls, (unsigned long long)s_st.native, (unsigned long long)s_st.declined,
            (unsigned long long)s_st.groups, (unsigned long long)s_st.exact_groups, (unsigned long long)s_st.checked,
            (unsigned long long)s_st.checked_full, (unsigned long long)s_st.mismatch);
}
static void j218_stats_atexit(void) { j218_stats_print("exit"); }
/* the counters about every 10 s (looked at every 4096 calls) */
static void j218_stats_tick(uint64_t k, const char* why)
{
    static uint64_t s_next;
    if ((k & 4095u) != 4095u) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t now = (uint64_t)ts.tv_sec;
    const uint64_t next = __atomic_load_n(&s_next, __ATOMIC_RELAXED);
    if (now >= next && __atomic_compare_exchange_n(&s_next, (uint64_t[]){ next }, now + 10u, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        j218_stats_print(why);
}

static __attribute__((cold, noinline)) int j218_mode_init(void)
{
    const char* e = getenv("PS3RECOMP_NATIVE_J218");
    int m = INF2_J218_DEFAULT;
    if (e && *e) {
        if (!strcmp(e, "0") || !strcmp(e, "off")) m = J_OFF;
        else if (!strcmp(e, "1") || !strcmp(e, "on")) m = J_ON;
        else if (!strcmp(e, "2") || !strcmp(e, "check")) m = J_CHECK;
        else if (!strcmp(e, "3") || !strcmp(e, "stats")) m = J_STATS;
    }
    const char* f = getenv("PS3RECOMP_NATIVE_J218_FULL");
    if (f && *f) { const long v = strtol(f, NULL, 0); s_full_every = v > 0 ? (uint32_t)v : 0; }
    int was = -1;
    if (__atomic_compare_exchange_n(&s_mode, &was, m, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        static const char* const names[] = { "off (region)", "on", "check (native and region, abort on a difference)", "on, with counters" };
        fprintf(stderr, "[j218 blend] jobmod_ab654d30fd90 0x16320: %s\n", names[m]);
        if (m >= J_CHECK) atexit(j218_stats_atexit);
    }
    return s_mode;
}
void inf2_spu_native_j218_set_mode(int m) { if (s_mode < 0) (void)j218_mode_init(); __atomic_store_n(&s_mode, m, __ATOMIC_SEQ_CST); }
void inf2_spu_native_j218_stats(uint64_t out[8]) { memcpy(out, &s_st, sizeof s_st); }
J_I int j218_mode(void) { const int m = s_mode; return J_LIKELY(m >= 0) ? m : j218_mode_init(); }

/* ---- constants (single precision bits) ---- */
#define F_ONE  0x3F800000u
#define F_NEG1 0xBF800000u
#define F_HALF 0x3F000000u
#define K255   0x3F808081u     /* 256/255 */
#define A0     0x3FC90FDAu     /* acos(x) ~ sqrt(1 - x) * (A0 - x (A1 - x (A2 - x A3))) */
#define A1     0x3E5BBFCAu
#define A2     0x3DB63A9Eu
#define A3     0x3D4D8392u
#define S1     0xBE2AAAABu     /* sin(x) ~ x (1 + x^2 (S1 + x^2 (S2 + x^2 (S3 + x^2 S4)))) */
#define S2     0x3C088887u
#define S3     0xB9500C03u
#define S4     0x3638B94Fu
#define LIN    0x3F7FBE77u     /* 0.999: above it a lerp */
#define Q0     0x3F7F0000u     /* 255/256 */
#define Q1     0x3B000000u     /* 1/512 */

/* ---- the float operations: spec = the fast form with its range folded into an accumulator, else the per-op exact
 * form. Four accumulators, taken in turn (__COUNTER__), so the verdict is no chain of dependent max operations. ---- */
J_I V jk(uint32_t w) { return spr_k(spr_splat(w)); }
J_I V jacc(V r, V* acc) { *acc = spr_max(*acc, spr_mag(r)); return r; }
J_I V j_fm(const int spec, V* acc, V a, V b) { a = spr_k(a); b = spr_k(b); return spec ? jacc(spr_fm(a, b), acc) : spr_r_fm(a, b); }
J_I V j_fs(const int spec, V* acc, V a, V b) { a = spr_k(a); b = spr_k(b); return spec ? jacc(spr_fs(a, b), acc) : spr_r_fs(a, b); }
J_I V j_fma(const int spec, V* acc, V a, V b, V c) { a = spr_k(a); b = spr_k(b); c = spr_k(c); return spec ? jacc(spr_fma(a, b, c), acc) : spr_r_fma(a, b, c); }
J_I V j_fnms(const int spec, V* acc, V a, V b, V c) { a = spr_k(a); b = spr_k(b); c = spr_k(c); return spec ? jacc(spr_fnms(a, b, c), acc) : spr_r_fnms(a, b, c); }
/* a compare: in the fast form its operands are results already in an accumulator (or constants), so a good verdict covers it */
J_I V j_fcgt(const int spec, V a, V b) { a = spr_k(a); b = spr_k(b); return spec ? spr_fcgt(a, b) : spr_r_fcgt(a, b); }
#define AC (&acc[__COUNTER__ & 3])
#define FM(a, b)       j_fm(spec, AC, (a), (b))
#define FS(a, b)       j_fs(spec, AC, (a), (b))
#define FMA(a, b, c)   j_fma(spec, AC, (a), (b), (c))
#define FNMS(a, b, c)  j_fnms(spec, AC, (a), (b), (c))
#define FCGT(a, b)     j_fcgt(spec, (a), (b))
J_I V j_sin(const int spec, V acc[4], V x)    /* acc: the 4 accumulators */
{
    const V x2 = FM(x, x);
    return FM(FMA(FMA(FMA(FMA(jk(S4), x2, jk(S3)), x2, jk(S2)), x2, jk(S1)), x2, jk(F_ONE)), x);
}

/* One group of 4 bones. B, C: the quaternions as 4 component vectors (lane j = bone j); Bt, Ct: translation and
 * scale quads of bone j at [2j], [2j + 1], as they lie.
 * Two changes against the SPU program, for lanes whose outputs never read what they change:
 *  - both weights 0 (mx = +0): the SPU's 1/mx leaves the float range, and s = u * rc = (+0) * that = +0; u is +0
 *    there whatever rc is (T * +0), so 1.0 in place of mx gives the same s;
 *  - |d| > 0.999 (lin): kB = 1-s and kC = s take the place of the slerp's, whose e = 1-|d| may be 0 (frsqest(0)
 *    leaves the range); those lanes feed 0.5 to the slerp instead.
 * Every other value of a lane is computed from its own inputs, so each output is the SPU program's bits.
 * Returns 1 when every result was in range (spec), else 0 and nothing usable (the caller runs spec = 0). */
J_I int j218_math(const int spec, const V* Bv, const V* Cv, const V* Bt, const V* Ct, V vmB, V vmC, V T, V O[4], V Ot[8], V* qbo)
{
    V acc[4] = { spr_splat(0), spr_splat(0), spr_splat(0), spr_splat(0) };
    const V one = jk(F_ONE), zero = jk(0);
    const V wB = FM(spr_cuflt(vmB, 147), jk(K255));
    const V wC = FM(spr_cuflt(vmC, 147), jk(K255));
    const V d = FMA(Bv[3], Cv[3], FMA(Bv[2], Cv[2], FMA(Bv[1], Cv[1], FM(Bv[0], Cv[0]))));
    const V gt = FCGT(wC, wB);
    const V mx = spr_canon(spr_selb(wB, wC, gt));
    const V mx1 = spr_selb(mx, one, spr_ceqi(mx, 0));
    const V r = spr_fi(mx1, spr_frest(mx1));
    const V rc = FMA(FNMS(mx1, r, one), r, r);
    const V u = spr_selb(FM(T, wC), FS(FMA(T, wB, wC), wB), gt);
    const V s = FM(u, rc);
    const V oms = FS(one, s);
    const V sg = spr_selb(one, jk(F_NEG1), FCGT(zero, d));
    const V ad = FM(d, sg);
    const V lin = FCGT(ad, jk(LIN));
    const V adt = spr_selb(ad, jk(F_HALF), lin);
    const V p = FNMS(adt, FNMS(adt, FNMS(adt, FM(adt, jk(A3)), jk(A2)), jk(A1)), jk(A0));
    const V e = spr_canon(FS(one, adt));
    const V y = spr_fi(e, spr_frsqest(e));
    const V th = FM(p, FNMS(y, adt, y));
    const V sth = spr_canon(j_sin(spec, acc, th));
    const V sa = j_sin(spec, acc, FM(oms, th));
    const V sb = j_sin(spec, acc, FM(s, th));
    const V ri = spr_fi(sth, spr_frest(sth));
    const V kB = spr_selb(FM(sa, ri), oms, lin);
    const V kC = spr_selb(FM(sb, ri), s, lin);
    O[0] = spr_canon(FMA(FM(Cv[0], sg), kC, FM(Bv[0], kB)));
    O[1] = spr_canon(FMA(FM(Cv[1], sg), kC, FM(Bv[1], kB)));
    O[2] = spr_canon(FMA(FM(Cv[2], sg), kC, FM(Bv[2], kB)));
    O[3] = spr_canon(FMA(FM(Cv[3], sg), kC, FM(Bv[3], kB)));
    /* translation and scale as they lie (bone j's quads, its own s in every lane: the SPU's lanes are one component
     * of 4 bones, so every word sees the same operations either way; idea from SamiEnazi/infamous2-port's
     * native_218.c, MIT) */
    { const V s0 = vdupq_laneq_u32(s, 0), s1 = vdupq_laneq_u32(s, 1), s2 = vdupq_laneq_u32(s, 2), s3 = vdupq_laneq_u32(s, 3);
      Ot[0] = spr_canon(FNMS(Bt[0], s0, FMA(Ct[0], s0, Bt[0])));
      Ot[1] = spr_canon(FNMS(Bt[1], s0, FMA(Ct[1], s0, Bt[1])));
      Ot[2] = spr_canon(FNMS(Bt[2], s1, FMA(Ct[2], s1, Bt[2])));
      Ot[3] = spr_canon(FNMS(Bt[3], s1, FMA(Ct[3], s1, Bt[3])));
      Ot[4] = spr_canon(FNMS(Bt[4], s2, FMA(Ct[4], s2, Bt[4])));
      Ot[5] = spr_canon(FNMS(Bt[5], s2, FMA(Ct[5], s2, Bt[5])));
      Ot[6] = spr_canon(FNMS(Bt[6], s3, FMA(Ct[6], s3, Bt[6])));
      Ot[7] = spr_canon(FNMS(Bt[7], s3, FMA(Ct[7], s3, Bt[7]))); }
    const V wo = FNMS(wB, s, FMA(wC, s, wB));
    *qbo = spr_cflts(spr_canon(FMA(wo, jk(Q0), jk(Q1))), 165);
    return spec ? !spr_bad(spr_max(spr_max(acc[0], acc[1]), spr_max(acc[2], acc[3]))) : 1;
}
/* the per-operation exact forms, out of line: rare (a value at the float range's end), and the fast path's registers
 * are its own */
static __attribute__((noinline, cold)) void j218_math_exact(const V* Bv, const V* Cv, const V* Bt, const V* Ct, V vmB, V vmC, V T, V O[4], V Ot[8], V* qbo)
{
    (void)j218_math(0, Bv, Cv, Bt, Ct, vmB, vmC, T, O, Ot, qbo);
}
#undef AC
#undef FM
#undef FS
#undef FMA
#undef FNMS
#undef FCGT

/* ---- local store: 4 bones' quads <-> component vectors ---- */
J_I void j_tr(V* a, V* b, V* c, V* d)
{
    const uint32x4_t t0 = vtrn1q_u32(*a, *b), t1 = vtrn2q_u32(*a, *b), t2 = vtrn1q_u32(*c, *d), t3 = vtrn2q_u32(*c, *d);
    *a = vreinterpretq_u32_u64(vtrn1q_u64(vreinterpretq_u64_u32(t0), vreinterpretq_u64_u32(t2)));
    *b = vreinterpretq_u32_u64(vtrn1q_u64(vreinterpretq_u64_u32(t1), vreinterpretq_u64_u32(t3)));
    *c = vreinterpretq_u32_u64(vtrn2q_u64(vreinterpretq_u64_u32(t0), vreinterpretq_u64_u32(t2)));
    *d = vreinterpretq_u32_u64(vtrn2q_u64(vreinterpretq_u64_u32(t1), vreinterpretq_u64_u32(t3)));
}
/* bones at P (16-aligned, in range): v[k] lane j = word k of bone j's quaternion; t[2j], t[2j + 1] = bone j's
 * translation and scale quads as they are */
J_I void j_load(const uint8_t* ls, uint32_t P, V v[4], V t[8])
{
    V r0 = spr_ld(ls, P), r1 = spr_ld(ls, P + 48u), r2 = spr_ld(ls, P + 96u), r3 = spr_ld(ls, P + 144u);
    j_tr(&r0, &r1, &r2, &r3);
    v[0] = r0; v[1] = r1; v[2] = r2; v[3] = r3;
    for (uint32_t j = 0; j < 4; j++) { t[2 * j] = spr_ld(ls, P + 48u * j + 16u); t[2 * j + 1] = spr_ld(ls, P + 48u * j + 32u); }
}
J_I void j_store(uint8_t* ls, uint32_t P, V R[4], const V t[8])
{
    j_tr(&R[0], &R[1], &R[2], &R[3]);
    for (uint32_t j = 0; j < 4; j++) {
        spr_st(ls, P + 48u * j, R[j]);
        spr_st(ls, P + 48u * j + 16u, t[2 * j]);
        spr_st(ls, P + 48u * j + 32u, t[2 * j + 1]);
    }
}
/* 4 weight bytes (4-aligned, in range) as 4 lanes; no pointer: 255 */
J_I V j_weights(const uint8_t* ls, uint32_t M)
{
    if (!M) return spr_splat(255u);
    uint32_t w;
    memcpy(&w, ls + M, 4);
    const uint8x8_t b = vreinterpret_u8_u32(vdup_n_u32(w));
    return vmovl_u16(vget_low_u16(vmovl_u8(b)));
}

/* ---- the checks ---- */
J_I int j_in(uint32_t a, uint32_t n) { return a <= J_LS && n <= J_LS - a; }
J_I int j_apart(uint32_t a, uint32_t an, uint32_t b, uint32_t bn) { return !an || !bn || a + an <= b || b + bn <= a; }

typedef struct { uint32_t A, MA, B, MB, C, MC, n, groups, sp; V T; } j218_args;

/* everything the region's group order could not reproduce here, or an address the region would wrap: refuse */
static int j218_args_ok(const spu_context* ctx, j218_args* g)
{
    g->A = ctx->gpr[3]._u32[0]; g->MA = ctx->gpr[4]._u32[0]; g->B = ctx->gpr[5]._u32[0];
    g->MB = ctx->gpr[6]._u32[0]; g->C = ctx->gpr[7]._u32[0]; g->MC = ctx->gpr[8]._u32[0];
    g->T = spr_splat(ctx->gpr[9]._u32[0]); g->n = ctx->gpr[10]._u32[0]; g->sp = ctx->gpr[1]._u32[0];
    if (g->n > J_MAXN) return 0;
    g->groups = (g->n + 3u) >> 2;
    const uint32_t an = 192u * g->groups, wn = 4u * g->groups, mb = g->MB ? wn : 0, mc = g->MC ? wn : 0;
    if ((g->A | g->B | g->C | g->sp) & 15u) return 0;
    if ((g->MA | g->MB | g->MC) & 3u) return 0;
    if (g->sp < J_ZONE || g->sp > J_LS) return 0;
    if (!j_in(g->A, an) || !j_in(g->B, an) || !j_in(g->C, an) || !j_in(g->MA, wn) || !j_in(g->MB, mb) || !j_in(g->MC, mc)) return 0;
    const uint32_t Z = g->sp - J_ZONE;
    /* written: A, MA, the red zone (first). Read: B, C, MB, MC. */
    if (!(g->A == g->B || j_apart(g->A, an, g->B, an)) || !j_apart(g->A, an, g->C, an) ||
        !j_apart(g->A, an, g->MB, mb) || !j_apart(g->A, an, g->MC, mc) || !j_apart(g->A, an, g->MA, wn))
        return 0;
    if (!(g->MA == g->MB || j_apart(g->MA, wn, g->MB, mb)) || !j_apart(g->MA, wn, g->MC, mc) ||
        !j_apart(g->MA, wn, g->B, an) || !j_apart(g->MA, wn, g->C, an))
        return 0;
    if (!j_apart(Z, J_ZONE, g->A, an) || !j_apart(Z, J_ZONE, g->MA, wn) || !j_apart(Z, J_ZONE, g->B, an) ||
        !j_apart(Z, J_ZONE, g->C, an) || !j_apart(Z, J_ZONE, g->MB, mb) || !j_apart(Z, J_ZONE, g->MC, mc))
        return 0;
    return 1;
}

static void j218_group(uint8_t* ls, const j218_args* g, uint32_t k, int counters)
{
    V Bv[4], Cv[4], Bt[8], Ct[8], O[4], Ot[8], qb;
    j_load(ls, g->B + 192u * k, Bv, Bt);
    j_load(ls, g->C + 192u * k, Cv, Ct);
    const V mB = j_weights(ls, g->MB ? g->MB + 4u * k : 0), mC = j_weights(ls, g->MC ? g->MC + 4u * k : 0);
    if (J_UNLIKELY(!j218_math(1, Bv, Cv, Bt, Ct, mB, mC, g->T, O, Ot, &qb))) {
        if (counters) ST(exact_groups);
        j218_math_exact(Bv, Cv, Bt, Ct, mB, mC, g->T, O, Ot, &qb);
    }
    /* a weight 0: that bone is the other pose's raw bits (C's 0 first, then B's 0 wins) */
    const V b0 = spr_ceqi(mB, 0), c0 = spr_ceqi(mC, 0);
    for (int i = 0; i < 4; i++) O[i] = spr_selb(spr_selb(O[i], Bv[i], c0), Cv[i], b0);
    { const V cj[4] = { vdupq_laneq_u32(c0, 0), vdupq_laneq_u32(c0, 1), vdupq_laneq_u32(c0, 2), vdupq_laneq_u32(c0, 3) };
      const V bj[4] = { vdupq_laneq_u32(b0, 0), vdupq_laneq_u32(b0, 1), vdupq_laneq_u32(b0, 2), vdupq_laneq_u32(b0, 3) };
      for (int i = 0; i < 8; i++) Ot[i] = spr_selb(spr_selb(Ot[i], Bt[i], cj[i >> 1]), Ct[i], bj[i >> 1]); }
    j_store(ls, g->A + 192u * k, O, Ot);
    /* the weights out: clamped to 0..255 as signed words, one byte each */
    const int32x4_t q = vminq_s32(vmaxq_s32(vreinterpretq_s32_u32(qb), vdupq_n_s32(0)), vdupq_n_s32(255));
    const uint8x8_t b = vmovn_u16(vcombine_u16(vmovn_u32(vreinterpretq_u32_s32(q)), vdup_n_u16(0)));
    const uint32_t w = vget_lane_u32(vreinterpret_u32_u8(b), 0);
    memcpy(ls + g->MA + 4u * k, &w, 4);
}

/* the whole function, `bi $r0` included, or 0 having touched nothing */
static int j218_blend(spu_context* ctx, uint8_t* ls, uint32_t* ret, int counters)
{
    j218_args g;
    if (!j218_args_ok(ctx, &g)) return 0;
    for (uint32_t k = 0; k < 30; k++) spr_st(ls, g.sp - 0x10u * (k + 1u), spr_v(ctx->gpr[80 + k]));
    if (counters) STN(groups, g.groups);
    for (uint32_t k = 0; k < g.groups; k++) j218_group(ls, &g, k, counters);
    ctx->pc = ctx->gpr[0]._u32[0];
    *ret = (uint32_t)ctx->pc;
    return 1;
}

/* ---- check: the native code and the region on the same input ---- */
static __attribute__((cold, noinline)) void j218_fail(const char* what, spu_context* ctx, const u128* gpr_in, uint32_t a, uint32_t b)
{
    ST(mismatch);
    fprintf(stderr, "[j218 blend] MISMATCH: %s (native 0x%08X, region 0x%08X) img=%d r1=0x%X A=0x%X MA=0x%X B=0x%X MB=0x%X C=0x%X MC=0x%X T=0x%08X n=%u\n",
            what, a, b, ctx->image_id, gpr_in[1]._u32[0], gpr_in[3]._u32[0], gpr_in[4]._u32[0], gpr_in[5]._u32[0],
            gpr_in[6]._u32[0], gpr_in[7]._u32[0], gpr_in[8]._u32[0], gpr_in[9]._u32[0], gpr_in[10]._u32[0]);
    j218_stats_print("mismatch");
    const char* dump = getenv("PS3RECOMP_NATIVE_J218_DUMP");
    if (dump && *dump) {
        FILE* f = fopen(dump, "wb");
        if (f) { fwrite(gpr_in, sizeof(u128), 128, f); fwrite(ctx->ls, 1, J_LS, f); fclose(f); }
    }
    abort();
}

/* a window of the local store the native writes: [lo, lo + n) */
typedef struct { uint32_t lo, n; } j_win;

static __attribute__((noinline)) uint32_t j218_check(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    static _Thread_local uint8_t* t_ls[2];
    static _Thread_local uint8_t* t_win[2];
    if ((sprn_fpcr() & 0x1C00000u) != 0x1C00000u)       /* RMode toward zero, FZ */
        j218_fail("FPCR is not round toward zero with flush to zero", ctx, ctx->gpr, (uint32_t)sprn_fpcr(), 0x1C00000u);
    j218_args g;
    if (!j218_args_ok(ctx, &g)) { ST(calls); ST(declined); return lifted(ctx, ls, csr); }
    const uint64_t k = __atomic_fetch_add(&s_st.checked, 1, __ATOMIC_RELAXED);
    const int full = s_full_every && k % s_full_every == 0;
    if (!t_ls[0]) {
        t_ls[0] = malloc(J_LS); t_ls[1] = malloc(J_LS);
        t_win[0] = malloc(192u * 1024u + 4096u + J_ZONE); t_win[1] = malloc(192u * 1024u + 4096u + J_ZONE);
        if (!t_ls[0] || !t_ls[1] || !t_win[0] || !t_win[1]) abort();
    }
    const j_win w[3] = { { g.A, 192u * g.groups }, { g.MA, 4u * g.groups }, { g.sp - J_ZONE, J_ZONE } };
    u128 gpr_in[128];
    memcpy(gpr_in, ctx->gpr, sizeof gpr_in);
    const uint32_t pc_in = (uint32_t)ctx->pc;
    if (full) memcpy(t_ls[0], ls, J_LS);
    else { uint32_t o = 0; for (int i = 0; i < 3; i++) { memcpy(t_win[0] + o, ls + w[i].lo, w[i].n); o += w[i].n; } }

    uint32_t ret_n = 0;
    ST(calls);
    if (!j218_blend(ctx, ls, &ret_n, 1)) j218_fail("the native code refused arguments it had accepted", ctx, gpr_in, 0, 0);
    ST(native);
    u128 gn[128];
    memcpy(gn, ctx->gpr, sizeof gn);
    const uint32_t pc_n = (uint32_t)ctx->pc;
    /* the native result aside, the input back */
    if (full) { memcpy(t_ls[1], ls, J_LS); memcpy(ls, t_ls[0], J_LS); }
    else {
        uint32_t o = 0;
        for (int i = 0; i < 3; i++) { memcpy(t_win[1] + o, ls + w[i].lo, w[i].n); o += w[i].n; }
        o = 0;
        for (int i = 0; i < 3; i++) { memcpy(ls + w[i].lo, t_win[0] + o, w[i].n); o += w[i].n; }
    }
    memcpy(ctx->gpr, gpr_in, sizeof gpr_in);
    ctx->pc = pc_in;

    const uint32_t ret_l = lifted(ctx, ls, csr);
    if (ret_l != ret_n) j218_fail("return address", ctx, gpr_in, ret_n, ret_l);
    if ((uint32_t)ctx->pc != pc_n) j218_fail("pc", ctx, gpr_in, pc_n, (uint32_t)ctx->pc);
    static const int cmp[] = { 0, 1 };
    for (int i = 0; i < 2; i++)
        if (memcmp(&gn[cmp[i]], &ctx->gpr[cmp[i]], 16)) j218_fail(i ? "r1" : "r0", ctx, gpr_in, gn[cmp[i]]._u32[0], ctx->gpr[cmp[i]]._u32[0]);
    for (int r = 80; r < 128; r++)
        if (memcmp(&gn[r], &ctx->gpr[r], 16)) j218_fail("a register of r80..r127 (first word)", ctx, gpr_in, gn[r]._u32[0], ctx->gpr[r]._u32[0]);
    if (full) {
        ST(checked_full);
        if (memcmp(t_ls[1], ls, J_LS)) {
            uint32_t a = 0;
            while (t_ls[1][a] == ls[a]) a++;
            const uint8_t nb = t_ls[1][a], lb = ls[a];
            memcpy(ls, t_ls[0], J_LS);          /* the dump is the input */
            memcpy(ctx->gpr, gpr_in, sizeof gpr_in);
            j218_fail("local store: byte (native, region) at the address in the next field", ctx, gpr_in, (uint32_t)nb << 24 | a, (uint32_t)lb << 24 | a);
        }
    } else {
        uint32_t o = 0;
        for (int i = 0; i < 3; i++) {
            if (memcmp(t_win[1] + o, ls + w[i].lo, w[i].n)) {
                uint32_t a = 0;
                while (t_win[1][o + a] == ls[w[i].lo + a]) a++;
                j218_fail(i == 0 ? "bones out, first byte that differs at" : i == 1 ? "weights out, first byte that differs at" : "red zone, first byte that differs at",
                          ctx, gpr_in, w[i].lo + a, w[i].lo + a);
            }
            o += w[i].n;
        }
    }
    j218_stats_tick(k, "check");
    return ret_l;
}

uint32_t inf2_spu_native_j218_16320(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    const int mode = j218_mode();
    uint32_t ret;
    if (J_LIKELY(mode == J_ON)) {
        if (J_UNLIKELY(rsx_ab_period() > 0.0) && !rsx_ab_new_on()) return lifted(ctx, ls, csr);
        if (J_LIKELY(j218_blend(ctx, ls, &ret, 0))) return ret;
        return lifted(ctx, ls, csr);
    }
    if (mode == J_OFF) return lifted(ctx, ls, csr);
    if (mode == J_CHECK) return j218_check(ctx, ls, csr, lifted);
    const uint64_t k = __atomic_fetch_add(&s_st.calls, 1, __ATOMIC_RELAXED);
    j218_stats_tick(k, "stats");
    if (j218_blend(ctx, ls, &ret, 1)) { ST(native); return ret; }
    ST(declined);
    return lifted(ctx, ls, csr);
}

#else  /* no regions on this host: the wrapper is never emitted into a build that runs it */

uint32_t inf2_spu_native_j218_16320(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted) { return lifted(ctx, ls, csr); }
void inf2_spu_native_j218_set_mode(int m) { (void)m; }
void inf2_spu_native_j218_stats(uint64_t out[8]) { memset(out, 0, 8 * sizeof(uint64_t)); }

#endif
