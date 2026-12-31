/*
 * spu_native_edge.c -- Native ARM64 NEON Edge Geometry kernels for inFAMOUS 2
 * (jobmod_d0d15ec83992_ea2a0):
 *
 *   0x04448  vertex decompression (u16 positions + 24-bit unit vectors)
 *   0x099E8  vertex compression, output format 1 (3x float + 2x X11Y11Z10)
 *   0x0C7B8  index decompression (bit-packed delta values + 2-bit tri codes)
 *   0x0A3C8  culling vertex transform (4-wide MVP + perspective divide + clip mask)
 *   0x0A798  triangle culling (vertex xform + frustum/backface/subpixel + compaction)
 *   0x0D0A8  vertex skinning (1/4-bone matrix blend + pos/norm/tan/binorm + normalize)
 *
 * Algorithm & bit-exactness checks adapted for AArch64 NEON from
 * ThiagoFraga761/infamous2-pc (work/port/edge_kernels_native.c, MIT).
 *
 * Compiled as region-style code (-O2 -frounding-math -ffp-contract=off):
 * callers enter under SPR_CSR_RZ (ARM64 FPCR = FZ | RZ), so NEON float ops
 * match SPU truncation + flush-to-zero directly with zero FPCR switches on
 * the fast path. Rare edge cases (selector >= 12, exponent 255) temporarily
 * restore the caller's FPCR and run the exact spu_helpers.h path.
 *
 * Runtime switches:
 *   PS3_SPU_NATIVE_EDGE=0|1|2|stats   default 0 (the regions); the Android setup sets its own default.
 *       2 = live compare: the native runs on a copy of LS and of the 128 registers, then the region runs on the
 *       real state and its result stands. 0x4448 / 0xC7B8 (whole functions): all 256 KB of LS, pc and
 *       r0, r1, r3, r80-r127 are compared; the volatile registers (r2, r4-r79) are counted apart (the native
 *       leaves them as they were, the region leaves scratch: the SPU ABI's callers do not read them).
 *       0x99E8 (the chunk before 0x98B0 of the function at 0x9780): all of LS when the region reaches 0x98B0
 *       (apply_spu_regions.py RESUME, mode 2 calls inf2_spu_native_resume_check there).
 *       A difference is logged (the first PS3_SPU_NATIVE_EDGE_SHOW, default 8) and counted; a line of totals
 *       every PS3_SPU_NATIVE_EDGE_EVERY compared calls (default 20000) and at exit.
 *       PS3_SPU_NATIVE_EDGE_DUMP=<dir>: the entry state of the first 8 differing calls (128 registers, then LS)
 *       for the host replay (tests/edge_native).
 *   PS3_SPU_NATIVE_EDGE_DEC=0|1, _ENC=0|1, _IDX=0|1: one kernel off (default 1 when the switch is on).
 *   PS3RECOMP_AB_PERIOD with PS3RECOMP_AB_SCOPE=new: in-run A/B of mode 1 (native in one half, the regions in
 *       the other; every older switch stays as it is).
 *
 * Every guest offset and count is checked against the 256 KB local store before anything is written (an
 * unmodelled or out-of-range call returns 0 and the region runs); the kernels touch only LS and the registers
 * (no channel, no DMA).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spu_region.h"

typedef uint32_t (*inf2_region_fn)(spu_context* ctx, uint8_t* ls, uint32_t csr);
typedef uint32_t (*inf2_region_resume_fn)(spu_context* ctx, uint8_t* ls, uint32_t csr, int mode);
uint32_t inf2_spu_native_edge_04448(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted);
uint32_t inf2_spu_native_edge_099e8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_resume_fn lifted);
uint32_t inf2_spu_native_edge_0c7b8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted);
uint32_t inf2_spu_native_edge_0a3c8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted);
uint32_t inf2_spu_native_edge_0a798(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted);
uint32_t inf2_spu_native_edge_0d0a8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted);
int infamous2_edge_skip_trim(spu_context* ctx);
void inf2_spu_native_resume_check(spu_context* ctx, uint8_t* ls, uint32_t entry);

#if SPU_REGIONS_OK && defined(__aarch64__)
#include <arm_neon.h>
#include <pthread.h>
#ifndef INF2_EDGE_HOST_TEST
#include "rsx_ab.h"                 /* toolkit libs/video: PS3RECOMP_AB_PERIOD, PS3RECOMP_AB_SCOPE=new */
#endif

#define LSM 0x3FFFFu
#define LSQ 0x3FFF0u
#define F1  0x3F800000u
#define DEC_TAB 0xF380u
#define DEC_K1  0x46352E7Cu
#define DEC_K2  0xC6353150u
#define IDX_TAB_LO   0xEB70u
#define IDX_TAB_HI   0xF000u
#define IDX_TAB_HASH 0x6007FBFCAD636EBCull
#define ENC_OUT_QUADS(o, n2) ((((o) + 20u * (n2) + 8u) & ~15u) + 16u)

static inline __attribute__((unused)) void edge_nat_unused(void)
{
    (void)spu_regions_const_changed;
    (void)spu_regions_init;
}

/* ------------------------------------------------------------------ mode / stats */
static int s_mode;                                  /* 0 off, 1 on, 2 live compare */
static int s_en_dec = 1, s_en_enc = 1, s_en_idx = 1, s_en_xform = 1, s_en_skin = 1, s_en_cull = 1, s_stats = 0;
static unsigned long long s_calls[6], s_fb[6];
/* live compare: calls compared, differing (LS, pc or strict regs), declined by the native, volatile-only */
static unsigned long long s_cmp[6], s_bad[6], s_vol[6];
static unsigned s_show = 8, s_every = 20000;
static const char* s_dump;

static void edge_nat_totals(void)
{
    if (s_mode == 2)
        fprintf(stderr, "[edge native] compared dec %llu (%llu differ, %llu declined, %llu volatile-only) | "
                "enc %llu (%llu differ, %llu declined) | idx %llu (%llu differ, %llu declined, %llu volatile-only) | "
                "xform %llu (%llu differ, %llu declined, %llu volatile-only) | "
                "skin %llu (%llu differ, %llu declined, %llu volatile-only) | "
                "cull %llu (%llu differ, %llu declined, %llu volatile-only)\n",
                s_cmp[0], s_bad[0], s_fb[0], s_vol[0], s_cmp[1], s_bad[1], s_fb[1],
                s_cmp[2], s_bad[2], s_fb[2], s_vol[2], s_cmp[3], s_bad[3], s_fb[3], s_vol[3],
                s_cmp[4], s_bad[4], s_fb[4], s_vol[4], s_cmp[5], s_bad[5], s_fb[5], s_vol[5]);
    else
        fprintf(stderr, "[edge native] dec=%llu (fb=%llu) | enc=%llu (fb=%llu) | idx=%llu (fb=%llu) | "
                "xform=%llu (fb=%llu) | skin=%llu (fb=%llu) | cull=%llu (fb=%llu)\n",
                s_calls[0], s_fb[0], s_calls[1], s_fb[1], s_calls[2], s_fb[2],
                s_calls[3], s_fb[3], s_calls[4], s_fb[4], s_calls[5], s_fb[5]);
}

/* ------------------------------------------------------------------ exact helpers */
typedef u128 Q;

static inline Q V4(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    Q r; r._u32[0] = a; r._u32[1] = b; r._u32[2] = c; r._u32[3] = d; return r;
}
static inline Q splat4(uint32_t x) { return V4(x, x, x, x); }

static inline Q lq(const uint8_t* ls, uint32_t a)
{
    const uint8x16_t raw = vld1q_u8(ls + (a & LSQ));
    const uint32x4_t v = vreinterpretq_u32_u8(vrev32q_u8(raw));
    Q r; vst1q_u32(r._u32, v); return r;
}

static inline void sq(uint8_t* ls, uint32_t a, Q q)
{
    const uint8x16_t raw = vrev32q_u8(vreinterpretq_u8_u32(vld1q_u32(q._u32)));
    vst1q_u8(ls + (a & LSQ), raw);
}

static inline uint32_t word_at(const uint8_t* ls, uint32_t addr)
{
    const uint8_t* q = ls + (addr & LSQ);
    const uint32_t s = addr & 15u;
    return ((uint32_t)q[s] << 24) | ((uint32_t)q[(s + 1u) & 15u] << 16) |
           ((uint32_t)q[(s + 2u) & 15u] << 8) | (uint32_t)q[(s + 3u) & 15u];
}

static inline uint32_t ls_be16(const uint8_t* ls, uint32_t a)
{
    return ((uint32_t)ls[a & LSM] << 8) | (uint32_t)ls[(a + 1u) & LSM];
}

static inline uint32_t ls_rd16(const uint8_t* ls, uint32_t a)
{
    return ((uint32_t)ls[a] << 8) | (uint32_t)ls[a + 1u];
}

static inline void ls_w32(uint8_t* ls, uint32_t a, uint32_t v)
{
    ls[a & LSM] = (uint8_t)(v >> 24);
    ls[(a + 1u) & LSM] = (uint8_t)(v >> 16);
    ls[(a + 2u) & LSM] = (uint8_t)(v >> 8);
    ls[(a + 3u) & LSM] = (uint8_t)v;
}

static inline int q_eq(Q a, uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3)
{
    return a._u32[0] == w0 && a._u32[1] == w1 && a._u32[2] == w2 && a._u32[3] == w3;
}
static inline int q_same(Q a, Q b) { return memcmp(&a, &b, sizeof a) == 0; }

/* ptr + bytes stays inside local store; no unsigned wrap when bytes > SPU_LS_SIZE. */
static inline int ls_fits(uint32_t ptr, uint32_t bytes)
{
    return bytes <= SPU_LS_SIZE && ptr <= SPU_LS_SIZE - bytes;
}

/* ------------------------------------------------------------------ overlap guard */
typedef struct { uint32_t lo, hi; int w; } Span;

static int spans_ok(const Span* s, int n)
{
    for (int i = 0; i < n; i++) {
        if (s[i].hi > SPU_LS_SIZE || s[i].lo > s[i].hi) return 0;
        for (int j = i + 1; j < n; j++)
            if ((s[i].w || s[j].w) && s[i].lo < s[j].hi && s[j].lo < s[i].hi &&
                !(s[i].w >= 2 && s[j].w >= 2 && s[i].w != s[j].w))
                return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ rsqest + fi tables */
static const uint32_t k_rsq_lut[64] = {
    0x350160, 0x34E954, 0x2F993D, 0x2F993D, 0x2AA523, 0x2AA523, 0x26190D, 0x26190D,
    0x21E4F9, 0x21E4F9, 0x1E00E9, 0x1E00E9, 0x1A5CD9, 0x1A5CD9, 0x16F8CB, 0x16F8CB,
    0x13CCC0, 0x13CCC0, 0x10CCB3, 0x10CCB3, 0x0E00AA, 0x0E00AA, 0x0B58A1, 0x0B58A1,
    0x08D498, 0x08D498, 0x067491, 0x067491, 0x043089, 0x043089, 0x020C83, 0x020C83,
    0x7FFDF4, 0x7FD1DE, 0x7859C8, 0x783DBA, 0x71559C, 0x71559C, 0x6AE57C, 0x6AE57C,
    0x64F561, 0x64F561, 0x5F7149, 0x5F7149, 0x5A4D33, 0x5A4D33, 0x55811F, 0x55811F,
    0x51050F, 0x51050F, 0x4CC8FE, 0x4CC8FE, 0x48D0F0, 0x48D0F0, 0x4510E4, 0x4510E4,
    0x4180D7, 0x4180D7, 0x3E24CC, 0x3E24CC, 0x3AF4C3, 0x3AF4C3, 0x37E8BA, 0x37E8BA
};
static uint32_t k_rsq_a[64], k_rsq_s[64];
static _Alignas(16) uint16_t k_frest_base16[32], k_frest_step16[32];

/* fi(w, frest(w)) for 4 lanes at once, 100% pure NEON via vqtbl4q_u8 (zero GPR roundtrips),
 * bit-exact with spu_helpers.h for 1 <= exp(w) <= 251 */
static inline float32x4_t frest_fi4_neon(uint32x4_t w)
{
    const uint32x4_t sg   = vandq_u32(w, vdupq_n_u32(0x80000000u));
    const uint32x4_t e    = vandq_u32(vshrq_n_u32(w, 23), vdupq_n_u32(0xFFu));
    const uint32x4_t re   = vsubq_u32(vdupq_n_u32(253u), e);
    const uint32x4_t idx2 = vshlq_n_u32(vandq_u32(vshrq_n_u32(w, 18), vdupq_n_u32(31u)), 1);
    const uint32x4_t dup2 = vorrq_u32(idx2, vshlq_n_u32(idx2, 8));
    static const uint8_t k_off[16] = { 0, 1, 0xFF, 0xFF, 0, 1, 0xFF, 0xFF, 0, 1, 0xFF, 0xFF, 0, 1, 0xFF, 0xFF };
    const uint8x16_t shuf = vaddq_u8(vreinterpretq_u8_u32(dup2), vld1q_u8(k_off));
    const uint32x4_t hi   = vshlq_n_u32(vreinterpretq_u32_u8(vqtbl4q_u8(vld1q_u8_x4((const uint8_t*)k_frest_base16), shuf)), 19);
    const uint32x4_t st   = vreinterpretq_u32_u8(vqtbl4q_u8(vld1q_u8_x4((const uint8_t*)k_frest_step16), shuf));
    const uint32x4_t y    = vandq_u32(w, vdupq_n_u32(0x7FFFFu));
    const uint32x4_t p    = vmulq_u32(st, y);
    const uint32x4_t d    = vsubq_u32(hi, p);
    const uint32x4_t brw  = vcltq_u32(hi, p);
    const uint32x4_t f8   = vandq_u32(vshrq_n_u32(d, 8), vdupq_n_u32(0x7FFFFFu));
    const uint32x4_t f9   = vshrq_n_u32(d, 9);
    const uint32x4_t frac = vbslq_u32(brw, f8, f9);
    const uint32x4_t e2   = vaddq_u32(re, brw);
    return vreinterpretq_f32_u32(vorrq_u32(sg, vorrq_u32(vshlq_n_u32(e2, 23), frac)));
}

/* fi(s, frsqest(s)) for 4 lanes at once, bit-exact with spu_helpers.h */
static inline float32x4_t rsq4_neon(uint32x4_t s)
{
    const uint32x4_t e = vandq_u32(vshrq_n_u32(s, 23), vdupq_n_u32(0xFFu));
    const uint32x4_t idx = vandq_u32(vshrq_n_u32(s, 18), vdupq_n_u32(63u));
    const uint32_t i0 = vgetq_lane_u32(idx, 0), i1 = vgetq_lane_u32(idx, 1);
    const uint32_t i2 = vgetq_lane_u32(idx, 2), i3 = vgetq_lane_u32(idx, 3);
    const uint32_t av[4] = { k_rsq_a[i0], k_rsq_a[i1], k_rsq_a[i2], k_rsq_a[i3] };
    const uint32_t sv[4] = { k_rsq_s[i0], k_rsq_s[i1], k_rsq_s[i2], k_rsq_s[i3] };
    const uint32x4_t A = vld1q_u32(av);
    const uint32x4_t St = vld1q_u32(sv);
    const uint32x4_t y = vandq_u32(s, vdupq_n_u32(0x7FFFFu));
    const uint32x4_t mh = vsubq_u32(A, vshrq_n_u32(vaddq_u32(vmulq_u32(St, y), vdupq_n_u32(255u)), 8));
    const uint32x4_t below1 = vcltq_u32(mh, vdupq_n_u32(0x1000000u));
    const uint32x4_t frac = vandq_u32(vbslq_u32(below1, mh, vshrq_n_u32(mh, 1)), vdupq_n_u32(0x7FFFFFu));
    uint32x4_t rexp = vsubq_u32(vdupq_n_u32(190u), vshrq_n_u32(vaddq_u32(e, vdupq_n_u32(1u)), 1));
    rexp = vbslq_u32(vceqq_u32(e, vdupq_n_u32(0u)), vdupq_n_u32(0xFFu), rexp);
    rexp = vsubq_u32(rexp, vshrq_n_u32(below1, 31));
    return vreinterpretq_f32_u32(vorrq_u32(vshlq_n_u32(rexp, 23), frac));
}

/* ------------------------------------------------------------------ 0x4448 tables */
static const uint32_t k_dec_tab[64] = {
    0x80010203, 0x10111213, 0x94151617, 0xBF800000, 0x00010203, 0x10111213, 0x14151617, 0xBF800000,
    0x80010203, 0x10111213, 0x94151617, 0x3F800000, 0x00010203, 0x10111213, 0x14151617, 0x3F800000,
    0x90111213, 0x00010203, 0x94151617, 0xBF800000, 0x10111213, 0x00010203, 0x14151617, 0xBF800000,
    0x90111213, 0x00010203, 0x94151617, 0x3F800000, 0x10111213, 0x00010203, 0x14151617, 0x3F800000,
    0x90111213, 0x14151617, 0x80010203, 0xBF800000, 0x10111213, 0x14151617, 0x00010203, 0xBF800000,
    0x90111213, 0x14151617, 0x80010203, 0x3F800000, 0x10111213, 0x14151617, 0x00010203, 0x3F800000,
    0x4552524F, 0x523A2061, 0x7474656D, 0x70742074, 0x6F207573, 0x6520736B, 0x696E6E69, 0x6E672077,
    0x6974686F, 0x75742061, 0x6C6C6F63, 0x6174696E, 0x6720616E, 0x20657874, 0x72612075, 0x6E69666F
};
static uint8_t k_dec_src[12][4];
static uint32_t k_dec_sgn[12];
static uint32_t k_dec_w[12];
static uint8_t k_dec_tab_be[256];
static int g_dec_ok;

/* ------------------------------------------------------------------ 0xC7B8 tables */
#define IDX_MAXL 4096u
#define IDX_MAXT 8192u
#define IDX_MAXV (8192u + 16u * IDX_MAXL + 64u)
#define IDX_MAXE (8u * IDX_MAXL + 24u * (IDX_MAXT / 8u) + 64u)
#define IDX_BUF_BYTES (2u * (IDX_MAXV + IDX_MAXE + IDX_MAXT / 8u + 64u))

static _Alignas(16) uint8_t  k_idx_shuf[256][16];
static _Alignas(16) uint16_t k_idx_cofs[256][8];
static _Alignas(16) uint16_t k_idx_sel[256][8];
static _Alignas(16) uint8_t  k_idx_pair_tbl[16][16];
static uint8_t k_idx_take[16];

static int g_idx_tab_ok;
static uint8_t g_idx_tab[IDX_TAB_HI - IDX_TAB_LO];

static void idx_pair_tri(int code, const uint16_t* p, uint16_t next, uint16_t* t, int* used)
{
    if (code == 3) { t[0] = next; t[1] = next + 1; t[2] = next + 2; *used = 3; return; }
    static const int ia[3] = { 0, 2, 1 }, ib[3] = { 2, 1, 0 };
    t[0] = p[ia[code]]; t[1] = p[ib[code]]; t[2] = next; *used = 1;
}

static __attribute__((cold, noinline)) void edge_nat_init(void)
{
    for (int i = 0; i < 64; i++) {
        k_rsq_a[i] = (((k_rsq_lut[i] >> 10) & 0x1FFFu) | 0x2000u) << 11;
        k_rsq_s[i] = k_rsq_lut[i] & 0x3FFu;
    }
    for (int i = 0; i < 32; i++) {
        k_frest_base16[i] = (uint16_t)((spu_frest_fraction_lut[i] >> 10) & 0x1FFFu);
        k_frest_step16[i] = (uint16_t)(spu_frest_fraction_lut[i] & 0x3FFu);
    }
    int ok = 1;
    for (int s = 0; s < 12; s++) {
        const uint32_t* t = k_dec_tab + 4 * s;
        for (int c = 0; c < 3; c++) {
            const uint32_t w = t[c] & 0x7FFFFFFFu;
            k_dec_src[s][c] = (w == 0x00010203u) ? 0 : (w == 0x10111213u) ? 1 : (w == 0x14151617u) ? 2 : (ok = 0, 0);
        }
        k_dec_src[s][3] = 3;
        k_dec_sgn[s] = t[0] & 0x80000000u;
        k_dec_w[s] = t[3];
        if ((t[0] ^ t[2]) & 0x80000000u) ok = 0;
    }
    for (int i = 0; i < 64; i++) {
        const uint32_t w = __builtin_bswap32(k_dec_tab[i]);
        memcpy(k_dec_tab_be + 4 * i, &w, 4);
    }
    g_dec_ok = ok;

    for (int nib = 0; nib < 16; nib++) {
        const uint16_t p[3] = { 3, 4, 5 };
        uint16_t t1[3], t2[3]; int u1, u2;
        idx_pair_tri(nib >> 2, p, 8, t1, &u1);
        idx_pair_tri(nib & 3, t1, (uint16_t)(8 + u1), t2, &u2);
        uint16_t idx6[8] = { t1[0], t1[1], t1[2], t2[0], t2[1], t2[2], 0, 0 };
        for (int j = 0; j < 6; j++) {
            /* byte indices into {prev (0..15), en (16..31)} for vqtbl2q_u8 */
            k_idx_pair_tbl[nib][2 * j]     = (uint8_t)(2u * idx6[j]);
            k_idx_pair_tbl[nib][2 * j + 1] = (uint8_t)(2u * idx6[j] + 1u);
        }
        k_idx_pair_tbl[nib][12] = 0xFF; k_idx_pair_tbl[nib][13] = 0xFF;
        k_idx_pair_tbl[nib][14] = 0xFF; k_idx_pair_tbl[nib][15] = 0xFF;
        k_idx_take[nib] = (uint8_t)(u1 + u2);
    }
    for (int m = 0; m < 256; m++) {
        int ones = 0;
        for (int j = 0; j < 8; j++) {
            const int f = (m >> (7 - j)) & 1;
            k_idx_shuf[m][2 * j]     = f ? (uint8_t)(2 * ones) : 0xFF;
            k_idx_shuf[m][2 * j + 1] = f ? (uint8_t)(2 * ones + 1) : 0xFF;
            k_idx_cofs[m][j] = (uint16_t)(j - ones);
            k_idx_sel[m][j]  = f ? 0xFFFFu : 0x0000u;
            if (f) ones++;
        }
    }

    const char* e = getenv("PS3_SPU_NATIVE_EDGE");
    s_mode = 0;
    if (e && *e) {
        if (!strcmp(e, "stats")) { s_mode = 1; s_stats = 1; }
        else if (!strcmp(e, "check")) s_mode = 2;
        else { s_mode = atoi(e); if (s_mode < 0 || s_mode > 2) s_mode = 0; }
    }
    const char* ed = getenv("PS3_SPU_NATIVE_EDGE_DEC");
    if (ed && *ed) s_en_dec = atoi(ed) != 0;
    const char* ee = getenv("PS3_SPU_NATIVE_EDGE_ENC");
    if (ee && *ee) s_en_enc = atoi(ee) != 0;
    const char* ei = getenv("PS3_SPU_NATIVE_EDGE_IDX");
    if (ei && *ei) s_en_idx = atoi(ei) != 0;
    const char* ex = getenv("PS3_SPU_NATIVE_EDGE_XFORM");
    if (ex && *ex) s_en_xform = atoi(ex) != 0;
    const char* es = getenv("PS3_SPU_NATIVE_EDGE_SKIN");
    if (es && *es) s_en_skin = atoi(es) != 0;
    const char* ec = getenv("PS3_SPU_NATIVE_EDGE_CULL");
    if (ec && *ec) s_en_cull = atoi(ec) != 0;
    if (!s_mode) s_en_dec = s_en_enc = s_en_idx = s_en_xform = s_en_skin = s_en_cull = 0;
    const char* sh = getenv("PS3_SPU_NATIVE_EDGE_SHOW");
    if (sh && *sh) s_show = (unsigned)atoi(sh);
    const char* ev = getenv("PS3_SPU_NATIVE_EDGE_EVERY");
    if (ev && *ev && atoi(ev) > 0) s_every = (unsigned)atoi(ev);
    s_dump = getenv("PS3_SPU_NATIVE_EDGE_DUMP");
    if (s_dump && !*s_dump) s_dump = NULL;
    if (s_mode == 2) s_stats = 1;
    if (s_stats) atexit(edge_nat_totals);
    fprintf(stderr, "[edge native] Edge vertex decode/encode/index/xform/skin/cull: %s (dec %d enc %d idx %d xform %d skin %d cull %d)\n",
            s_mode == 2 ? "live compare" : s_mode ? "on" : "off (PS3_SPU_NATIVE_EDGE=0)",
            s_en_dec, s_en_enc, s_en_idx, s_en_xform, s_en_skin, s_en_cull);
}

static pthread_once_t s_once = PTHREAD_ONCE_INIT;
static int s_ready;

static inline void edge_nat_ensure_init(void)
{
    if (SPR_UNLIKELY(!__atomic_load_n(&s_ready, __ATOMIC_ACQUIRE))) {
        pthread_once(&s_once, edge_nat_init);
        __atomic_store_n(&s_ready, 1, __ATOMIC_RELEASE);
    }
}

/* ================================================================== 0x04448: vertex decompression */
typedef struct {
    uint32_t S, P, P2, U1, U2, U3, n2, tan;
    uint32_t slot[3];
    Q X, shr, shl;
} Dec;

static inline int dec_free_slot(Q q)
{
    for (int i = 0; i < 16; i++)
        if (!((q._u32[i >> 2] >> (24 - 8 * (i & 3))) & 0xFFu)) return i;
    return -1;
}

static inline void dec_set_slot(Q* q, int i, uint32_t v)
{
    const int sh = 24 - 8 * (i & 3);
    q->_u32[i >> 2] = (q->_u32[i >> 2] & ~(0xFFu << sh)) | (v << sh);
}

static inline Q dec_pos_q(const uint8_t* ls, uint32_t rec, Q X, Q shr, Q shl)
{
    const Q v = spu_a(V4(ls_be16(ls, rec), ls_be16(ls, rec + 2u), ls_be16(ls, rec + 4u), 0u), X);
    Q r = spu_fa(spu_csflt(spu_rotma(v, shr), 155), spu_cuflt(spu_shl(v, shl), 123));
    r._u32[3] = F1;
    return r;
}

static inline void dec_uv_pair_q(const uint8_t* ls, uint32_t ra, uint32_t rb, Q* na, Q* nb)
{
    const uint32_t a0 = ls[ra & LSM], a1 = ls[(ra + 1u) & LSM], a2 = ls[(ra + 2u) & LSM];
    const uint32_t b0 = ls[rb & LSM], b1 = ls[(rb + 1u) & LSM], b2 = ls[(rb + 2u) & LSM];
    const Q q = V4(F1 | ((a0 << 8 | a1) >> 6), F1 | (((a1 << 8 | a2) >> 4) & 0x3FFu),
                   F1 | ((b0 << 8 | b1) >> 6), F1 | (((b1 << 8 | b2) >> 4) & 0x3FFu));
    const Q m = spu_fma(splat4(DEC_K1), q, splat4(DEC_K2));
    const Q sq_v = spu_fm(m, m);
    const Q s = spu_fs(splat4(F1), spu_fa(sq_v, spu_shlqbyi(sq_v, 4)));
    const Q h = spu_fm(s, spu_fi(s, spu_frsqest(s)));
    const Q msk_sign = V4(0x80000000u, 0x80000000u, 0x80000000u, 0xFFFFFFFFu);
    const Q msk_sel  = V4(0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu, 0u);
    const Q base     = V4(0u, 0u, 0u, 0x0C0D0E0Fu);
    const Q ta = lq(ls, DEC_TAB + 16u * (a2 & 15u));
    const Q tb = lq(ls, DEC_TAB + 16u * (b2 & 15u));
    *na = spu_shufb(spu_selb(h, ta, msk_sign), m, spu_selb(base, ta, msk_sel));
    *nb = spu_shufb(spu_selb(h, tb, msk_sign), m,
                    spu_a(spu_selb(base, tb, msk_sel), V4(0x08080808u, 0x08080808u, 0x08080808u, 0u)));
}

static __attribute__((noinline)) void dec_exact_pos(uint8_t* ls, const Dec* k, uint32_t csr)
{
    spr_csr(csr);
    for (uint32_t i = 0; i < k->n2; i++)
        sq(ls, k->U1 + 16u * i, dec_pos_q(ls, k->P + 9u * i, k->X, k->shr, k->shl));
    spr_csr(SPR_CSR_RZ);
}

static __attribute__((noinline)) void dec_exact_uv(uint8_t* ls, uint32_t rec, uint32_t stride,
                                                   uint32_t dst, uint32_t n2, uint32_t csr)
{
    spr_csr(csr);
    for (uint32_t i = 0; i < n2; i += 2u) {
        Q a, b;
        dec_uv_pair_q(ls, rec + stride * i, rec + stride * (i + 1u), &a, &b);
        sq(ls, dst + 16u * i, a);
        sq(ls, dst + 16u * i + 16u, b);
    }
    spr_csr(SPR_CSR_RZ);
}

static __attribute__((noinline)) void dec_exact_uv_pair(uint8_t* ls, uint32_t ra, uint32_t rb,
                                                        uint32_t dst, uint32_t csr)
{
    spr_csr(csr);
    Q a, b;
    dec_uv_pair_q(ls, ra, rb, &a, &b);
    sq(ls, dst, a);
    sq(ls, dst + 16u, b);
    spr_csr(SPR_CSR_RZ);
}

/* NEON fast position decode (caller FPCR is already SPR_CSR_RZ, b <= 16) */
static void dec_fast_pos_neon(uint8_t* ls, const Dec* k, uint32_t b)
{
    const uint32x4_t X = vld1q_u32(k->X._u32);
    const int32x4_t shr_neg = vdupq_n_s32(-(int32_t)(16u - b));
    const int32x4_t shl_pos = vdupq_n_s32((int32_t)(16u + b));
    const float32x4_t scale_lo = vdupq_n_f32(0x1p-32f);
    const uint8_t* src = ls + k->P;
    uint8_t* dst = ls + (k->U1 & LSQ);
    for (uint32_t i = 0; i < k->n2; i++, src += 9, dst += 16) {
        const uint32_t raw_arr[4] = {
            ((uint32_t)src[0] << 8) | src[1],
            ((uint32_t)src[2] << 8) | src[3],
            ((uint32_t)src[4] << 8) | src[5],
            0u
        };
        const uint32x4_t v = vaddq_u32(vld1q_u32(raw_arr), X);
        const float32x4_t hi = vcvtq_f32_s32(vshlq_s32(vreinterpretq_s32_u32(v), shr_neg));
        const float32x4_t lo = vmulq_f32(vcvtq_f32_u32(vshlq_u32(v, shl_pos)), scale_lo);
        uint32x4_t r = vreinterpretq_u32_f32(vaddq_f32(hi, lo));
        r = vsetq_lane_u32(F1, r, 3);
        vst1q_u8(dst, vrev32q_u8(vreinterpretq_u8_u32(r)));
    }
}

/* NEON fast unit-vector decode (4 vertices at a time, FPCR = SPR_CSR_RZ) */
static void dec_fast_uv_neon(uint8_t* ls, uint32_t rec, uint32_t stride,
                             uint32_t dst, uint32_t n2, uint32_t csr)
{
    const float32x4_t k1 = vreinterpretq_f32_u32(vdupq_n_u32(DEC_K1));
    const float32x4_t k2 = vreinterpretq_f32_u32(vdupq_n_u32(DEC_K2));
    const float32x4_t one = vdupq_n_f32(1.0f);
    const uint32x4_t exp_mask = vdupq_n_u32(0x7F800000u);
    dst &= LSQ;

    uint32_t i = 0;
    for (; i + 4u <= n2; i += 4u) {
        const uint8_t* p0 = ls + rec + stride * i;
        const uint8_t* p1 = p0 + stride;
        const uint8_t* p2 = p1 + stride;
        const uint8_t* p3 = p2 + stride;
        const uint32_t s0 = p0[2] & 15u, s1 = p1[2] & 15u, s2 = p2[2] & 15u, s3 = p3[2] & 15u;
        const uint32_t qa_arr[4] = {
            F1 | ((((uint32_t)p0[0] << 8) | p0[1]) >> 6),
            F1 | ((((uint32_t)p1[0] << 8) | p1[1]) >> 6),
            F1 | ((((uint32_t)p2[0] << 8) | p2[1]) >> 6),
            F1 | ((((uint32_t)p3[0] << 8) | p3[1]) >> 6)
        };
        const uint32_t qb_arr[4] = {
            F1 | (((((uint32_t)p0[1] << 8) | p0[2]) >> 4) & 0x3FFu),
            F1 | (((((uint32_t)p1[1] << 8) | p1[2]) >> 4) & 0x3FFu),
            F1 | (((((uint32_t)p2[1] << 8) | p2[2]) >> 4) & 0x3FFu),
            F1 | (((((uint32_t)p3[1] << 8) | p3[2]) >> 4) & 0x3FFu)
        };
        const float32x4_t ma = vfmaq_f32(k2, k1, vreinterpretq_f32_u32(vld1q_u32(qa_arr)));
        const float32x4_t mb = vfmaq_f32(k2, k1, vreinterpretq_f32_u32(vld1q_u32(qb_arr)));
        const float32x4_t sqa = vmulq_f32(ma, ma);
        const float32x4_t sqb = vmulq_f32(mb, mb);
        const float32x4_t sv = vsubq_f32(one, vaddq_f32(sqa, sqb));
        const uint32x4_t su = vreinterpretq_u32_f32(sv);
        const float32x4_t rv = rsq4_neon(su);
        const uint32x4_t nz = vtstq_u32(su, exp_mask);
        const uint32x4_t hv = vandq_u32(vreinterpretq_u32_f32(vmulq_f32(sv, rv)), nz);

        uint32_t h_arr[4], ma_arr[4], mb_arr[4];
        vst1q_u32(h_arr, vandq_u32(hv, vdupq_n_u32(0x7FFFFFFFu)));
        vst1q_u32(ma_arr, vreinterpretq_u32_f32(ma));
        vst1q_u32(mb_arr, vreinterpretq_u32_f32(mb));
        const uint32_t sels[4] = { s0, s1, s2, s3 };

        for (uint32_t k = 0; k < 4u; k++) {
            const uint32_t sel = sels[k];
            if (SPR_UNLIKELY(sel >= 12u)) {
                const uint32_t p = k & ~1u;
                dec_exact_uv_pair(ls, rec + stride * (i + p), rec + stride * (i + p + 1u),
                                  dst + 16u * (i + p), csr);
                if ((k & 1u) == 0u) k++;
                continue;
            }
            const uint32_t vals[4] = { h_arr[k] | k_dec_sgn[sel], ma_arr[k], mb_arr[k], k_dec_w[sel] };
            const uint8_t* src_idx = k_dec_src[sel];
            const uint32_t out_arr[4] = { vals[src_idx[0]], vals[src_idx[1]], vals[src_idx[2]], vals[3] };
            vst1q_u8(ls + dst + 16u * (i + k), vrev32q_u8(vreinterpretq_u8_u32(vld1q_u32(out_arr))));
        }
    }
    if (i < n2) {
        /* 2 trailing vertices (n2 is always even) */
        dec_exact_uv_pair(ls, rec + stride * i, rec + stride * (i + 1u), dst + 16u * i, csr);
    }
}

static int edge_dec(u128* const gpr, uint8_t* ls, uint32_t csr)
{
    const uint32_t S = gpr[3]._u32[0], T = gpr[4]._u32[0], D = gpr[5]._u32[0], sp = gpr[1]._u32[0];
    /* every bound as `x > LIMIT - k`: no u32 wraparound for a guest value near 4 GB */
    if ((sp & 15u) || sp < 0x400u || sp > SPU_LS_SIZE - 0x20u || (S & 15u) || S > SPU_LS_SIZE - 0x180u) {
        if (s_stats) __atomic_fetch_add(&s_fb[0], 1, __ATOMIC_RELAXED);
        return 0;
    }
    const uint32_t F = word_at(ls, D + 44u), F2 = word_at(ls, D + 0x30u);
    const Q f0 = lq(ls, F), f1 = lq(ls, F + 16u);
    if ((f0._u32[0] >> 24) != 2u || (f0._u32[2] & 0xFFu) != 1u || (f1._u32[0] & 0xFFu) != 2u) {
        if (s_stats) __atomic_fetch_add(&s_fb[0], 1, __ATOMIC_RELAXED);
        return 0;
    }
    if (F2) {
        const Q g = lq(ls, F2);
        if ((g._u32[0] >> 24) != 1u || (g._u32[2] & 0xFFu) != 3u) {
            if (s_stats) __atomic_fetch_add(&s_fb[0], 1, __ATOMIC_RELAXED);
            return 0;
        }
    }
    Dec k; memset(&k, 0, sizeof k);
    k.S = S; k.tan = F2 != 0u;
    k.P = word_at(ls, D + 20u); k.P2 = word_at(ls, D + 24u);
    const uint32_t numv = lq(ls, S)._u32[2] >> 16;
    if (!numv) { if (s_stats) __atomic_fetch_add(&s_fb[0], 1, __ATOMIC_RELAXED); return 0; }
    k.n2 = (numv + 1u) & ~1u;
    Q slots = lq(ls, S + 0x170u);
    for (uint32_t j = 0; j < 2u + k.tan; j++) {
        const int idx = dec_free_slot(slots);
        if (idx < 0) { if (s_stats) __atomic_fetch_add(&s_fb[0], 1, __ATOMIC_RELAXED); return 0; }
        dec_set_slot(&slots, idx, j + 1u);
        k.slot[j] = (uint32_t)idx;
    }
    k.U1 = word_at(ls, S + 16u + 4u * k.slot[0]);
    k.U2 = word_at(ls, S + 16u + 4u * k.slot[1]);
    k.U3 = k.tan ? word_at(ls, S + 16u + 4u * k.slot[2]) : 0u;
    const uint32_t X = word_at(ls, D + 40u);
    k.X = V4(word_at(ls, X), word_at(ls, X + 4u), word_at(ls, X + 8u), word_at(ls, X + 12u));
    const uint32_t b = lq(ls, T + 0x10u)._u32[2] & 0xFFu;
    k.shr = V4(b - 16u, b - 16u, b - 16u, 0u);
    k.shl = V4(16u + b, 16u + b, 16u + b, 32u);

    Span s[14]; int ns = 0;
    s[ns++] = (Span){ sp - 0x50u, sp + 0x20u, 1 };
    s[ns++] = (Span){ S + 0x50u, S + 0x70u, 1 };
    s[ns++] = (Span){ S + 0x170u, S + 0x180u, 1 };
    s[ns++] = (Span){ S, S + 0x50u, 0 };
    s[ns++] = (Span){ (k.U2 & LSQ) + 16u * k.n2, (k.U2 & LSQ) + 16u * (k.n2 + 2u), 2 };
    s[ns++] = (Span){ k.U1 & LSQ, (k.U1 & LSQ) + 16u * k.n2, 2 };
    s[ns++] = (Span){ k.U2 & LSQ, (k.U2 & LSQ) + 16u * k.n2, 2 };
    if (k.tan) {
        s[ns++] = (Span){ (k.U3 & LSQ) + 16u * k.n2, (k.U3 & LSQ) + 16u * (k.n2 + 2u), 3 };
        s[ns++] = (Span){ k.U3 & LSQ, (k.U3 & LSQ) + 16u * k.n2, 3 };
    }
    s[ns++] = (Span){ k.P, k.P + 9u * k.n2, 0 };
    if (k.tan) s[ns++] = (Span){ k.P2, k.P2 + 3u * k.n2, 0 };
    s[ns++] = (Span){ X & LSQ, (X & LSQ) + 32u, 0 };
    s[ns++] = (Span){ 0x4000u, 0xF6B0u, 0 };
    s[ns++] = (Span){ D & LSQ, (D & LSQ) + 64u, 0 };
    if (!spans_ok(s, ns) || ((T + 0x10u) & LSQ) + 16u > SPU_LS_SIZE || (F & LSQ) + 32u > SPU_LS_SIZE) {
        if (s_stats) __atomic_fetch_add(&s_fb[0], 1, __ATOMIC_RELAXED);
        return 0;
    }
    const uint32_t rd[3] = { (T + 0x10u) & LSQ, F & LSQ, F2 & LSQ };
    for (int r = 0; r < 3; r++)
        for (int i = 0; i < ns; i++)
            if (s[i].w && rd[r] < s[i].hi && s[i].lo < rd[r] + 32u) {
                if (s_stats) __atomic_fetch_add(&s_fb[0], 1, __ATOMIC_RELAXED);
                return 0;
            }

    /* prologue */
    sq(ls, sp - 0x10u, gpr[80]); sq(ls, sp - 0x20u, gpr[81]); sq(ls, sp - 0x30u, gpr[82]);
    sq(ls, sp + 0x10u, gpr[0]);  sq(ls, sp - 0x50u, gpr[1]);
    {
        Q q = lq(ls, S + 0x50u); q._u32[1] = k.P; q._u32[2] = k.P; q._u32[3] = k.U1; sq(ls, S + 0x50u, q);
        q = lq(ls, S + 0x60u); q._u32[0] = k.U2; if (k.tan) q._u32[1] = k.U3; sq(ls, S + 0x60u, q);
        sq(ls, S + 0x170u, slots);
    }
    const int fast = g_dec_ok && k.P + 9u * k.n2 + 16u <= SPU_LS_SIZE &&
                     (!k.tan || k.P2 + 3u * k.n2 + 16u <= SPU_LS_SIZE) &&
                     memcmp(ls + DEC_TAB, k_dec_tab_be, sizeof k_dec_tab_be) == 0;
    sq(ls, k.U2 + 16u * k.n2, splat4(0u));
    sq(ls, k.U2 + 16u * k.n2 + 16u, splat4(0u));
    if (!fast || b > 16u) dec_exact_pos(ls, &k, csr);
    else dec_fast_pos_neon(ls, &k, b);

    if (!fast) {
        dec_exact_uv(ls, k.P + 6u, 9u, k.U2, k.n2, csr);
        if (k.tan) {
            sq(ls, k.U3 + 16u * k.n2, splat4(0u));
            sq(ls, k.U3 + 16u * k.n2 + 16u, splat4(0u));
            dec_exact_uv(ls, k.P2, 3u, k.U3, k.n2, csr);
        }
    } else {
        dec_fast_uv_neon(ls, k.P + 6u, 9u, k.U2, k.n2, csr);
        if (k.tan) {
            sq(ls, k.U3 + 16u * k.n2, splat4(0u));
            sq(ls, k.U3 + 16u * k.n2 + 16u, splat4(0u));
            dec_fast_uv_neon(ls, k.P2, 3u, k.U3, k.n2, csr);
        }
    }
    gpr[80] = lq(ls, sp - 0x10u);
    gpr[81] = lq(ls, sp - 0x20u);
    gpr[82] = lq(ls, sp - 0x30u);
    gpr[0]  = lq(ls, sp + 0x10u);
    return 1;
}

/* ================================================================== 0x099E8: vertex compression */
static const uint32_t k_enc_scale[4] = { 0x3F7FE000u, 0x3F7FE000u, 0x3F7FC000u, 0u };
static const uint32_t k_enc_bias[4]  = { 0xBA000000u, 0xBA000000u, 0xBA800000u, 0u };

typedef struct { uint32_t O, n2, U1, U2, U3; Q scale, bias; } Enc;

static inline int enc_slot(Q q, uint32_t id)
{
    for (int i = 0; i < 16; i++)
        if (((q._u32[i >> 2] >> (24 - 8 * (i & 3))) & 0xFFu) == id) return i;
    return -1;
}

static inline uint32_t enc_pack_q(Q v, Q scale, Q bias)
{
    const Q c = spu_cflts(spu_fma(scale, v, bias), 142);
    return (c._u32[2] & 0xFFC00000u) | ((c._u32[1] >> 21) << 11) | (c._u32[0] >> 21);
}

static __attribute__((noinline)) void enc_tail(uint8_t* ls, const Enc* k, uint32_t csr)
{
    spr_csr(csr);
    const uint32_t last = k->n2 - 1u;
    const uint32_t n = enc_pack_q(lq(ls, k->U2 + 16u * last), k->scale, k->bias);
    const uint32_t t = enc_pack_q(lq(ls, k->U3 + 16u * last), k->scale, k->bias);
    spr_csr(SPR_CSR_RZ);
    const uint32_t g = k->O + 20u * k->n2 - 8u;
    const uint32_t end = ENC_OUT_QUADS(k->O, k->n2);
    const uint8_t pat[16] = {
        (uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n,
        (uint8_t)(t >> 24), (uint8_t)(t >> 16), (uint8_t)(t >> 8), (uint8_t)t
    };
    for (uint32_t a = k->O + 20u * k->n2; a < end; a++)
        ls[a & LSM] = pat[(a - g) & 15u];
}

static __attribute__((noinline)) void enc_exact(uint8_t* ls, const Enc* k, uint32_t from, uint32_t to, uint32_t csr)
{
    spr_csr(csr);
    for (uint32_t v = from; v < to; v++) {
        const Q p = lq(ls, k->U1 + 16u * v);
        const uint32_t n = enc_pack_q(lq(ls, k->U2 + 16u * v), k->scale, k->bias);
        const uint32_t t = enc_pack_q(lq(ls, k->U3 + 16u * v), k->scale, k->bias);
        const uint32_t o = k->O + 20u * v;
        ls_w32(ls, o, p._u32[0]); ls_w32(ls, o + 4u, p._u32[1]); ls_w32(ls, o + 8u, p._u32[2]);
        ls_w32(ls, o + 12u, n); ls_w32(ls, o + 16u, t);
    }
    spr_csr(SPR_CSR_RZ);
}

/* On ARM64 under SPR_CSR_RZ (FZ|RZ), vcvtq_s32_f32 saturates directly to
 * [INT32_MIN, INT32_MAX] matching spu_cflts(fma(scale, v, bias), 142) for all
 * inputs without exponent 255. */
static inline uint32_t enc_pack_neon(float32x4_t v, float32x4_t scale, float32x4_t bias, float32x4_t s31)
{
    const float32x4_t f = vfmaq_f32(bias, scale, v);
    const uint32x4_t c = vreinterpretq_u32_s32(vcvtq_s32_f32(vmulq_f32(f, s31)));
    const uint32_t x = vgetq_lane_u32(c, 0);
    const uint32_t y = vgetq_lane_u32(c, 1);
    const uint32_t z = vgetq_lane_u32(c, 2);
    return (z & 0xFFC00000u) | ((y >> 21) << 11) | (x >> 21);
}

static inline int has_exp255_xyz(uint32x4_t v)
{
    const uint32x4_t em = vdupq_n_u32(0x7F800000u);
    const uint32x4_t eq = vceqq_u32(vandq_u32(v, em), em);
    return (vgetq_lane_u32(eq, 0) | vgetq_lane_u32(eq, 1) | vgetq_lane_u32(eq, 2)) != 0u;
}

static int edge_enc(u128* const gpr, uint8_t* ls, uint32_t csr)
{
    const uint32_t S = gpr[81]._u32[0], O = gpr[82]._u32[0], n2 = gpr[33]._u32[0];
    if (gpr[27]._u32[0] != S + 16u || !q_eq(gpr[37], 0x003FF800u, 0x003FF800u, 0x003FF800u, 0x003FF800u) ||
        !q_eq(gpr[44], 0x03030303u, 0x03030303u, 0x03030303u, 0x03030303u) ||
        !q_eq(gpr[26], 0x20212223u, 0x24252627u, 0x28292A2Bu, 0x2C2D2E2Fu) ||
        !q_eq(gpr[30], 0x10111213u, 0x14151617u, 0x18191A1Bu, 0x1C1D1E1Fu) ||
        !q_eq(gpr[41], 0x08090001u, 0x18191011u, 0x08090001u, 0x18191011u) ||
        !q_eq(gpr[31], 0x0D04051Cu, 0x1D14150Cu, 0x0D04051Cu, 0x1D14150Cu) ||
        !q_eq(lq(ls, 0xE910u), 0xFFFFFFFBu, 0xFFFFFFFEu, 0u, 0u) ||
        !q_same(gpr[29], lq(ls, 0xE920u)) || !q_same(gpr[28], lq(ls, 0xE930u))) {
        if (s_stats) __atomic_fetch_add(&s_fb[1], 1, __ATOMIC_RELAXED);
        return 0;
    }
    if (!n2 || (n2 & 1u) || n2 > 0x2000u || (S & 15u) || S > SPU_LS_SIZE - 0x180u ||
        O >= SPU_LS_SIZE || ENC_OUT_QUADS(O, n2) > SPU_LS_SIZE) {
        if (s_stats) __atomic_fetch_add(&s_fb[1], 1, __ATOMIC_RELAXED);
        return 0;
    }
    const Q slots = lq(ls, S + 0x170u);
    const int i1 = enc_slot(slots, 1u), i2 = enc_slot(slots, 2u), i3 = enc_slot(slots, 3u);
    if (i1 < 0 || i2 < 0 || i3 < 0) {
        if (s_stats) __atomic_fetch_add(&s_fb[1], 1, __ATOMIC_RELAXED);
        return 0;
    }
    Enc k;
    k.O = O; k.n2 = n2; k.scale = gpr[29]; k.bias = gpr[28];
    k.U1 = word_at(ls, S + 16u + 4u * (uint32_t)i1) & LSQ;
    k.U2 = word_at(ls, S + 16u + 4u * (uint32_t)i2) & LSQ;
    k.U3 = word_at(ls, S + 16u + 4u * (uint32_t)i3) & LSQ;

    Span s[6]; int ns = 0;
    s[ns++] = (Span){ O & LSQ, ENC_OUT_QUADS(O, n2), 1 };
    s[ns++] = (Span){ S + 0x10u, S + 0x50u, 0 };
    s[ns++] = (Span){ S + 0x170u, S + 0x180u, 0 };
    s[ns++] = (Span){ k.U1, k.U1 + 16u * (n2 + 4u), 0 };
    s[ns++] = (Span){ k.U2, k.U2 + 16u * (n2 + 4u), 0 };
    s[ns++] = (Span){ k.U3, k.U3 + 16u * (n2 + 4u), 0 };
    const Span m[2] = { s[0], { 0x4000u, 0xF6B0u, 0 } };
    if (!spans_ok(s, ns) || !spans_ok(m, 2)) {
        if (s_stats) __atomic_fetch_add(&s_fb[1], 1, __ATOMIC_RELAXED);
        return 0;
    }

    if (q_eq(k.scale, k_enc_scale[0], k_enc_scale[1], k_enc_scale[2], k_enc_scale[3]) &&
        q_eq(k.bias, k_enc_bias[0], k_enc_bias[1], k_enc_bias[2], k_enc_bias[3])) {
        const float32x4_t scale = vreinterpretq_f32_u32(vld1q_u32(k.scale._u32));
        const float32x4_t bias  = vreinterpretq_f32_u32(vld1q_u32(k.bias._u32));
        const float32x4_t s31   = vdupq_n_f32(0x1p31f);
        const uint8_t* p1 = ls + k.U1;
        const uint8_t* p2 = ls + k.U2;
        const uint8_t* p3 = ls + k.U3;
        uint8_t* out = ls + k.O;
        for (uint32_t v = 0; v < n2; v++, p1 += 16, p2 += 16, p3 += 16, out += 20) {
            const uint32x4_t nu = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p2)));
            const uint32x4_t tu = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p3)));
            if (SPR_UNLIKELY(has_exp255_xyz(nu) || has_exp255_xyz(tu))) {
                enc_exact(ls, &k, v, v + 1u, csr);
                continue;
            }
            const uint32_t n = enc_pack_neon(vreinterpretq_f32_u32(nu), scale, bias, s31);
            const uint32_t t = enc_pack_neon(vreinterpretq_f32_u32(tu), scale, bias, s31);
            /* Copy 12 big-endian position bytes as-is, then write big-endian n and t */
            memcpy(out, p1, 12);
            const uint32_t nbe = __builtin_bswap32(n);
            const uint32_t tbe = __builtin_bswap32(t);
            memcpy(out + 12, &nbe, 4);
            memcpy(out + 16, &tbe, 4);
        }
    } else {
        enc_exact(ls, &k, 0u, n2, csr);
    }
    enc_tail(ls, &k, csr);
    return 1;
}

/* ================================================================== 0x0C7B8: index decompression */
static uint64_t idx_tab_hash(const uint8_t* p)
{
    uint64_t h = 0x9E3779B97F4A7C15ull;
    for (uint32_t i = 0; i < IDX_TAB_HI - IDX_TAB_LO; i += 8u) {
        uint64_t w; memcpy(&w, p + i, 8);
        h = (h ^ w) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 29;
    }
    return h;
}

static int idx_tables_ok(const uint8_t* ls)
{
    const uint8_t* p = ls + IDX_TAB_LO;
    if (__builtin_expect(__atomic_load_n(&g_idx_tab_ok, __ATOMIC_ACQUIRE) == 1, 1))
        return memcmp(p, g_idx_tab, sizeof g_idx_tab) == 0;
    if (idx_tab_hash(p) != IDX_TAB_HASH) return 0;
    int z = 0;                          /* one thread fills the copy (0 -> 2 -> 1); the others go by the hash */
    if (__atomic_compare_exchange_n(&g_idx_tab_ok, &z, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        memcpy(g_idx_tab, p, sizeof g_idx_tab);
        __atomic_store_n(&g_idx_tab_ok, 1, __ATOMIC_RELEASE);
    }
    return 1;
}

static inline int idx_disjoint(uint32_t alo, uint32_t ahi, uint32_t blo, uint32_t bhi)
{
    return ahi <= blo || bhi <= alo;
}

static int edge_idx(u128* const gpr, uint8_t* ls)
{
    const uint32_t S = gpr[3]._u32[0], B = gpr[4]._u32[0], sp = gpr[1]._u32[0];
    /* B > LS - 16, not B + 16 > LS: B near 4 GB wrapped past the old test and the stores at ls + B went outside LS */
    if ((S & 15u) || (B & 15u) || (sp & 15u) || sp >= SPU_LS_SIZE ||
        S > SPU_LS_SIZE - 0x1B0u || B > SPU_LS_SIZE - 16u) {
        if (s_stats) __atomic_fetch_add(&s_fb[2], 1, __ATOMIC_RELAXED);
        return 0;
    }
    const uint32_t T = (uint32_t)((int32_t)(int16_t)ls_rd16(ls, S + 0x1A0u) * (int32_t)(int16_t)0xAAAB) & 0xFFFFu;
    const uint32_t N0 = ls_rd16(ls, B), bias = ls_rd16(ls, B + 2u), L = ls_rd16(ls, B + 4u), c = ls[B + 6u];
    if (!T || !L || c > 15u || (c && !N0) || N0 > 8192u || L > IDX_MAXL || T > IDX_MAXT) {
        if (s_stats) __atomic_fetch_add(&s_fb[2], 1, __ATOMIC_RELAXED);
        return 0;
    }
    const uint32_t CB = (2u * T + 7u) >> 3;
    const uint32_t BS = B + 8u + L + CB, OUT = B + ((8u + L + CB + 15u) & ~15u);
    const uint32_t nb = (N0 + 31u) >> 5;
    const uint32_t LIST = B + ((6u * T + 15u) & ~15u), it = (8u * L + 15u) >> 4, nl = 16u * it;
    const uint32_t CODES = LIST + 32u * it, q3 = (CB + 15u) >> 4, CSRC = B + 8u + L;
    const uint32_t G = (T + 7u) >> 3, END = B + 48u * G;
    const uint32_t v_end = OUT + 64u * nb;
    if (v_end + 64u > SPU_LS_SIZE || BS + 4u * c * nb + 32u > SPU_LS_SIZE ||
        CODES + 16u * q3 + 64u > SPU_LS_SIZE || END > SPU_LS_SIZE) {
        if (s_stats) __atomic_fetch_add(&s_fb[2], 1, __ATOMIC_RELAXED);
        return 0;
    }
    {
        const uint32_t whi = v_end > CODES + 16u * q3 ? v_end : CODES + 16u * q3;
        const uint32_t wend = whi > END ? whi : END;
        if (!idx_disjoint(B, wend, S + 0x50u, S + 0x60u) || !idx_disjoint(B, wend, S + 0x1A0u, S + 0x1B0u) ||
            !idx_disjoint(B, wend, 0x4000u, 0xF6B0u) || !idx_disjoint(B, wend, sp >= 0x400u ? sp - 0x400u : 0u, sp + 0x40u)) {
            if (s_stats) __atomic_fetch_add(&s_fb[2], 1, __ATOMIC_RELAXED);
            return 0;
        }
    }
    if (!idx_tables_ok(ls)) {
        if (s_stats) __atomic_fetch_add(&s_fb[2], 1, __ATOMIC_RELAXED);
        return 0;
    }
    uint32_t nflag = 0;
    for (uint32_t i = 0; i < 2u * it; i++)
        nflag += (uint32_t)__builtin_popcount(ls[B + 8u + i]);
    if (!idx_disjoint(OUT, OUT + 2u * nflag + 48u, LIST, LIST + 2u * nl) ||
        !idx_disjoint(B, B + 8u + 2u * it + 16u, LIST, LIST + 2u * nl) ||
        !idx_disjoint(CSRC & ~15u, ((CSRC + 16u * q3) & ~15u) + 32u, CODES, CODES + 16u * q3) ||
        LIST + 48u * G + 64u > SPU_LS_SIZE || OUT + 2u * nflag + 64u > SPU_LS_SIZE) {
        if (s_stats) __atomic_fetch_add(&s_fb[2], 1, __ATOMIC_RELAXED);
        return 0;
    }

    static _Thread_local uint16_t* buf;
    if (SPR_UNLIKELY(!buf)) {
        if (posix_memalign((void**)&buf, 64, IDX_BUF_BYTES) != 0) buf = NULL;
        if (!buf) { if (s_stats) __atomic_fetch_add(&s_fb[2], 1, __ATOMIC_RELAXED); return 0; }
    }
    uint16_t* const V = buf;
    uint16_t* const E = buf + IDX_MAXV;

    /* Loop 1: unpack c-bit values + NEON 8-wide u16 delta decode */
    const uint32_t nv = 32u * nb;
    if (c) {
        const uint32_t sh = 64u - c;
        for (uint32_t i = 0; i < nv; i++) {
            const uint32_t bit = i * c;
            uint64_t w; memcpy(&w, ls + BS + (bit >> 3), 8);
            V[i] = (uint16_t)((__builtin_bswap64(w) << (bit & 7u)) >> sh);
        }
    } else {
        const uint32_t nz = 8u * ((N0 + 7u) >> 3);
        memset(V, 0, 2u * nz);
        for (uint32_t i = nz; i < nv; i += 8u)
            vst1q_u16(V + i, vreinterpretq_u16_u8(vrev16q_u8(vld1q_u8(ls + OUT + 2u * i))));
    }
    {
        const uint16x8_t bv = vdupq_n_u16((uint16_t)bias);
        uint16x8_t prev = vdupq_n_u16(0u);
        for (uint32_t q = 0; q < 4u * nb; q++) {
            prev = vaddq_u16(vsubq_u16(vld1q_u16(V + 8u * q), bv), prev);
            vst1q_u16(V + 8u * q, prev);
            vst1q_u8(ls + OUT + 16u * q, vrev16q_u8(vreinterpretq_u8_u16(prev)));
        }
    }
    for (uint32_t i = nv; i < nflag + 8u; i++) V[i] = (uint16_t)ls_rd16(ls, OUT + 2u * i);

    /* Loop 2: 8 entries per flag byte via NEON vqtbl1q_u8 + vbslq_u16 */
    {
        uint32_t k = 0, ctr = 0;
        for (uint32_t i = 0; i < 2u * it; i++) {
            const uint32_t m = ls[B + 8u + i];
            const uint8x16_t vbytes = vld1q_u8((const uint8_t*)(V + k));
            const uint16x8_t vv = vreinterpretq_u16_u8(vqtbl1q_u8(vbytes, vld1q_u8(k_idx_shuf[m])));
            const uint16x8_t cc = vaddq_u16(vdupq_n_u16((uint16_t)ctr), vld1q_u16(k_idx_cofs[m]));
            const uint16x8_t o = vbslq_u16(vld1q_u16(k_idx_sel[m]), vv, cc);
            vst1q_u16(E + 8u * i, o);
            vst1q_u8(ls + LIST + 16u * i, vrev16q_u8(vreinterpretq_u8_u16(o)));
            const uint32_t p = (uint32_t)__builtin_popcount(m);
            k += p; ctr += 8u - p;
        }
    }

    /* Loop 3: copy 2-bit triangle codes */
    memcpy(ls + CODES, ls + CSRC, 16u * q3);

    /* Loop 4: 2 triangles per nibble via NEON vqtbl2q_u8 */
    {
        uint16_t* const C = E + IDX_MAXE;
        uint32_t need = 8u * G;
        for (uint32_t g = 0; g < G; g++) {
            const uint32_t cw = ls_rd16(ls, CODES + 2u * g);
            C[g] = (uint16_t)cw;
            need += 2u * (uint32_t)__builtin_popcount(cw & (cw >> 1) & 0x5555u);
        }
        for (uint32_t e = nl; e < need; e++) E[e] = (uint16_t)ls_rd16(ls, LIST + 2u * e);

        uint8x16_t prev = vdupq_n_u8(0u);
        uint32_t pos = 0;
        uint8_t* o = ls + B;
        for (uint32_t g = 0; g < G; g++) {
            const uint32_t cw = C[g];
            for (int h = 12; h >= 0; h -= 4, o += 12) {
                const uint32_t nib = (cw >> h) & 15u;
                uint8x16x2_t tbl;
                tbl.val[0] = prev;
                tbl.val[1] = vld1q_u8((const uint8_t*)(E + pos));
                prev = vqtbl2q_u8(tbl, vld1q_u8(k_idx_pair_tbl[nib]));
                const uint8x16_t be = vrev16q_u8(prev);
                /* Store 12 bytes (6x u16 = 2 triangles) */
                vst1_u8(o, vget_low_u8(be));
                uint32_t hi4 = vgetq_lane_u32(vreinterpretq_u32_u8(be), 2);
                memcpy(o + 8, &hi4, 4);
                pos += k_idx_take[nib];
            }
        }
    }

    ls_w32(ls, S + 0x58u, END);
    gpr[3] = V4(S, 0u, 0u, 0u);         /* as the region leaves it (its exit writes the scalar r3 back as one word) */
    return 1;
}

/* ================================================================== 0x0A3C8: culling vertex transform */
/* Fast range guard: if |M|, |vpScale|, |vpOffset| < 2^30 (0x4E800000), |X,Y,Z| < 2^30,
 * and exp(w) in [96..160] (2^-31 <= |w| <= 2^33), then every intermediate is strictly < 2^125 < FLT_MAX:
 * mathematically guaranteed zero overflow, zero exp-255, and 1 <= exp(w) <= 251. */
#define XFORM_SAFE_LIM2 (0x4E800000u << 1)
static inline int xform_q_unsafe(Q v)
{
    for (int i = 0; i < 4; i++)
        if ((v._u32[i] << 1) >= XFORM_SAFE_LIM2) return 1;
    return 0;
}

static inline int xform_q_exp255(Q v)
{
    for (int i = 0; i < 4; i++)
        if ((v._u32[i] << 1) >= 0xFF000000u) return 1;
    return 0;
}

static __attribute__((cold, noinline)) void xform_quad_exact(
    uint32x4_t v0, uint32x4_t v1, uint32x4_t v2, uint32x4_t v3,
    const Q M[4], Q vpMin, Q vpMax, Q vpScale, Q vpOffset,
    uint8_t* dst, uint32_t csr)
{
    spr_csr(csr);
    Q qv[4];
    vst1q_u32(qv[0]._u32, v0); vst1q_u32(qv[1]._u32, v1);
    vst1q_u32(qv[2]._u32, v2); vst1q_u32(qv[3]._u32, v3);
    const Q X = V4(qv[0]._u32[0], qv[1]._u32[0], qv[2]._u32[0], qv[3]._u32[0]);
    const Q Y = V4(qv[0]._u32[1], qv[1]._u32[1], qv[2]._u32[1], qv[3]._u32[1]);
    const Q Z = V4(qv[0]._u32[2], qv[1]._u32[2], qv[2]._u32[2], qv[3]._u32[2]);

    const Q cx = spu_fma(Z, splat4(M[0]._u32[2]), spu_fma(Y, splat4(M[0]._u32[1]), spu_fma(X, splat4(M[0]._u32[0]), splat4(M[0]._u32[3]))));
    const Q cy = spu_fma(Z, splat4(M[1]._u32[2]), spu_fma(Y, splat4(M[1]._u32[1]), spu_fma(X, splat4(M[1]._u32[0]), splat4(M[1]._u32[3]))));
    const Q cz = spu_fma(Z, splat4(M[2]._u32[2]), spu_fma(Y, splat4(M[2]._u32[1]), spu_fma(X, splat4(M[2]._u32[0]), splat4(M[2]._u32[3]))));
    const Q w  = spu_fma(Z, splat4(M[3]._u32[2]), spu_fma(Y, splat4(M[3]._u32[1]), spu_fma(X, splat4(M[3]._u32[0]), splat4(M[3]._u32[3]))));

    const Q est  = spu_frest(w);
    const Q r10  = spu_fi(w, est);
    const Q invW = spu_fma(spu_fnms(r10, w, splat4(F1)), r10, r10);
    const Q sgnW = spu_and(w, splat4(0x80000000u));
    const Q nx   = spu_xor(sgnW, spu_fm(cx, invW));
    const Q ny   = spu_xor(sgnW, spu_fm(cy, invW));
    const Q nz   = spu_xor(sgnW, spu_fm(cz, invW));
    const Q sx   = spu_fma(nx, splat4(vpScale._u32[0]), splat4(vpOffset._u32[0]));
    const Q sy   = spu_fma(ny, splat4(vpScale._u32[1]), splat4(vpOffset._u32[1]));
    const Q sz   = spu_fma(nz, splat4(vpScale._u32[2]), splat4(vpOffset._u32[2]));

    const Q c7 = spu_fcgt(sx, splat4(vpMax._u32[0]));
    const Q c6 = spu_fcgt(splat4(vpMin._u32[0]), sx);
    const Q c5 = spu_fcgt(sy, splat4(vpMax._u32[1]));
    const Q c4 = spu_fcgt(splat4(vpMin._u32[1]), sy);
    const Q c3 = spu_fcgt(sz, splat4(vpMax._u32[2]));
    const Q c2 = spu_fcgt(splat4(vpMin._u32[2]), sz);
    const Q c1 = spu_fcgt(w,  splat4(0u));

    for (int k = 0; k < 4; k++) {
        const uint32_t m =
            (c7._u32[k] & 0x80u) | (c6._u32[k] & 0x40u) |
            (c5._u32[k] & 0x20u) | (c4._u32[k] & 0x10u) |
            (c3._u32[k] & 0x08u) | (c2._u32[k] & 0x04u) |
            (c1._u32[k] & 0x02u);
        const uint32_t out_arr[4] = { sx._u32[k], sy._u32[k], m, 0u };
        vst1q_u8(dst + 16 * k, vrev32q_u8(vreinterpretq_u8_u32(vld1q_u32(out_arr))));
    }
    spr_csr(SPR_CSR_RZ);
}

/* Pure leaf NEON loop (0 calls, 0 stack spills): transforms quads until all done or
 * a quad hits the rare range guard, returning the number of quads completed. */
static __attribute__((noinline)) uint32_t xform_loop_fast(
    const uint8_t* src, uint8_t* dst, uint32_t numQuads,
    const Q M[4], const Q* vpMin, const Q* vpMax, const Q* vpScale, const Q* vpOffset)
{
    const float32x4_t m0  = vreinterpretq_f32_u32(vld1q_u32(M[0]._u32));
    const float32x4_t m1  = vreinterpretq_f32_u32(vld1q_u32(M[1]._u32));
    const float32x4_t m2  = vreinterpretq_f32_u32(vld1q_u32(M[2]._u32));
    const float32x4_t m3  = vreinterpretq_f32_u32(vld1q_u32(M[3]._u32));
    const float32x4_t vsc = vreinterpretq_f32_u32(vld1q_u32(vpScale->_u32));
    const float32x4_t vof = vreinterpretq_f32_u32(vld1q_u32(vpOffset->_u32));
    const float32x4_t vmn = vreinterpretq_f32_u32(vld1q_u32(vpMin->_u32));
    const float32x4_t vmx = vreinterpretq_f32_u32(vld1q_u32(vpMax->_u32));
    const float32x4_t one_f  = vdupq_n_f32(1.0f);
    const float32x4_t zero_f = vdupq_n_f32(0.0f);
    const uint32x4_t  zero_u = vdupq_n_u32(0u);

    for (uint32_t q = 0; q < numQuads; q++, src += 64, dst += 64) {
        const uint32x4_t v0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src +  0)));
        const uint32x4_t v1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + 16)));
        const uint32x4_t v2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + 32)));
        const uint32x4_t v3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + 48)));

        const uint32x4_t t01_lo = vzip1q_u32(v0, v1);
        const uint32x4_t t23_lo = vzip1q_u32(v2, v3);
        const uint32x4_t t01_hi = vzip2q_u32(v0, v1);
        const uint32x4_t t23_hi = vzip2q_u32(v2, v3);
        const uint32x4_t Xu = vreinterpretq_u32_u64(vzip1q_u64(vreinterpretq_u64_u32(t01_lo), vreinterpretq_u64_u32(t23_lo)));
        const uint32x4_t Yu = vreinterpretq_u32_u64(vzip2q_u64(vreinterpretq_u64_u32(t01_lo), vreinterpretq_u64_u32(t23_lo)));
        const uint32x4_t Zu = vreinterpretq_u32_u64(vzip1q_u64(vreinterpretq_u64_u32(t01_hi), vreinterpretq_u64_u32(t23_hi)));
        const float32x4_t X = vreinterpretq_f32_u32(Xu);
        const float32x4_t Y = vreinterpretq_f32_u32(Yu);
        const float32x4_t Z = vreinterpretq_f32_u32(Zu);

        const float32x4_t w  = vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(vdupq_laneq_f32(m3, 3), X, m3, 0), Y, m3, 1), Z, m3, 2);
        const uint32x4_t  wu = vreinterpretq_u32_f32(w);
        const uint32x4_t  we = vandq_u32(vshrq_n_u32(wu, 23), vdupq_n_u32(0xFFu));
        const uint32x4_t  in_max = vmaxq_u32(vmaxq_u32(vshlq_n_u32(Xu, 1), vshlq_n_u32(Yu, 1)), vshlq_n_u32(Zu, 1));
        const uint32x4_t  bad_v  = vorrq_u32(vcgeq_u32(in_max, vdupq_n_u32(XFORM_SAFE_LIM2)),
                                             vcgeq_u32(vsubq_u32(we, vdupq_n_u32(96u)), vdupq_n_u32(65u)));
        if (SPR_UNLIKELY(vmaxvq_u32(bad_v) != 0u))
            return q;

        const float32x4_t cx = vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(vdupq_laneq_f32(m0, 3), X, m0, 0), Y, m0, 1), Z, m0, 2);
        const float32x4_t cy = vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(vdupq_laneq_f32(m1, 3), X, m1, 0), Y, m1, 1), Z, m1, 2);
        const float32x4_t cz = vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(vdupq_laneq_f32(m2, 3), X, m2, 0), Y, m2, 1), Z, m2, 2);

        const float32x4_t r10  = frest_fi4_neon(wu);
        const float32x4_t invW = vfmaq_f32(r10, vfmsq_f32(one_f, r10, w), r10);
        const uint32x4_t  sgnW = vandq_u32(wu, vdupq_n_u32(0x80000000u));
        const float32x4_t nx   = vreinterpretq_f32_u32(veorq_u32(sgnW, vreinterpretq_u32_f32(vmulq_f32(cx, invW))));
        const float32x4_t ny   = vreinterpretq_f32_u32(veorq_u32(sgnW, vreinterpretq_u32_f32(vmulq_f32(cy, invW))));
        const float32x4_t nz   = vreinterpretq_f32_u32(veorq_u32(sgnW, vreinterpretq_u32_f32(vmulq_f32(cz, invW))));

        const float32x4_t sx   = vfmaq_laneq_f32(vdupq_laneq_f32(vof, 0), nx, vsc, 0);
        const float32x4_t sy   = vfmaq_laneq_f32(vdupq_laneq_f32(vof, 1), ny, vsc, 1);
        const float32x4_t sz   = vfmaq_laneq_f32(vdupq_laneq_f32(vof, 2), nz, vsc, 2);

        const uint32x4_t sxr = vreinterpretq_u32_f32(sx);
        const uint32x4_t syr = vreinterpretq_u32_f32(sy);
        const uint32x4_t sxu = vbicq_u32(sxr, vceqzq_u32(vshlq_n_u32(sxr, 1)));
        const uint32x4_t syu = vbicq_u32(syr, vceqzq_u32(vshlq_n_u32(syr, 1)));

        /* Pack 7 clip bits (bits 7..1) with ZERO constant registers: cmp is -1/0, so (m+m)-cmp == (m<<1)|bit */
        uint32x4_t m = vsubq_u32(zero_u, vcgtq_f32(sx, vdupq_laneq_f32(vmx, 0)));
        m = vsubq_u32(vaddq_u32(m, m), vcgtq_f32(vdupq_laneq_f32(vmn, 0), sx));
        m = vsubq_u32(vaddq_u32(m, m), vcgtq_f32(sy, vdupq_laneq_f32(vmx, 1)));
        m = vsubq_u32(vaddq_u32(m, m), vcgtq_f32(vdupq_laneq_f32(vmn, 1), sy));
        m = vsubq_u32(vaddq_u32(m, m), vcgtq_f32(sz, vdupq_laneq_f32(vmx, 2)));
        m = vsubq_u32(vaddq_u32(m, m), vcgtq_f32(vdupq_laneq_f32(vmn, 2), sz));
        m = vsubq_u32(vaddq_u32(m, m), vcgtq_f32(w,  zero_f));
        m = vaddq_u32(m, m);

        const uint32x4_t xy01 = vzip1q_u32(sxu, syu);
        const uint32x4_t xy23 = vzip2q_u32(sxu, syu);
        const uint32x4_t mz01 = vzip1q_u32(m, zero_u);
        const uint32x4_t mz23 = vzip2q_u32(m, zero_u);
        const uint64x2_t o0 = vzip1q_u64(vreinterpretq_u64_u32(xy01), vreinterpretq_u64_u32(mz01));
        const uint64x2_t o1 = vzip2q_u64(vreinterpretq_u64_u32(xy01), vreinterpretq_u64_u32(mz01));
        const uint64x2_t o2 = vzip1q_u64(vreinterpretq_u64_u32(xy23), vreinterpretq_u64_u32(mz23));
        const uint64x2_t o3 = vzip2q_u64(vreinterpretq_u64_u32(xy23), vreinterpretq_u64_u32(mz23));
        vst1q_u8(dst +  0, vrev32q_u8(vreinterpretq_u8_u64(o0)));
        vst1q_u8(dst + 16, vrev32q_u8(vreinterpretq_u8_u64(o1)));
        vst1q_u8(dst + 32, vrev32q_u8(vreinterpretq_u8_u64(o2)));
        vst1q_u8(dst + 48, vrev32q_u8(vreinterpretq_u8_u64(o3)));
    }
    return numQuads;
}

static int edge_xform(u128* const gpr, uint8_t* ls, uint32_t csr)
{
    const uint32_t S = gpr[3]._u32[0], sp = gpr[1]._u32[0];
    if ((sp & 15u) || sp < 0x400u || sp > SPU_LS_SIZE - 0x20u ||
        (S & 15u) || S > SPU_LS_SIZE - 0x150u) {
        if (s_stats) __atomic_fetch_add(&s_fb[3], 1, __ATOMIC_RELAXED);
        return 0;
    }
    if (!q_eq(lq(ls, 0xE770u), 0u, 0u, 0u, F1) ||
        !q_eq(lq(ls, 0xE990u), 0x80808004u, 0x05060707u, 0x80808080u, 0x80808080u)) {
        if (s_stats) __atomic_fetch_add(&s_fb[3], 1, __ATOMIC_RELAXED);
        return 0;
    }
    const uint32_t numVerts = ls_rd16(ls, S + 8u);
    const uint32_t numQuads = (numVerts + 3u) >> 2;
    if (!numQuads) {
        if (s_stats) __atomic_fetch_add(&s_fb[3], 1, __ATOMIC_RELAXED);
        return 0;
    }
    const uint32_t posIdx = ls[S] & 15u;
    const uint32_t inPtr  = word_at(ls, S + 0x5Cu);
    const uint32_t outPtr = word_at(ls, S + 0x10u + 4u * posIdx);
    const uint32_t bytes  = numQuads * 64u;
    if ((inPtr & 15u) || (outPtr & 15u) ||
        !ls_fits(inPtr, bytes) || !ls_fits(outPtr, bytes)) {
        if (s_stats) __atomic_fetch_add(&s_fb[3], 1, __ATOMIC_RELAXED);
        return 0;
    }
    /* Disjointness: stack write [sp-0x30, sp] and outPtr write [outPtr, outPtr+bytes].
     * In-place (outPtr == inPtr) is the common Edge case and is handled safely per quad. */
    if (!idx_disjoint(sp - 0x30u, sp, S, S + 0x150u) ||
        !idx_disjoint(sp - 0x30u, sp, inPtr, inPtr + bytes) ||
        !idx_disjoint(sp - 0x30u, sp, outPtr, outPtr + bytes) ||
        !idx_disjoint(sp - 0x30u, sp, 0x4000u, 0xF6B0u) ||
        !idx_disjoint(outPtr, outPtr + bytes, S, S + 0x150u) ||
        !idx_disjoint(outPtr, outPtr + bytes, 0x4000u, 0xF6B0u) ||
        (outPtr != inPtr && !idx_disjoint(outPtr, outPtr + bytes, inPtr, inPtr + bytes))) {
        if (s_stats) __atomic_fetch_add(&s_fb[3], 1, __ATOMIC_RELAXED);
        return 0;
    }

    /* Stack frame side effect matching 0x0A3C8 prologue */
    sq(ls, sp - 0x10u, gpr[80]);
    sq(ls, sp - 0x30u, gpr[1]);

    /* Exact matrix multiply M = m_vp * m_ltw and viewport bounds (once per batch) */
    const Q vp0 = lq(ls, S + 0xF0u),  vp1 = lq(ls, S + 0x100u);
    const Q vp2 = lq(ls, S + 0x110u), vp3 = lq(ls, S + 0x120u);
    const Q ltw0 = lq(ls, S + 0xB0u), ltw1 = lq(ls, S + 0xC0u), ltw2 = lq(ls, S + 0xD0u);
    const Q row3 = V4(0u, 0u, 0u, F1);
    const Q vp_rows[4] = { vp0, vp1, vp2, vp3 };
    Q M[4];
    for (int r = 0; r < 4; r++) {
        Q t = spu_fm(splat4(vp_rows[r]._u32[0]), ltw0);
        t = spu_fma(splat4(vp_rows[r]._u32[1]), ltw1, t);
        t = spu_fma(splat4(vp_rows[r]._u32[2]), ltw2, t);
        M[r] = spu_fma(splat4(vp_rows[r]._u32[3]), row3, t);
    }
    const Q r6 = lq(ls, S + 0xE0u);
    const uint32_t scisLeft   = r6._u32[0] >> 16;
    const uint32_t scisTop    = r6._u32[0] & 0xFFFFu;
    const uint32_t scisRight  = (scisLeft + (r6._u32[1] >> 16)) & 0xFFFFu;
    const uint32_t scisBottom = (scisTop  + (r6._u32[1] & 0xFFFFu)) & 0xFFFFu;
    const Q r25 = spu_cuflt(V4(scisLeft, scisTop, scisRight, scisBottom), 155);
    const Q zgt = spu_fcgt(splat4(r6._u32[2]), splat4(r6._u32[3]));
    const uint32_t zmin = zgt._u32[0] ? r6._u32[3] : r6._u32[2];
    const uint32_t zmax = zgt._u32[0] ? r6._u32[2] : r6._u32[3];
    const Q vpMin    = V4(r25._u32[0], r25._u32[1], zmin, 0u);
    const Q vpMax    = V4(r25._u32[2], r25._u32[3], zmax, 0u);
    const Q vpScale  = lq(ls, S + 0x130u);
    const Q vpOffset = lq(ls, S + 0x140u);

    const int force_exact = xform_q_unsafe(M[0]) | xform_q_unsafe(M[1]) | xform_q_unsafe(M[2]) | xform_q_unsafe(M[3]) |
                            xform_q_unsafe(vpScale) | xform_q_unsafe(vpOffset) |
                            xform_q_exp255(vpMin) | xform_q_exp255(vpMax);

    if (SPR_UNLIKELY(force_exact)) {
        const uint8_t* src = ls + inPtr;
        uint8_t*       dst = ls + outPtr;
        for (uint32_t q = 0; q < numQuads; q++, src += 64, dst += 64) {
            const uint32x4_t v0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src +  0)));
            const uint32x4_t v1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + 16)));
            const uint32x4_t v2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + 32)));
            const uint32x4_t v3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + 48)));
            xform_quad_exact(v0, v1, v2, v3, M, vpMin, vpMax, vpScale, vpOffset, dst, csr);
        }
    } else {
        uint32_t q = 0;
        while (q < numQuads) {
            q += xform_loop_fast(ls + inPtr + q * 64u, ls + outPtr + q * 64u,
                                 numQuads - q, M, &vpMin, &vpMax, &vpScale, &vpOffset);
            if (SPR_UNLIKELY(q < numQuads)) {
                const uint8_t* src = ls + inPtr + q * 64u;
                uint8_t*       dst = ls + outPtr + q * 64u;
                const uint32x4_t v0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src +  0)));
                const uint32x4_t v1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + 16)));
                const uint32x4_t v2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + 32)));
                const uint32x4_t v3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + 48)));
                xform_quad_exact(v0, v1, v2, v3, M, vpMin, vpMax, vpScale, vpOffset, dst, csr);
                q++;
            }
        }
    }

    /* Live-out registers matching jobmod_d0d15ec83992_ea2a0_region_0A3C8_body */
    gpr[75] = splat4(vpOffset._u32[0]);
    gpr[76] = splat4(vpScale._u32[0]);
    gpr[77] = V4(0x04050607u, 0x14151617u, 0x00010203u, 0x10111213u);
    gpr[78] = splat4(F1);
    gpr[79] = V4(0x08090A0Bu, 0x18191A1Bu, 0x08090A0Bu, 0x18191A1Bu);
    return 1;
}

/* ================================================================== 0x0D0A8: vertex skinning */
static inline float32x4_t skin_ld(const uint8_t* p)
{
    return vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(p)));
}

static inline void skin_st(uint8_t* p, float32x4_t v)
{
    vst1q_u8(p, vrev32q_u8(vreinterpretq_u8_f32(v)));
}

static inline float32x4_t skin_canon(float32x4_t f)
{
    const uint32x4_t u = vreinterpretq_u32_f32(f);
    return vreinterpretq_f32_u32(vbicq_u32(u, vceqzq_u32(vshlq_n_u32(u, 1))));
}

/* {x, y, z, w} -> {y, z, x, w} */
static inline float32x4_t skin_yzx(float32x4_t v)
{
    static const uint8_t k_yzx[16] = { 4, 5, 6, 7, 8, 9, 10, 11, 0, 1, 2, 3, 12, 13, 14, 15 };
    return vreinterpretq_f32_u8(vqtbl1q_u8(vreinterpretq_u8_f32(v), vld1q_u8(k_yzx)));
}

/* {x, y, z, w} -> {z, x, y, w} */
static inline float32x4_t skin_zxy(float32x4_t v)
{
    static const uint8_t k_zxy[16] = { 8, 9, 10, 11, 0, 1, 2, 3, 4, 5, 6, 7, 12, 13, 14, 15 };
    return vreinterpretq_f32_u8(vqtbl1q_u8(vreinterpretq_u8_f32(v), vld1q_u8(k_zxy)));
}

static inline int skin_vec_unsafe(float32x4_t v)
{
    return vmaxvq_u32(vshlq_n_u32(vreinterpretq_u32_f32(v), 1)) >= XFORM_SAFE_LIM2;
}

static inline Q skin_f_to_q(float32x4_t v) { Q q; vst1q_u32(q._u32, vreinterpretq_u32_f32(v)); return q; }
static inline float32x4_t skin_q_to_f(Q q) { return vreinterpretq_f32_u32(vld1q_u32(q._u32)); }

static inline Q skin_yzx_q(Q v) { return V4(v._u32[1], v._u32[2], v._u32[0], v._u32[3]); }
static inline Q skin_zxy_q(Q v) { return V4(v._u32[2], v._u32[0], v._u32[1], v._u32[3]); }

/* Convert bone matrices in-place to Edge diagonal-swizzled 3x4 format (48B/bone):
 *   d0 = { m00, m11, m22, tx }
 *   d1 = { m01, m12, m20, ty }
 *   d2 = { m02, m10, m21, tz }
 * Returns 1 if all matrix entries are within XFORM_SAFE_LIM2 (< 2^30), else 0. */
static int skin_convert_and_check_mats(uint8_t* mbase, uint32_t matCount, uint32_t matFmt)
{
    uint32x4_t maxm = vdupq_n_u32(0u);
    if (matFmt == 0u || matFmt == 1u) {
        const uint32_t stride = (matFmt == 0u) ? 48u : 64u;
        const uint8_t* src = mbase;
        uint8_t*       dst = mbase;
        for (uint32_t i = 0; i < matCount; i++, src += stride, dst += 48) {
            const uint32x4_t r0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src +  0)));
            const uint32x4_t r1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + 16)));
            const uint32x4_t r2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + 32)));
            maxm = vmaxq_u32(maxm, vmaxq_u32(vshlq_n_u32(r0, 1), vmaxq_u32(vshlq_n_u32(r1, 1), vshlq_n_u32(r2, 1))));
            uint32_t a[4], b[4], c[4];
            vst1q_u32(a, r0); vst1q_u32(b, r1); vst1q_u32(c, r2);
            const uint32_t d0[4] = { a[0], b[1], c[2], a[3] };
            const uint32_t d1[4] = { a[1], b[2], c[0], b[3] };
            const uint32_t d2[4] = { a[2], b[0], c[1], c[3] };
            vst1q_u8(dst +  0, vrev32q_u8(vreinterpretq_u8_u32(vld1q_u32(d0))));
            vst1q_u8(dst + 16, vrev32q_u8(vreinterpretq_u8_u32(vld1q_u32(d1))));
            vst1q_u8(dst + 32, vrev32q_u8(vreinterpretq_u8_u32(vld1q_u32(d2))));
        }
    } else if (matFmt == 2u) {
        const uint8_t* src = mbase;
        uint8_t*       dst = mbase;
        for (uint32_t i = 0; i < matCount; i++, src += 64, dst += 48) {
            const uint32x4_t c0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src +  0)));
            const uint32x4_t c1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + 16)));
            const uint32x4_t c2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + 32)));
            const uint32x4_t c3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + 48)));
            maxm = vmaxq_u32(maxm, vmaxq_u32(vmaxq_u32(vshlq_n_u32(c0, 1), vshlq_n_u32(c1, 1)),
                                             vmaxq_u32(vshlq_n_u32(c2, 1), vshlq_n_u32(c3, 1))));
            uint32_t a[4], b[4], c[4], t[4];
            vst1q_u32(a, c0); vst1q_u32(b, c1); vst1q_u32(c, c2); vst1q_u32(t, c3);
            const uint32_t d0[4] = { a[0], b[1], c[2], t[0] };
            const uint32_t d1[4] = { b[0], c[1], a[2], t[1] };
            const uint32_t d2[4] = { c[0], a[1], b[2], t[2] };
            vst1q_u8(dst +  0, vrev32q_u8(vreinterpretq_u8_u32(vld1q_u32(d0))));
            vst1q_u8(dst + 16, vrev32q_u8(vreinterpretq_u8_u32(vld1q_u32(d1))));
            vst1q_u8(dst + 32, vrev32q_u8(vreinterpretq_u8_u32(vld1q_u32(d2))));
        }
    } else {
        const uint8_t* src = mbase;
        for (uint32_t i = 0; i < matCount; i++, src += 48) {
            const uint32x4_t d0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src +  0)));
            const uint32x4_t d1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + 16)));
            const uint32x4_t d2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + 32)));
            maxm = vmaxq_u32(maxm, vmaxq_u32(vshlq_n_u32(d0, 1), vmaxq_u32(vshlq_n_u32(d1, 1), vshlq_n_u32(d2, 1))));
        }
    }
    return vmaxvq_u32(maxm) < XFORM_SAFE_LIM2;
}

static int skin_mats_safe_check(const uint8_t* mbase, uint32_t matCount, uint32_t matFmt)
{
    uint32x4_t maxm = vdupq_n_u32(0u);
    const uint32_t stride = (matFmt == 1u || matFmt == 2u) ? 64u : 48u;
    const int nq = (matFmt == 2u) ? 4 : 3;
    for (uint32_t i = 0; i < matCount; i++, mbase += stride) {
        for (int q = 0; q < nq; q++) {
            const uint32x4_t v = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(mbase + 16 * q)));
            maxm = vmaxq_u32(maxm, vshlq_n_u32(v, 1));
        }
    }
    return vmaxvq_u32(maxm) < XFORM_SAFE_LIM2;
}

static __attribute__((cold, noinline)) void skin_pos_exact(
    uint8_t* dstPos, float32x4_t pos, float32x4_t d0c, float32x4_t d1c, float32x4_t d2c, float32x4_t tr, uint32_t csr)
{
    spr_csr(csr);
    const Q p = skin_f_to_q(pos);
    const Q r = spu_fma(skin_zxy_q(p), skin_f_to_q(d2c),
                        spu_fma(skin_yzx_q(p), skin_f_to_q(d1c),
                                spu_fma(p, skin_f_to_q(d0c), skin_f_to_q(tr))));
    skin_st(dstPos, skin_q_to_f(r));
    spr_csr(SPR_CSR_RZ);
}

static __attribute__((cold, noinline)) void skin_vec_exact(
    uint8_t* dstVec, float32x4_t vec, float32x4_t d0c, float32x4_t d1c, float32x4_t d2c, uint32_t csr)
{
    spr_csr(csr);
    const Q v = skin_f_to_q(vec);
    const Q r = spu_fma(skin_zxy_q(v), skin_f_to_q(d2c),
                        spu_fma(skin_yzx_q(v), skin_f_to_q(d1c),
                                spu_fm(v, skin_f_to_q(d0c))));
    skin_st(dstVec, skin_q_to_f(r));
    spr_csr(SPR_CSR_RZ);
}

static __attribute__((cold, noinline)) void skin_norm4_exact(uint8_t* p, uint32_t csr)
{
    spr_csr(csr);
    Q v[4];
    for (int k = 0; k < 4; k++) v[k] = lq(p, 16u * (uint32_t)k);
    const Q X = V4(v[0]._u32[0], v[1]._u32[0], v[2]._u32[0], v[3]._u32[0]);
    const Q Y = V4(v[0]._u32[1], v[1]._u32[1], v[2]._u32[1], v[3]._u32[1]);
    const Q Z = V4(v[0]._u32[2], v[1]._u32[2], v[2]._u32[2], v[3]._u32[2]);
    const Q lsq = spu_fma(Z, Z, spu_fma(Y, Y, spu_fm(X, X)));
    const Q inv = spu_fi(lsq, spu_frsqest(lsq));
    for (int k = 0; k < 4; k++) {
        const Q s = V4(inv._u32[k], inv._u32[k], inv._u32[k], F1);
        sq(p, 16u * (uint32_t)k, spu_fm(v[k], s));
    }
    spr_csr(SPR_CSR_RZ);
}

/* Normalize n8 = (numVerts + 7) & ~7 vectors in-place (exact match to 0x06E98) */
static __attribute__((noinline)) void skin_normalize_stream(uint8_t* ptr, uint32_t numVerts, uint32_t csr)
{
    const uint32_t n8 = (numVerts + 7u) & ~7u;
    for (uint32_t i = 0; i < n8; i += 4u, ptr += 64) {
        const uint32x4_t v0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(ptr +  0)));
        const uint32x4_t v1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(ptr + 16)));
        const uint32x4_t v2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(ptr + 32)));
        const uint32x4_t v3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(ptr + 48)));

        const uint32x4_t t01_lo = vzip1q_u32(v0, v1);
        const uint32x4_t t23_lo = vzip1q_u32(v2, v3);
        const uint32x4_t t01_hi = vzip2q_u32(v0, v1);
        const uint32x4_t t23_hi = vzip2q_u32(v2, v3);
        const uint32x4_t Xu = vreinterpretq_u32_u64(vzip1q_u64(vreinterpretq_u64_u32(t01_lo), vreinterpretq_u64_u32(t23_lo)));
        const uint32x4_t Yu = vreinterpretq_u32_u64(vzip2q_u64(vreinterpretq_u64_u32(t01_lo), vreinterpretq_u64_u32(t23_lo)));
        const uint32x4_t Zu = vreinterpretq_u32_u64(vzip1q_u64(vreinterpretq_u64_u32(t01_hi), vreinterpretq_u64_u32(t23_hi)));
        const uint32x4_t Wu = vreinterpretq_u32_u64(vzip2q_u64(vreinterpretq_u64_u32(t01_hi), vreinterpretq_u64_u32(t23_hi)));
        const uint32x4_t in_max = vmaxq_u32(vmaxq_u32(vshlq_n_u32(Xu, 1), vshlq_n_u32(Yu, 1)),
                                            vmaxq_u32(vshlq_n_u32(Zu, 1), vshlq_n_u32(Wu, 1)));
        const float32x4_t X = vreinterpretq_f32_u32(Xu);
        const float32x4_t Y = vreinterpretq_f32_u32(Yu);
        const float32x4_t Z = vreinterpretq_f32_u32(Zu);
        const float32x4_t lsq = vfmaq_f32(vfmaq_f32(vmulq_f32(X, X), Y, Y), Z, Z);
        const uint32x4_t  lu  = vreinterpretq_u32_f32(lsq);
        const uint32x4_t  le  = vandq_u32(vshrq_n_u32(lu, 23), vdupq_n_u32(0xFFu));
        const uint32x4_t  bad = vorrq_u32(vcgeq_u32(in_max, vdupq_n_u32(XFORM_SAFE_LIM2)),
                                          vcgeq_u32(vsubq_u32(le, vdupq_n_u32(1u)), vdupq_n_u32(250u)));
        if (SPR_UNLIKELY(vmaxvq_u32(bad) != 0u)) {
            skin_norm4_exact(ptr, csr);
            continue;
        }
        const float32x4_t inv = rsq4_neon(lu);
        const float32x4_t s0  = vsetq_lane_f32(1.0f, vdupq_laneq_f32(inv, 0), 3);
        const float32x4_t s1  = vsetq_lane_f32(1.0f, vdupq_laneq_f32(inv, 1), 3);
        const float32x4_t s2  = vsetq_lane_f32(1.0f, vdupq_laneq_f32(inv, 2), 3);
        const float32x4_t s3  = vsetq_lane_f32(1.0f, vdupq_laneq_f32(inv, 3), 3);
        skin_st(ptr +  0, skin_canon(vmulq_f32(vreinterpretq_f32_u32(v0), s0)));
        skin_st(ptr + 16, skin_canon(vmulq_f32(vreinterpretq_f32_u32(v1), s1)));
        skin_st(ptr + 32, skin_canon(vmulq_f32(vreinterpretq_f32_u32(v2), s2)));
        skin_st(ptr + 48, skin_canon(vmulq_f32(vreinterpretq_f32_u32(v3), s3)));
    }
}

/* 4-bone weighted matrix blend + position skinning for a chunk of `cnt` vertices */
static __attribute__((noinline)) void skin_chunk_4bone(
    const uint8_t* mbase, const uint8_t* wptr, uint8_t* posPtr, uint8_t* scratch,
    uint32_t cnt, uint32_t csr)
{
    const float32x4_t inv255 = vreinterpretq_f32_u32(vdupq_n_u32(0x3B808080u));
    for (uint32_t v = 0; v < cnt; v++, wptr += 8, posPtr += 16, scratch += 48) {
        const uint32_t w_arr[4] = { wptr[0], wptr[2], wptr[4], wptr[6] };
        const float32x4_t wf = vmulq_f32(vcvtq_f32_u32(vld1q_u32(w_arr)), inv255);
        const uint8_t* b0 = mbase + 48u * (uint32_t)wptr[1];
        const uint8_t* b1 = mbase + 48u * (uint32_t)wptr[3];
        const uint8_t* b2 = mbase + 48u * (uint32_t)wptr[5];
        const uint8_t* b3 = mbase + 48u * (uint32_t)wptr[7];

        float32x4_t d0 = vmulq_laneq_f32(skin_ld(b0 +  0), wf, 0);
        float32x4_t d1 = vmulq_laneq_f32(skin_ld(b0 + 16), wf, 0);
        float32x4_t d2 = vmulq_laneq_f32(skin_ld(b0 + 32), wf, 0);
        d0 = vfmaq_laneq_f32(d0, skin_ld(b1 +  0), wf, 1);
        d1 = vfmaq_laneq_f32(d1, skin_ld(b1 + 16), wf, 1);
        d2 = vfmaq_laneq_f32(d2, skin_ld(b1 + 32), wf, 1);
        d0 = vfmaq_laneq_f32(d0, skin_ld(b2 +  0), wf, 2);
        d1 = vfmaq_laneq_f32(d1, skin_ld(b2 + 16), wf, 2);
        d2 = vfmaq_laneq_f32(d2, skin_ld(b2 + 32), wf, 2);
        d0 = skin_canon(vfmaq_laneq_f32(d0, skin_ld(b3 +  0), wf, 3));
        d1 = skin_canon(vfmaq_laneq_f32(d1, skin_ld(b3 + 16), wf, 3));
        d2 = skin_canon(vfmaq_laneq_f32(d2, skin_ld(b3 + 32), wf, 3));

        const float32x4_t tr = (float32x4_t){ vgetq_lane_f32(d0, 3), vgetq_lane_f32(d1, 3), vgetq_lane_f32(d2, 3), 0.0f };
        const float32x4_t d0c = vsetq_lane_f32(1.0f, d0, 3);
        const float32x4_t d1c = vsetq_lane_f32(0.0f, d1, 3);
        const float32x4_t d2c = vsetq_lane_f32(0.0f, d2, 3);
        skin_st(scratch +  0, d0c);
        skin_st(scratch + 16, d1c);
        skin_st(scratch + 32, d2c);

        const float32x4_t pos = skin_ld(posPtr);
        if (SPR_UNLIKELY(skin_vec_unsafe(pos))) {
            skin_pos_exact(posPtr, pos, d0c, d1c, d2c, tr, csr);
            continue;
        }
        float32x4_t r = vfmaq_f32(tr, pos, d0c);
        r = vfmaq_f32(r, skin_yzx(pos), d1c);
        r = skin_canon(vfmaq_f32(r, skin_zxy(pos), d2c));
        skin_st(posPtr, r);
    }
}

/* 1-bone rigid matrix copy + position skinning for a chunk of `cnt` vertices */
static __attribute__((noinline)) void skin_chunk_1bone(
    const uint8_t* mbase, const uint8_t* wptr, uint8_t* posPtr, uint8_t* scratch,
    uint32_t cnt, uint32_t csr)
{
    for (uint32_t v = 0; v < cnt; v++, wptr++, posPtr += 16, scratch += 48) {
        const uint8_t* b = mbase + 48u * (uint32_t)wptr[0];
        const float32x4_t d0 = skin_ld(b +  0);
        const float32x4_t d1 = skin_ld(b + 16);
        const float32x4_t d2 = skin_ld(b + 32);
        const float32x4_t tr = (float32x4_t){ vgetq_lane_f32(d0, 3), vgetq_lane_f32(d1, 3), vgetq_lane_f32(d2, 3), 0.0f };
        const float32x4_t d0c = vsetq_lane_f32(1.0f, d0, 3);
        const float32x4_t d1c = vsetq_lane_f32(0.0f, d1, 3);
        const float32x4_t d2c = vsetq_lane_f32(0.0f, d2, 3);
        skin_st(scratch +  0, d0c);
        skin_st(scratch + 16, d1c);
        skin_st(scratch + 32, d2c);

        const float32x4_t pos = skin_ld(posPtr);
        if (SPR_UNLIKELY(skin_vec_unsafe(pos))) {
            skin_pos_exact(posPtr, pos, d0c, d1c, d2c, tr, csr);
            continue;
        }
        float32x4_t r = vfmaq_f32(tr, pos, d0c);
        r = vfmaq_f32(r, skin_yzx(pos), d1c);
        r = skin_canon(vfmaq_f32(r, skin_zxy(pos), d2c));
        skin_st(posPtr, r);
    }
}

/* Adjoint/cofactor 3x3 normal skinning for non-uniform scale (exact match to 0x0D9E8 / 0x0DA28) */
static __attribute__((noinline)) void skin_chunk_cofactor(
    const uint8_t* scratch, uint8_t* normPtr, uint32_t cnt, uint32_t csr)
{
    for (uint32_t v = 0; v < cnt; v++, scratch += 48, normPtr += 16) {
        const float32x4_t d0 = skin_ld(scratch +  0);
        const float32x4_t d1 = skin_ld(scratch + 16);
        const float32x4_t d2 = skin_ld(scratch + 32);
        const float32x4_t d0y = skin_yzx(d0), d0z = skin_zxy(d0);
        const float32x4_t d1y = skin_yzx(d1), d1z = skin_zxy(d1);
        const float32x4_t d2y = skin_yzx(d2), d2z = skin_zxy(d2);
        /* SPU fms(a, b, c) == a*b - c == -vfmsq_f32(c, a, b) == vfmaq_f32(-c, a, b) */
        const float32x4_t c0 = skin_canon(vfmaq_f32(vnegq_f32(vmulq_f32(d2z, d1y)), d0y, d0z));
        const float32x4_t c1 = skin_canon(vfmaq_f32(vnegq_f32(vmulq_f32(d2y, d0z)), d1z, d1y));
        const float32x4_t c2 = skin_canon(vfmaq_f32(vnegq_f32(vmulq_f32(d1z, d0y)), d2y, d2z));

        const float32x4_t n = skin_ld(normPtr);
        if (SPR_UNLIKELY(skin_vec_unsafe(n) || skin_vec_unsafe(c0) || skin_vec_unsafe(c1) || skin_vec_unsafe(c2))) {
            spr_csr(csr);
            const Q q0 = skin_f_to_q(d0), q1 = skin_f_to_q(d1), q2 = skin_f_to_q(d2);
            const Q qc0 = spu_fms(skin_yzx_q(q0), skin_zxy_q(q0), spu_fm(skin_zxy_q(q2), skin_yzx_q(q1)));
            const Q qc1 = spu_fms(skin_zxy_q(q1), skin_yzx_q(q1), spu_fm(skin_yzx_q(q2), skin_zxy_q(q0)));
            const Q qc2 = spu_fms(skin_yzx_q(q2), skin_zxy_q(q2), spu_fm(skin_zxy_q(q1), skin_yzx_q(q0)));
            const Q qn = skin_f_to_q(n);
            const Q qr = spu_fma(qc2, skin_zxy_q(qn), spu_fma(qc1, skin_yzx_q(qn), spu_fm(qc0, qn)));
            skin_st(normPtr, skin_q_to_f(qr));
            spr_csr(SPR_CSR_RZ);
            continue;
        }
        float32x4_t r = vmulq_f32(c0, n);
        r = vfmaq_f32(r, c1, skin_yzx(n));
        r = skin_canon(vfmaq_f32(r, c2, skin_zxy(n)));
        skin_st(normPtr, r);
    }
}

/* 3x3 vector stream skinning (1, 2, or 3 streams, exact match to 0xDCE0 / 0xDDC0 / 0xDF14) */
static __attribute__((noinline)) void skin_chunk_vecs(
    const uint8_t* scratch, uint8_t* s0, uint8_t* s1, uint8_t* s2, uint32_t numVec, uint32_t cnt, uint32_t csr)
{
    for (uint32_t v = 0; v < cnt; v++, scratch += 48) {
        const float32x4_t d0 = skin_ld(scratch +  0);
        const float32x4_t d1 = skin_ld(scratch + 16);
        const float32x4_t d2 = skin_ld(scratch + 32);
        uint8_t* const ptrs[3] = { s0, s1, s2 };
        for (uint32_t s = 0; s < numVec; s++) {
            uint8_t* p = ptrs[s] + 16u * v;
            const float32x4_t vec = skin_ld(p);
            if (SPR_UNLIKELY(skin_vec_unsafe(vec))) {
                skin_vec_exact(p, vec, d0, d1, d2, csr);
                continue;
            }
            float32x4_t r = vmulq_f32(vec, d0);
            r = vfmaq_f32(r, skin_yzx(vec), d1);
            r = skin_canon(vfmaq_f32(r, skin_zxy(vec), d2));
            skin_st(p, r);
        }
    }
}

static int edge_skin(u128* const gpr, uint8_t* ls, uint32_t csr)
{
    const uint32_t S = gpr[3]._u32[0], M = gpr[4]._u32[0];
    const uint32_t matCount = gpr[5]._u32[0], W = gpr[6]._u32[0];
    const uint32_t sp = gpr[1]._u32[0];

    if ((sp & 15u) || sp < 0x400u || sp > SPU_LS_SIZE - 0x20u ||
        (S & 15u) || S > SPU_LS_SIZE - 0x180u) {
        if (s_stats) __atomic_fetch_add(&s_fb[4], 1, __ATOMIC_RELAXED);
        return 0;
    }
    if (!q_eq(lq(ls, 0xEFA0u), 0x04050607u, 0x08090A0Bu, 0x00010203u, 0x0C0D0E0Fu) ||
        !q_eq(lq(ls, 0xEE40u), 0x80808000u, 0x80808002u, 0x80808004u, 0x80808006u)) {
        if (s_stats) __atomic_fetch_add(&s_fb[4], 1, __ATOMIC_RELAXED);
        return 0;
    }

    const uint8_t flags0   = ls[S + 0u];
    const uint32_t skinMode = ls[S + 6u] & 0x0Fu;
    /* Early exit paths (skip flag or zero matrices/mode): replicate stack prologue & return */
    if ((flags0 & 0x10u) || matCount == 0u || skinMode == 0u) {
        if (!idx_disjoint(sp - 0x330u, sp + 0x20u, S, S + 0x180u) ||
            !idx_disjoint(sp - 0x330u, sp + 0x20u, 0x4000u, 0xF6B0u)) {
            if (s_stats) __atomic_fetch_add(&s_fb[4], 1, __ATOMIC_RELAXED);
            return 0;
        }
        sq(ls, sp + 0x10u, gpr[0]);
        for (int r = 80; r <= 107; r++) sq(ls, sp - 16u * (uint32_t)(r - 79), gpr[r]);
        sq(ls, sp - 0x330u, gpr[1]);
        return 1;
    }
    /* Missing extra uniform table -> assert 0xE6C0, let region handle */
    if ((flags0 & 0x80u) == 0u) {
        if (s_stats) __atomic_fetch_add(&s_fb[4], 1, __ATOMIC_RELAXED);
        return 0;
    }

    const uint32_t matFmt   = ls[S + 7u];
    const uint32_t numVerts = ls_rd16(ls, S + 8u);
    if (numVerts == 0u || matCount > 256u) {
        if (s_stats) __atomic_fetch_add(&s_fb[4], 1, __ATOMIC_RELAXED);
        return 0;
    }
    const uint32_t verts4   = (numVerts + 3u) & ~3u;
    const uint32_t verts8   = (numVerts + 7u) & ~7u;
    const int is4Bone       = (skinMode <= 3u);
    const int doNorm        = (skinMode != 1u && skinMode != 4u);
    const uint32_t posPtr   = word_at(ls, S + 0x5Cu);
    const uint32_t normPtr  = word_at(ls, S + 0x60u);
    const int nonUnif       = (skinMode == 3u || skinMode == 6u) && (normPtr != 0u);

    uint32_t vecPtrs[9];             /* worst case: normal + 4 tangents + 4 binormals */
    uint32_t numVec = 0u;
    if (!nonUnif && normPtr != 0u) vecPtrs[numVec++] = normPtr;
    uint32_t tanPtrs[4], binPtrs[4];
    for (uint32_t i = 0; i < 4u; i++) {
        tanPtrs[i] = word_at(ls, S + 0x64u + 4u * i);
        binPtrs[i] = word_at(ls, S + 0x74u + 4u * i);
        if (tanPtrs[i]) vecPtrs[numVec++] = tanPtrs[i];
        if (binPtrs[i]) vecPtrs[numVec++] = binPtrs[i];
    }
    if (numVec > 3u) {
        if (s_stats) __atomic_fetch_add(&s_fb[4], 1, __ATOMIC_RELAXED);
        return 0;
    }

    const uint32_t spNew = sp - 0x330u;
    uint32_t scratchPtr, chunkMax;
    if (verts4 > 11u) {
        const uint32_t extraIdx = flags0 & 15u;
        scratchPtr = word_at(ls, S + 0x10u + 4u * extraIdx);
        chunkMax   = (verts4 / 3u) & ~3u;
        if (!chunkMax) { if (s_stats) __atomic_fetch_add(&s_fb[4], 1, __ATOMIC_RELAXED); return 0; }
    } else {
        scratchPtr = spNew + 0xB0u;
        chunkMax   = 4u;
    }

    const uint32_t matInBytes  = matCount * ((matFmt == 1u || matFmt == 2u) ? 64u : 48u);
    const uint32_t matOutBytes = matCount * 48u;
    const uint32_t wBytes      = is4Bone ? (verts4 * 8u) : verts4;
    const uint32_t posBytes    = verts4 * 16u;
    const uint32_t normBytes   = (doNorm ? verts8 : verts4) * 16u;
    const uint32_t scrBytes    = (verts4 < chunkMax ? verts4 : chunkMax) * 48u;

    /* Alignment and bounds checks */
    if ((M & 15u) || (posPtr & 15u) || (scratchPtr & 15u) ||
        (is4Bone && (W & 15u)) ||
        !ls_fits(M, matInBytes) || !ls_fits(W, wBytes) ||
        !ls_fits(posPtr, posBytes) || !ls_fits(scratchPtr, scrBytes)) {
        if (s_stats) __atomic_fetch_add(&s_fb[4], 1, __ATOMIC_RELAXED);
        return 0;
    }
    if (nonUnif && ((normPtr & 15u) || !ls_fits(normPtr, normBytes))) {
        if (s_stats) __atomic_fetch_add(&s_fb[4], 1, __ATOMIC_RELAXED);
        return 0;
    }
    for (uint32_t s = 0; s < numVec; s++) {
        if ((vecPtrs[s] & 15u) || !ls_fits(vecPtrs[s], normBytes)) {
            if (s_stats) __atomic_fetch_add(&s_fb[4], 1, __ATOMIC_RELAXED);
            return 0;
        }
    }

    /* Validate all bone indices stay within matCount before writing anything */
    if (is4Bone) {
        for (uint32_t v = 0; v < verts4; v++) {
            const uint8_t* wp = ls + W + 8u * v;
            if (wp[1] >= matCount || wp[3] >= matCount || wp[5] >= matCount || wp[7] >= matCount) {
                if (s_stats) __atomic_fetch_add(&s_fb[4], 1, __ATOMIC_RELAXED);
                return 0;
            }
        }
    } else {
        for (uint32_t v = 0; v < verts4; v++) {
            if (ls[W + v] >= matCount) {
                if (s_stats) __atomic_fetch_add(&s_fb[4], 1, __ATOMIC_RELAXED);
                return 0;
            }
        }
    }

    /* Overlap guard via spans_ok (scratchPtr may live inside stack frame when verts4 <= 11) */
    Span sp_arr[14];
    int ns = 0;
    sp_arr[ns++] = (Span){ spNew, sp + 0x20u, (verts4 <= 11u) ? 2 : 1 };
    sp_arr[ns++] = (Span){ S, S + 0x180u, 1 };
    sp_arr[ns++] = (Span){ M, M + (matInBytes > matOutBytes ? matInBytes : matOutBytes), (matFmt <= 2u) ? 1 : 0 };
    sp_arr[ns++] = (Span){ W & ~15u, ((W + wBytes + 15u) & ~15u), 0 };
    sp_arr[ns++] = (Span){ posPtr, posPtr + posBytes, 1 };
    if (verts4 > 11u) sp_arr[ns++] = (Span){ scratchPtr, scratchPtr + scrBytes, 1 };
    if (nonUnif)      sp_arr[ns++] = (Span){ normPtr, normPtr + normBytes, 1 };
    for (uint32_t s = 0; s < numVec; s++)
        sp_arr[ns++] = (Span){ vecPtrs[s], vecPtrs[s] + normBytes, 1 };
    sp_arr[ns++] = (Span){ 0x4000u, 0xF6B0u, 0 };
    if (!spans_ok(sp_arr, ns)) {
        if (s_stats) __atomic_fetch_add(&s_fb[4], 1, __ATOMIC_RELAXED);
        return 0;
    }

    /* Check bone matrices are within safe float range BEFORE modifying LS */
    if (SPR_UNLIKELY(!skin_mats_safe_check(ls + M, matCount, matFmt))) {
        if (s_stats) __atomic_fetch_add(&s_fb[4], 1, __ATOMIC_RELAXED);
        return 0;
    }

    /* Prologue stack writes (identical to 0x0D0A8 + 0x0D3C0/0x0D3F0) */
    sq(ls, sp + 0x10u, gpr[0]);
    for (int r = 80; r <= 107; r++) sq(ls, sp - 16u * (uint32_t)(r - 79), gpr[r]);
    sq(ls, spNew, gpr[1]);

    /* Convert matrices in-place to diagonal-swizzled 3x4 */
    if (matFmt <= 2u) (void)skin_convert_and_check_mats(ls + M, matCount, matFmt);

    /* Replicate 0x0D3C0 / 0x0D3F0 stack array writes at spNew + 0x20 .. */
    {
        /* 0x0D3C0 writes full quadword from 0x64D0 (lq(S+0x60)) to spNew + 0x20 */
        sq(ls, spNew + 0x20u, lq(ls, S + 0x60u));
        uint32_t idx = (!nonUnif && normPtr != 0u) ? 1u : 0u;
        for (uint32_t i = 0; i < 4u; i++) {
            /* 0x64D8 returns rotqby(lq(S + 0x64 + 4*i), S + 0x64 + 4*i) */
            const uint32_t ta = S + 0x64u + 4u * i;
            const Q tq = spu_rotqby(lq(ls, ta), splat4(ta));
            sq(ls, spNew + 0x20u + 16u * idx, tq);
            if (tq._u32[0]) idx++;
            const uint32_t ba = S + 0x74u + 4u * i;
            const Q bq = spu_rotqby(lq(ls, ba), splat4(ba));
            sq(ls, spNew + 0x20u + 16u * idx, bq);
            if (bq._u32[0]) idx++;
        }
    }

    /* Main chunk loop */
    uint32_t rem   = verts4;
    uint32_t curW  = W;
    uint32_t curP  = posPtr;
    uint32_t curN  = normPtr;
    uint32_t curV[3] = {
        numVec > 0 ? vecPtrs[0] : 0u,
        numVec > 1 ? vecPtrs[1] : 0u,
        numVec > 2 ? vecPtrs[2] : 0u
    };
    while (rem > 0u) {
        const uint32_t cnt = (rem > chunkMax) ? chunkMax : rem;
        if (is4Bone) {
            skin_chunk_4bone(ls + M, ls + curW, ls + curP, ls + scratchPtr, cnt, csr);
            curW += cnt * 8u;
        } else {
            skin_chunk_1bone(ls + M, ls + curW, ls + curP, ls + scratchPtr, cnt, csr);
            curW += cnt;
        }
        curP += cnt * 16u;

        if (nonUnif) {
            skin_chunk_cofactor(ls + scratchPtr, ls + curN, cnt, csr);
            curN += cnt * 16u;
        }
        if (numVec > 0u) {
            skin_chunk_vecs(ls + scratchPtr,
                            ls + curV[0],
                            numVec > 1 ? ls + curV[1] : NULL,
                            numVec > 2 ? ls + curV[2] : NULL,
                            numVec, cnt, csr);
            for (uint32_t s = 0; s < numVec; s++) curV[s] += cnt * 16u;
        }
        rem -= cnt;
    }

    /* Optional normalize pass (0x0E0E4 -> 0x06E98) */
    if (doNorm) {
        /* Order matches 0xE170/0xE180/0xE190/0xE1A0 (all streams are disjoint) */
        for (uint32_t s = 0; s < numVec; s++)
            skin_normalize_stream(ls + vecPtrs[s], numVerts, csr);
        if (nonUnif)
            skin_normalize_stream(ls + normPtr, numVerts, csr);
    }

    /* Free bone matrices & weights scratch pointer (0x0E148 -> 0x064A8) */
    ls_w32(ls, S + 0x58u, (M > W) ? W : M);
    return 1;
}

/* ================================================================== 0x0A798: triangle culling */
/* Exact fallback for 4 triangles when any vertex coordinate has |x| or |y| >= 2^27 (0x9A000000). */
#define CULL_SAFE_LIM2 (0x4D000000u << 1)

static __attribute__((cold, noinline)) uint32_t cull_group_exact(
    uint32x4_t x0v, uint32x4_t y0v, uint32x4_t x1v, uint32x4_t y1v,
    uint32x4_t x2v, uint32x4_t y2v, uint32x4_t frustumCull, uint32x4_t inScreen,
    uint32_t signFlipWord, uint32_t scaleWord, int doBackface, uint32_t csr)
{
    spr_csr(csr);
    Q x0, y0, x1, y1, x2, y2, fr, inS;
    vst1q_u32(x0._u32, x0v); vst1q_u32(y0._u32, y0v);
    vst1q_u32(x1._u32, x1v); vst1q_u32(y1._u32, y1v);
    vst1q_u32(x2._u32, x2v); vst1q_u32(y2._u32, y2v);
    vst1q_u32(fr._u32, frustumCull);
    vst1q_u32(inS._u32, inScreen);

    const Q scale = splat4(scaleWord);
    const Q half  = splat4(0x3F000000u);
    const Q ix0 = spu_cflts(spu_fma(x0, scale, half), 173);
    const Q ix1 = spu_cflts(spu_fma(x1, scale, half), 173);
    const Q ix2 = spu_cflts(spu_fma(x2, scale, half), 173);
    const Q iy0 = spu_cflts(spu_fma(y0, scale, half), 173);
    const Q iy1 = spu_cflts(spu_fma(y1, scale, half), 173);
    const Q iy2 = spu_cflts(spu_fma(y2, scale, half), 173);
    const Q sameX = spu_and(spu_ceq(ix0, ix1), spu_ceq(ix1, ix2));
    const Q sameY = spu_and(spu_ceq(iy0, iy1), spu_ceq(iy1, iy2));
    const Q subCull = spu_and(inS, spu_or(sameX, sameY));

    Q cull = spu_or(fr, subCull);
    if (doBackface) {
        const Q dx01 = spu_fs(x1, x0);
        const Q dx02 = spu_fs(x2, x0);
        const Q dy01 = spu_fs(y1, y0);
        const Q dy02 = spu_fs(y2, y0);
        const Q prod = spu_fm(dy01, dx02);
        const Q det  = spu_fms(dx01, dy02, prod);
        const Q detF = spu_xor(splat4(signFlipWord), det);
        const Q bf   = spu_and(inS, spu_fcgt(detF, splat4(0u)));
        cull = spu_or(cull, bf);
    }
    spr_csr(SPR_CSR_RZ);
    return ((cull._u32[0] & 1u) << 3) | ((cull._u32[1] & 1u) << 2) |
           ((cull._u32[2] & 1u) << 1) |  (cull._u32[3] & 1u);
}

static inline uint32_t cull_max_idx(const uint8_t* p, uint32_t count)
{
    uint16x8_t vmax = vdupq_n_u16(0u);
    uint32_t i = 0;
    for (; i + 8u <= count; i += 8u) {
        const uint16x8_t v = vreinterpretq_u16_u8(vrev16q_u8(vld1q_u8(p + 2u * i)));
        vmax = vmaxq_u16(vmax, v);
    }
    uint32_t m = vmaxvq_u16(vmax);
    for (; i < count; i++) {
        const uint32_t v = ((uint32_t)p[2u * i] << 8) | (uint32_t)p[2u * i + 1u];
        if (v > m) m = v;
    }
    return m;
}

/* Load 4 screen-space vertices {sx, sy, mask, 0} and transpose into SOA (x, y, m). */
static inline void cull_load4_soa(const uint8_t* vbase, uint32_t i0, uint32_t i1, uint32_t i2, uint32_t i3,
                                  uint32x4_t* ox, uint32x4_t* oy, uint32x4_t* om)
{
    const uint32x4_t a = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(vbase + (i0 << 4))));
    const uint32x4_t b = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(vbase + (i1 << 4))));
    const uint32x4_t c = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(vbase + (i2 << 4))));
    const uint32x4_t d = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(vbase + (i3 << 4))));
    const uint32x4_t xy01 = vzip1q_u32(a, b);
    const uint32x4_t xy23 = vzip1q_u32(c, d);
    const uint32x4_t mz01 = vzip2q_u32(a, b);
    const uint32x4_t mz23 = vzip2q_u32(c, d);
    *ox = vreinterpretq_u32_u64(vzip1q_u64(vreinterpretq_u64_u32(xy01), vreinterpretq_u64_u32(xy23)));
    *oy = vreinterpretq_u32_u64(vzip2q_u64(vreinterpretq_u64_u32(xy01), vreinterpretq_u64_u32(xy23)));
    *om = vreinterpretq_u32_u64(vzip1q_u64(vreinterpretq_u64_u32(mz01), vreinterpretq_u64_u32(mz23)));
}

static __attribute__((noinline)) uint32_t cull_loop_neon(
    uint8_t* ls, const uint8_t* vbase, uint32_t idxPtr, uint32_t numTris,
    uint32_t signFlipWord, uint32_t scaleWord, int doBackface, uint32_t csr,
    uint32_t* outLastPtr, uint8_t lastComp[32])
{
    const uint32_t numGroups = (numTris + 3u) >> 2;
    const uint32_t rem = numTris & 3u;
    const uint32_t tailMask = rem ? (15u >> rem) : 0u;

    const float32x4_t zero_f   = vdupq_n_f32(0.0f);
    const float32x4_t half_f   = vdupq_n_f32(0.5f);
    const float32x4_t scale_f  = vreinterpretq_f32_u32(vdupq_n_u32(scaleWord));
    const uint32x4_t  signFlip = vdupq_n_u32(signFlipWord);
    const uint32x4_t  k_fc     = vdupq_n_u32(0xFCu);
    const uint32x4_t  k_2      = vdupq_n_u32(2u);
    const uint32x4_t  k_4      = vdupq_n_u32(4u);
    const uint32x4_t  k_bits   = { 8u, 4u, 2u, 1u };

    const uint8_t* src = ls + idxPtr;
    uint8_t*       dst = ls + idxPtr;
    uint32_t surviving = 0u;
    uint32_t lastOutPtr = idxPtr;

    for (uint32_t g = 0; g < numGroups; g++, src += 24u) {
        const uint32_t isLast = (g + 1u == numGroups);
        uint8_t triBytes[24];
        uint32_t i0[4], i1[4], i2[4];

        if (!SPR_UNLIKELY(isLast && rem != 0u)) {
            memcpy(triBytes, src, 24u);
            for (int t = 0; t < 4; t++) {
                i0[t] = ((uint32_t)triBytes[6 * t + 0] << 8) | triBytes[6 * t + 1];
                i1[t] = ((uint32_t)triBytes[6 * t + 2] << 8) | triBytes[6 * t + 3];
                i2[t] = ((uint32_t)triBytes[6 * t + 4] << 8) | triBytes[6 * t + 5];
            }
        } else {
            memcpy(triBytes, src, 6u * rem);
            for (uint32_t t = 0; t < rem; t++) {
                i0[t] = ((uint32_t)triBytes[6 * t + 0] << 8) | triBytes[6 * t + 1];
                i1[t] = ((uint32_t)triBytes[6 * t + 2] << 8) | triBytes[6 * t + 3];
                i2[t] = ((uint32_t)triBytes[6 * t + 4] << 8) | triBytes[6 * t + 5];
            }
            for (uint32_t t = rem; t < 4u; t++) { i0[t] = i0[0]; i1[t] = i1[0]; i2[t] = i2[0]; }
        }

        uint32x4_t x0, y0, m0, x1, y1, m1, x2, y2, m2;
        cull_load4_soa(vbase, i0[0], i0[1], i0[2], i0[3], &x0, &y0, &m0);
        cull_load4_soa(vbase, i1[0], i1[1], i1[2], i1[3], &x1, &y1, &m1);
        cull_load4_soa(vbase, i2[0], i2[1], i2[2], i2[3], &x2, &y2, &m2);

        const uint32x4_t andM        = vandq_u32(vandq_u32(m0, m1), m2);
        const uint32x4_t orM         = vorrq_u32(vorrq_u32(m0, m1), m2);
        const uint32x4_t frustumCull = vtstq_u32(andM, k_fc);
        const uint32x4_t inScreen    = vandq_u32(vtstq_u32(andM, k_2), vceqzq_u32(vandq_u32(orM, k_4)));

        const uint32x4_t umax = vmaxq_u32(
            vmaxq_u32(vshlq_n_u32(x0, 1), vshlq_n_u32(y0, 1)),
            vmaxq_u32(vmaxq_u32(vshlq_n_u32(x1, 1), vshlq_n_u32(y1, 1)),
                      vmaxq_u32(vshlq_n_u32(x2, 1), vshlq_n_u32(y2, 1))));

        uint32_t mask;
        if (!SPR_UNLIKELY(vmaxvq_u32(umax) >= CULL_SAFE_LIM2)) {
            const float32x4_t fx0 = vreinterpretq_f32_u32(x0), fy0 = vreinterpretq_f32_u32(y0);
            const float32x4_t fx1 = vreinterpretq_f32_u32(x1), fy1 = vreinterpretq_f32_u32(y1);
            const float32x4_t fx2 = vreinterpretq_f32_u32(x2), fy2 = vreinterpretq_f32_u32(y2);

            const int32x4_t ix0 = vcvtq_s32_f32(vfmaq_f32(half_f, fx0, scale_f));
            const int32x4_t ix1 = vcvtq_s32_f32(vfmaq_f32(half_f, fx1, scale_f));
            const int32x4_t ix2 = vcvtq_s32_f32(vfmaq_f32(half_f, fx2, scale_f));
            const int32x4_t iy0 = vcvtq_s32_f32(vfmaq_f32(half_f, fy0, scale_f));
            const int32x4_t iy1 = vcvtq_s32_f32(vfmaq_f32(half_f, fy1, scale_f));
            const int32x4_t iy2 = vcvtq_s32_f32(vfmaq_f32(half_f, fy2, scale_f));
            const uint32x4_t sameX = vandq_u32(vceqq_s32(ix0, ix1), vceqq_s32(ix1, ix2));
            const uint32x4_t sameY = vandq_u32(vceqq_s32(iy0, iy1), vceqq_s32(iy1, iy2));
            uint32x4_t cullVec = vorrq_u32(frustumCull, vandq_u32(inScreen, vorrq_u32(sameX, sameY)));

            if (doBackface) {
                const float32x4_t dx01 = vsubq_f32(fx1, fx0);
                const float32x4_t dx02 = vsubq_f32(fx2, fx0);
                const float32x4_t dy01 = vsubq_f32(fy1, fy0);
                const float32x4_t dy02 = vsubq_f32(fy2, fy0);
                const float32x4_t prod = vmulq_f32(dy01, dx02);
                const float32x4_t det  = vfmaq_f32(vnegq_f32(prod), dx01, dy02);
                const float32x4_t detF = vreinterpretq_f32_u32(veorq_u32(vreinterpretq_u32_f32(det), signFlip));
                cullVec = vorrq_u32(cullVec, vandq_u32(inScreen, vcgtq_f32(detF, zero_f)));
            }
            mask = vaddvq_u32(vandq_u32(cullVec, k_bits));
        } else {
            mask = cull_group_exact(x0, y0, x1, y1, x2, y2, frustumCull, inScreen,
                                    signFlipWord, scaleWord, doBackface, csr);
        }

        if (SPR_UNLIKELY(isLast)) {
            mask |= tailMask;
            lastOutPtr = (uint32_t)(dst - ls);
            memset(lastComp, 0, 32u);
            uint8_t* lc = lastComp;
            if (!(mask & 8u)) { memcpy(lc, triBytes +  0u, 6u); lc += 6u; }
            if (!(mask & 4u)) { memcpy(lc, triBytes +  6u, 6u); lc += 6u; }
            if (!(mask & 2u)) { memcpy(lc, triBytes + 12u, 6u); lc += 6u; }
            if (!(mask & 1u)) { memcpy(lc, triBytes + 18u, 6u); lc += 6u; }
        }

        if (mask == 0u) {
            if (dst != src) memcpy(dst, triBytes, 24u);
            dst += 24u;
            surviving += 4u;
        } else if (mask != 15u) {
            if (!(mask & 8u)) { memcpy(dst, triBytes +  0u, 6u); dst += 6u; surviving++; }
            if (!(mask & 4u)) { memcpy(dst, triBytes +  6u, 6u); dst += 6u; surviving++; }
            if (!(mask & 2u)) { memcpy(dst, triBytes + 12u, 6u); dst += 6u; surviving++; }
            if (!(mask & 1u)) { memcpy(dst, triBytes + 18u, 6u); dst += 6u; surviving++; }
        }
    }

    *outLastPtr = lastOutPtr;
    return surviving;
}

static int edge_cull(spu_context* ctx, u128* const gpr, uint8_t* ls, uint32_t csr)
{
    const uint32_t S          = gpr[3]._u32[0];
    const uint32_t cullMode   = gpr[4]._u32[0];
    const uint32_t vertOffset = gpr[5]._u32[0];
    const uint32_t sp         = gpr[1]._u32[0];

    if ((sp & 15u) || sp < 0x400u || sp > SPU_LS_SIZE - 0x20u ||
        (S & 15u) || S > SPU_LS_SIZE - 0x1B0u) {
        if (s_stats) __atomic_fetch_add(&s_fb[5], 1, __ATOMIC_RELAXED);
        return 0;
    }

    const uint32_t spNew = sp - 0x80u;
    const int skipTrim = infamous2_edge_skip_trim(ctx);

    /* Fast path: culling disabled (cullMode == 0 or PS3_MESH_TRIM=0 / scaled res) */
    if (skipTrim || cullMode == 0u) {
        if (!idx_disjoint(spNew, sp + 0x20u, S, S + 0x1B0u)) {
            if (s_stats) __atomic_fetch_add(&s_fb[5], 1, __ATOMIC_RELAXED);
            return 0;
        }
        sq(ls, sp - 0x10u, gpr[80]);
        sq(ls, sp - 0x20u, gpr[81]);
        sq(ls, sp - 0x30u, gpr[82]);
        sq(ls, sp + 0x10u, gpr[0]);
        sq(ls, spNew,      gpr[1]);
        if (word_at(ls, S + 0x0Cu) != 0xFFFFFFFFu)
            ls_w32(ls, S + 0x58u, word_at(ls, S + 0x50u));
        gpr[3] = spu_and(spu_rotqbyi(lq(ls, S + 0x1A0u), 14), splat4(0xFFFFu));
        return 1;
    }

    /* Missing extra uniform table -> assert 0xE6C0; custom callback -> indirect call */
    if ((ls[S] & 0x80u) == 0u || word_at(ls, S + 0x194u) != 0u) {
        if (s_stats) __atomic_fetch_add(&s_fb[5], 1, __ATOMIC_RELAXED);
        return 0;
    }

    /* Verify Edge culling constant tables */
    if (!q_eq(lq(ls, 0xE9A0u), 0xFFFFFFEFu, 0xFFFFFFDFu, 0u, 0u) ||
        !q_eq(lq(ls, 0xE9B0u), 0x08080808u, 0x08080808u, 0x18181818u, 0x18181818u) ||
        !q_eq(lq(ls, 0xEEE0u), 0x00010203u, 0x10111213u, 0x04050607u, 0x14151617u) ||
        !q_eq(lq(ls, 0xEF10u), 0x00010203u, 0x04050607u, 0x10111213u, 0x14151617u) ||
        !q_eq(lq(ls, 0xEF30u), 0x00010203u, 0x04050607u, 0x08090A0Bu, 0x0C0D0E0Fu) ||
        !q_eq(lq(ls, 0xF010u), 0x08090A0Bu, 0x18191A1Bu, 0x80808080u, 0x80808080u) ||
        !q_eq(lq(ls, 0xF040u), 0x18191A1Bu, 0x1C1D1E1Fu, 0x00010203u, 0x04050607u)) {
        if (s_stats) __atomic_fetch_add(&s_fb[5], 1, __ATOMIC_RELAXED);
        return 0;
    }

    const uint32_t numIndices = ls_rd16(ls, S + 0x1A0u);
    const uint32_t numTris    = numIndices / 3u;
    const uint32_t cullType   = ls[S + 0x150u];
    const uint32_t modeEff    = ((cullType == 5u) ? 0x80000000u : 0u) | cullMode;
    if (numTris == 0u || (modeEff != 1u && modeEff != 2u && modeEff != 3u)) {
        if (s_stats) __atomic_fetch_add(&s_fb[5], 1, __ATOMIC_RELAXED);
        return 0;
    }

    const uint32_t idxPtr   = word_at(ls, S + 0x50u);
    const uint32_t idxBytes = (numTris * 6u + 15u) & ~15u;
    const uint32_t end      = idxPtr + idxBytes;
    const uint32_t posIdx   = ls[S] & 15u;
    const uint32_t outPtr   = word_at(ls, S + 0x10u + 4u * posIdx);
    const uint32_t inPtr    = word_at(ls, S + 0x5Cu);
    const uint32_t numVerts = ls_rd16(ls, S + 8u);
    const uint32_t vBytes   = ((numVerts + 3u) >> 2) * 64u;
    const uint32_t vOffB    = vertOffset << 4;
    const uint32_t vertsPtr = outPtr + vOffB;

    if ((idxPtr & 15u) || (outPtr & 15u) || (inPtr & 15u) || !vBytes ||
        !ls_fits(idxPtr, idxBytes) ||
        !ls_fits(inPtr, vBytes) ||
        !ls_fits(outPtr, vBytes) ||
        vertOffset > (SPU_LS_SIZE >> 4) || vertsPtr > SPU_LS_SIZE) {
        if (s_stats) __atomic_fetch_add(&s_fb[5], 1, __ATOMIC_RELAXED);
        return 0;
    }

    const uint32_t maxIdx = cull_max_idx(ls + idxPtr, numTris * 3u);
    const uint32_t vSpanBytes = (maxIdx + 1u) * 16u;
    if (vSpanBytes > SPU_LS_SIZE - vertsPtr) {
        if (s_stats) __atomic_fetch_add(&s_fb[5], 1, __ATOMIC_RELAXED);
        return 0;
    }

    /* Overlap guard covering both 0xA798 stack [spNew, sp+0x20), 0xA3C8 stack [spNew-0x30, spNew),
     * S [S, S+0x1B0), idx [idxPtr, end), inPtr/outPtr (may alias each other), vertsPtr, and code/tables. */
    Span sp_arr[8];
    int ns = 0;
    sp_arr[ns++] = (Span){ spNew - 0x30u, sp + 0x20u, 1 };
    sp_arr[ns++] = (Span){ S, S + 0x1B0u, 1 };
    sp_arr[ns++] = (Span){ idxPtr, end, 1 };
    sp_arr[ns++] = (Span){ outPtr, outPtr + vBytes, 2 };
    if (inPtr != outPtr)
        sp_arr[ns++] = (Span){ inPtr, inPtr + vBytes, 0 };
    if (vertsPtr < outPtr || vertsPtr + vSpanBytes > outPtr + vBytes)
        sp_arr[ns++] = (Span){ vertsPtr, vertsPtr + vSpanBytes, 3 };
    sp_arr[ns++] = (Span){ 0x4000u, 0xF6B0u, 0 };
    if (!spans_ok(sp_arr, ns)) {
        if (s_stats) __atomic_fetch_add(&s_fb[5], 1, __ATOMIC_RELAXED);
        return 0;
    }

    /* Run vertex transform 0x0A3C8 first; if it declines, LS has not been modified yet. */
    u128 xf_gpr[81];
    xf_gpr[0]  = V4(0xAD44u, 0u, 0u, 0u);
    xf_gpr[1]  = spu_ai(gpr[1], -128);
    xf_gpr[3]  = gpr[3];
    xf_gpr[80] = gpr[4];
    if (!edge_xform(xf_gpr, ls, csr)) {
        if (s_stats) __atomic_fetch_add(&s_fb[5], 1, __ATOMIC_RELAXED);
        return 0;
    }

    /* Prologue stack writes of 0x0A798 (disjoint from 0x0A3C8's [spNew-0x30, spNew)) */
    sq(ls, sp - 0x10u, gpr[80]);
    sq(ls, sp - 0x20u, gpr[81]);
    sq(ls, sp - 0x30u, gpr[82]);
    sq(ls, sp + 0x10u, gpr[0]);
    sq(ls, spNew,      gpr[1]);

    const int      doBackface   = (modeEff != 1u);
    const uint32_t baseSign     = (modeEff == 2u) ? 0u : 0x80000000u;
    const uint32_t idxModeHi    = (uint32_t)(ls[S + 6u] >> 4);
    const uint32_t modeFlip     = (idxModeHi == 0u || idxModeHi == 2u) ? 0x80000000u : 0u;
    const uint32_t signFlipWord = baseSign ^ modeFlip;
    const uint32_t scaleWord    = (cullType == 3u || cullType == 4u) ? 0x40000000u : 0x3F800000u;

    uint32_t lastOutPtr = idxPtr;
    uint8_t  lastComp[32];
    const uint32_t surviving = cull_loop_neon(ls, ls + vertsPtr, idxPtr, numTris,
                                              signFlipWord, scaleWord, doBackface, csr, &lastOutPtr, lastComp);

    /* Replicate exact final-iteration 3-quadword write (r19, r29, r4) of 0xAAF8 */
    const uint32_t q0         = lastOutPtr & ~15u;
    const uint32_t off        = lastOutPtr & 15u;
    const uint32_t writtenEnd = idxPtr + surviving * 6u;
    if (writtenEnd < q0 + 16u)
        memset(ls + writtenEnd, 0, q0 + 16u - writtenEnd);
    const uint32_t dst1 = ((int32_t)lastOutPtr > (int32_t)end - 17) ? (spNew + 0x30u) : (q0 + 16u);
    const uint32_t dst2 = ((int32_t)lastOutPtr > (int32_t)end - 33) ? (spNew + 0x40u) : (q0 + 32u);
    if (off) memcpy(ls + dst1, lastComp + (16u - off), off);
    memcpy(ls + dst1 + off, lastComp + 16u, 16u - off);
    if (off) memcpy(ls + dst2, lastComp + 16u + (16u - off), off);
    memcpy(ls + dst2 + off, lastComp + 16u, 16u - off);

    /* Epilogue 0xA9B0: store surviving index count to S+0x1A0, update free ptr S+0x58, return count in r3 */
    const uint32_t survIdx = surviving * 3u;
    ls[S + 0x1A0u] = (uint8_t)(survIdx >> 8);
    ls[S + 0x1A1u] = (uint8_t)survIdx;
    ls_w32(ls, S + 0x58u, (idxPtr + survIdx * 2u + 15u) & ~15u);
    gpr[3] = splat4(survIdx);
    return 1;
}

/* ================================================================== entries, modes, live compare */
static inline int edge_ab(void)
{
#ifdef INF2_EDGE_HOST_TEST
    return 1;
#else
    return rsx_ab_period() <= 0.0 || rsx_ab_new_on();
#endif
}

typedef struct {
    uint8_t* ls;                        /* the native's copy of LS (SPU_LS_SIZE + 16) */
    u128 gpr[128];                      /* the native's copy of the registers */
    u128 gpr_in[128];                   /* the entry registers (for a dump) */
    int armed;                          /* 099E8: the copy waits for the region to reach 0x98B0 */
    int took;                           /* the native took the call */
    uint32_t pc;                        /* the native's next pc */
} EdgeCmp;
static _Thread_local EdgeCmp* t_cmp;
static _Thread_local uint8_t* t_entry;      /* the region's entry LS, kept only with PS3_SPU_NATIVE_EDGE_DUMP */
static unsigned s_shown, s_dumped;

static void edge_keep_entry(const uint8_t* ls)
{
    if (!s_dump) return;
    if (!t_entry && posix_memalign((void**)&t_entry, 64, SPU_LS_SIZE) != 0) t_entry = NULL;
    if (t_entry) memcpy(t_entry, ls, SPU_LS_SIZE);
}

static EdgeCmp* edge_cmp_buf(void)
{
    if (SPR_UNLIKELY(!t_cmp)) {
        EdgeCmp* c = (EdgeCmp*)calloc(1, sizeof *c);
        if (!c) return NULL;
        if (posix_memalign((void**)&c->ls, 64, SPU_LS_SIZE + 64) != 0) { free(c); return NULL; }
        t_cmp = c;
    }
    return t_cmp;
}

#ifdef INF2_EDGE_HOST_TEST
#include <setjmp.h>
jmp_buf* inf2_edge_test_label_jmp;  /* set: the region stops at 0x98B0 after the compare (its tail needs the runtime) */
int inf2_edge_test_flip;            /* 1 + an LS offset: the live compare's copy gets that byte flipped after the native */
#define EDGE_TEST_FLIP(c) do { if (inf2_edge_test_flip) (c)->ls[(uint32_t)(inf2_edge_test_flip - 1) & LSM] ^= 0x40u; } while (0)
#else
#define EDGE_TEST_FLIP(c) do { } while (0)
#endif
static const char* const k_kname[6] = { "dec 0x4448", "enc 0x99E8", "idx 0xC7B8", "xform 0xA3C8", "skin 0xD0A8", "cull 0xA798" };

static __attribute__((cold, noinline)) void edge_report(int k, const EdgeCmp* c, const uint8_t* ls,
                                                        const u128* gpr, uint32_t pc, const char* what)
{
    const unsigned n = __atomic_fetch_add(&s_shown, 1, __ATOMIC_RELAXED);
    if (n < s_show) {
        uint32_t first = SPU_LS_SIZE, last = 0, nq = 0;
        for (uint32_t q = 0; q < SPU_LS_SIZE; q += 16)
            if (memcmp(c->ls + q, ls + q, 16)) { if (first == SPU_LS_SIZE) first = q; last = q; nq++; }
        fprintf(stderr, "[edge native] %s differs (%s): LS %u quads 0x%05X..0x%05X, pc native 0x%05X region 0x%05X, "
                "r3=%08X r4=%08X r5=%08X r1=%08X\n", k_kname[k], what, nq, first, last, c->pc, pc,
                c->gpr_in[3]._u32[0], c->gpr_in[4]._u32[0], c->gpr_in[5]._u32[0], c->gpr_in[1]._u32[0]);
        if (nq) {
            fprintf(stderr, "[edge native]   region:");
            for (int i = 0; i < 16; i++) fprintf(stderr, " %02X", ls[first + i]);
            fprintf(stderr, "\n[edge native]   native:");
            for (int i = 0; i < 16; i++) fprintf(stderr, " %02X", c->ls[first + i]);
            fputc('\n', stderr);
        }
        static const int strict[] = { 0, 1, 3 };
        for (int i = 0; i < 3 + 48; i++) {
            const int r = i < 3 ? strict[i] : 80 + (i - 3);
            if (memcmp(&c->gpr[r], &gpr[r], 16))
                fprintf(stderr, "[edge native]   r%d native %08X %08X %08X %08X region %08X %08X %08X %08X\n", r,
                        c->gpr[r]._u32[0], c->gpr[r]._u32[1], c->gpr[r]._u32[2], c->gpr[r]._u32[3],
                        gpr[r]._u32[0], gpr[r]._u32[1], gpr[r]._u32[2], gpr[r]._u32[3]);
        }
    }
    (void)what;
}

/* the entry state (128 registers, then LS) of a differing call, before the native ran: c->ls is no longer it,
 * so the caller keeps the entry LS in `entry` (the region's input) */
static __attribute__((cold, noinline)) void edge_dump(int k, const EdgeCmp* c, const uint8_t* entry_ls)
{
    if (!s_dump) return;
    const unsigned n = __atomic_fetch_add(&s_dumped, 1, __ATOMIC_RELAXED);
    if (n >= 8) return;
    char path[512];
    static const char* const k_tag[6] = { "dec", "enc", "idx", "xform", "skin", "cull" };
    snprintf(path, sizeof path, "%s/edge_%s_%u.bin", s_dump, k_tag[k], n);
    FILE* f = fopen(path, "wb");
    if (!f) return;
    fwrite(c->gpr_in, 16, 128, f);
    fwrite(entry_ls, 1, SPU_LS_SIZE, f);
    fclose(f);
    fprintf(stderr, "[edge native] entry state written to %s\n", path);
}

static void edge_count(int k, int bad, int vol, uint32_t csr)
{
    const unsigned long long n = __atomic_add_fetch(&s_cmp[k], 1, __ATOMIC_RELAXED);
    if (bad) __atomic_add_fetch(&s_bad[k], 1, __ATOMIC_RELAXED);
    else if (vol) __atomic_add_fetch(&s_vol[k], 1, __ATOMIC_RELAXED);
    if (n % s_every == 0) {
        spr_csr(csr);
        edge_nat_totals();
        spr_csr(SPR_CSR_RZ);
    }
}

/* whole function: native on the copies, then the region on the real state; compare */
static uint32_t edge_check_whole(int k, spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    EdgeCmp* c = edge_cmp_buf();
    if (!c) return lifted(ctx, ls, csr);
    memcpy(c->ls, ls, SPU_LS_SIZE);
    memcpy(c->gpr, ctx->gpr, sizeof c->gpr);
    memcpy(c->gpr_in, ctx->gpr, sizeof c->gpr_in);
    c->took = k == 0 ? edge_dec(c->gpr, c->ls, csr) :
              k == 2 ? edge_idx(c->gpr, c->ls) :
              k == 3 ? edge_xform(c->gpr, c->ls, csr) :
              k == 4 ? edge_skin(c->gpr, c->ls, csr) :
                       edge_cull(ctx, c->gpr, c->ls, csr);
    if (!c->took) {
        return lifted(ctx, ls, csr);
    }
    c->pc = c->gpr[0]._u32[0] & 0x3FFFCu;
    EDGE_TEST_FLIP(c);
    edge_keep_entry(ls);
    const uint32_t pc = lifted(ctx, ls, csr);
    int bad = (pc & 0x3FFFCu) != c->pc || memcmp(c->ls, ls, SPU_LS_SIZE) != 0;
    static const int strict[] = { 1, 3, 0 };
    const int nstrict = (k == 4) ? 1 : (k == 5) ? 2 : 3; /* 0xD0A8 returns void (r3 dead, r0 untouched); 0xA798 r0 dead */
    for (int i = 0; i < nstrict && !bad; i++) bad = memcmp(&c->gpr[strict[i]], &ctx->gpr[strict[i]], 16) != 0;
    if (!bad && k == 4) bad = memcmp(&c->gpr[0], &ctx->gpr[0], 16) != 0;
    if (!bad && k == 3) bad = memcmp(&c->gpr[75], &ctx->gpr[75], 5 * 16) != 0;
    if (!bad) bad = memcmp(&c->gpr[80], &ctx->gpr[80], 48 * 16) != 0;
    int vol = 0;
    if (!bad) vol = memcmp(&c->gpr[2], &ctx->gpr[2], 16) || memcmp(&c->gpr[4], &ctx->gpr[4], 76 * 16);
    if (SPR_UNLIKELY(bad)) {
        spr_csr(csr);
        edge_report(k, c, ls, ctx->gpr, pc, "whole call");
        if (s_dump && t_entry) edge_dump(k, c, t_entry);
        spr_csr(SPR_CSR_RZ);
    }
    edge_count(k, bad, vol, csr);
    return pc;
}

uint32_t inf2_spu_native_edge_04448(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    edge_nat_ensure_init();
    if (!s_en_dec) return lifted(ctx, ls, csr);
    if (SPR_UNLIKELY(s_mode == 2)) return edge_check_whole(0, ctx, ls, csr, lifted);
    if (!edge_ab()) return lifted(ctx, ls, csr);
    if (edge_dec(ctx->gpr, ls, csr)) {
        if (s_stats) __atomic_fetch_add(&s_calls[0], 1, __ATOMIC_RELAXED);
        ctx->pc = ctx->gpr[0]._u32[0] & 0x3FFFCu;
        return (uint32_t)ctx->pc;
    }
    return lifted(ctx, ls, csr);
}

uint32_t inf2_spu_native_edge_0c7b8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    edge_nat_ensure_init();
    if (!s_en_idx) return lifted(ctx, ls, csr);
    if (SPR_UNLIKELY(s_mode == 2)) return edge_check_whole(2, ctx, ls, csr, lifted);
    if (!edge_ab()) return lifted(ctx, ls, csr);
    if (edge_idx(ctx->gpr, ls)) {
        if (s_stats) __atomic_fetch_add(&s_calls[2], 1, __ATOMIC_RELAXED);
        ctx->pc = ctx->gpr[0]._u32[0] & 0x3FFFCu;
        return (uint32_t)ctx->pc;
    }
    return lifted(ctx, ls, csr);
}

uint32_t inf2_spu_native_edge_0a3c8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    edge_nat_ensure_init();
    if (!s_en_xform) return lifted(ctx, ls, csr);
    if (SPR_UNLIKELY(s_mode == 2)) return edge_check_whole(3, ctx, ls, csr, lifted);
    if (!edge_ab()) return lifted(ctx, ls, csr);
    if (edge_xform(ctx->gpr, ls, csr)) {
        if (s_stats) __atomic_fetch_add(&s_calls[3], 1, __ATOMIC_RELAXED);
        ctx->pc = ctx->gpr[0]._u32[0] & 0x3FFFCu;
        return (uint32_t)ctx->pc;
    }
    return lifted(ctx, ls, csr);
}

uint32_t inf2_spu_native_edge_0d0a8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    edge_nat_ensure_init();
    if (!s_en_skin) return lifted(ctx, ls, csr);
    if (SPR_UNLIKELY(s_mode == 2)) return edge_check_whole(4, ctx, ls, csr, lifted);
    if (!edge_ab()) return lifted(ctx, ls, csr);
    if (edge_skin(ctx->gpr, ls, csr)) {
        if (s_stats) __atomic_fetch_add(&s_calls[4], 1, __ATOMIC_RELAXED);
        ctx->pc = ctx->gpr[0]._u32[0] & 0x3FFFCu;
        return (uint32_t)ctx->pc;
    }
    return lifted(ctx, ls, csr);
}

uint32_t inf2_spu_native_edge_0a798(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    edge_nat_ensure_init();
    if (!s_en_cull) return lifted(ctx, ls, csr);
    if (SPR_UNLIKELY(s_mode == 2)) return edge_check_whole(5, ctx, ls, csr, lifted);
    if (!edge_ab()) return lifted(ctx, ls, csr);
    if (edge_cull(ctx, ctx->gpr, ls, csr)) {
        if (s_stats) __atomic_fetch_add(&s_calls[5], 1, __ATOMIC_RELAXED);
        ctx->pc = ctx->gpr[0]._u32[0] & 0x3FFFCu;
        return (uint32_t)ctx->pc;
    }
    return lifted(ctx, ls, csr);
}

/* 0x99E8 is the part of the function at 0x9780 before 0x98B0: the native does it, the region goes on at 0x98B0
 * (lifted(..., 1)). The native writes no register: what 0x98B0.. reads of the chunk's registers comes from the
 * context as it was, as after a drain there (apply_spu_regions.py RESUME); 0x98B0.. hands r7-r79 to 0x83C8,
 * whose region loads only r0, r3 and r4. */
uint32_t inf2_spu_native_edge_099e8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_resume_fn lifted)
{
    edge_nat_ensure_init();
    if (!s_en_enc) return lifted(ctx, ls, csr, 0);
    if (SPR_UNLIKELY(s_mode == 2)) {
        EdgeCmp* c = edge_cmp_buf();
        if (!c) return lifted(ctx, ls, csr, 0);
        memcpy(c->ls, ls, SPU_LS_SIZE);
        memcpy(c->gpr, ctx->gpr, sizeof c->gpr);
        memcpy(c->gpr_in, ctx->gpr, sizeof c->gpr_in);
        c->took = edge_enc(c->gpr, c->ls, csr);
        if (!c->took) {
            return lifted(ctx, ls, csr, 0);
        }
        c->pc = 0x098B0u;
        EDGE_TEST_FLIP(c);
        edge_keep_entry(ls);
        c->armed = 1;
        const uint32_t r = lifted(ctx, ls, csr, 2);   /* the region compares at 0x98B0 */
        if (c->armed) {                                /* it never got there: count as a difference */
            c->armed = 0;
            spr_csr(csr);
            edge_report(1, c, ls, ctx->gpr, r, "region did not reach 0x98B0");
            spr_csr(SPR_CSR_RZ);
            edge_count(1, 1, 0, csr);
        }
        return r;
    }
    if (!edge_ab()) return lifted(ctx, ls, csr, 0);
    if (edge_enc(ctx->gpr, ls, csr)) {
        if (s_stats) __atomic_fetch_add(&s_calls[1], 1, __ATOMIC_RELAXED);
        return lifted(ctx, ls, csr, 1);
    }
    return lifted(ctx, ls, csr, 0);
}

/* the region reached the label of a RESUME entry in mode 2 (region code: FPCR is the regions') */
void inf2_spu_native_resume_check(spu_context* ctx, uint8_t* ls, uint32_t entry)
{
    EdgeCmp* c = t_cmp;
    if (entry != 0x099E8u || !c || !c->armed) return;
    c->armed = 0;
    const int bad = memcmp(c->ls, ls, SPU_LS_SIZE) != 0;
    if (SPR_UNLIKELY(bad)) {
        edge_report(1, c, ls, c->gpr, 0x098B0u, "LS at 0x98B0");
        if (s_dump && t_entry) edge_dump(1, c, t_entry);
    }
    edge_count(1, bad, 0, SPR_CSR_RZ);
#ifdef INF2_EDGE_HOST_TEST
    if (inf2_edge_test_label_jmp) longjmp(*inf2_edge_test_label_jmp, 1);
#endif
}

#ifdef INF2_EDGE_HOST_TEST
/* tests/edge_native: the kernels alone, the mode, the counters (inf2_edge_test_flip: a fault for the compare) */
void inf2_edge_test_set_mode(int m)
{
    edge_nat_ensure_init();
    s_mode = m;
    s_en_dec = s_en_enc = s_en_idx = s_en_xform = s_en_skin = s_en_cull = m != 0;
    s_stats = m == 2;
}
int inf2_edge_test_dec(u128* g, uint8_t* ls, uint32_t csr) { edge_nat_ensure_init(); return edge_dec(g, ls, csr); }
int inf2_edge_test_enc(u128* g, uint8_t* ls, uint32_t csr) { edge_nat_ensure_init(); return edge_enc(g, ls, csr); }
int inf2_edge_test_idx(u128* g, uint8_t* ls) { edge_nat_ensure_init(); return edge_idx(g, ls); }
int inf2_edge_test_xform(u128* g, uint8_t* ls, uint32_t csr) { edge_nat_ensure_init(); return edge_xform(g, ls, csr); }
int inf2_edge_test_skin(u128* g, uint8_t* ls, uint32_t csr) { edge_nat_ensure_init(); return edge_skin(g, ls, csr); }
int inf2_edge_test_cull(spu_context* ctx, u128* g, uint8_t* ls, uint32_t csr) { edge_nat_ensure_init(); return edge_cull(ctx, g, ls, csr); }
void inf2_edge_test_counts(unsigned long long* cmp, unsigned long long* bad, unsigned long long* vol, unsigned long long* fb)
{
    for (int i = 0; i < 3; i++) { cmp[i] = s_cmp[i]; bad[i] = s_bad[i]; vol[i] = s_vol[i]; fb[i] = s_fb[i]; }
}
#endif

#else   /* no NEON regions: the regions' own code */
uint32_t inf2_spu_native_edge_04448(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    return lifted(ctx, ls, csr);
}
uint32_t inf2_spu_native_edge_099e8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_resume_fn lifted)
{
    return lifted(ctx, ls, csr, 0);
}
uint32_t inf2_spu_native_edge_0c7b8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    return lifted(ctx, ls, csr);
}
uint32_t inf2_spu_native_edge_0a3c8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    return lifted(ctx, ls, csr);
}
uint32_t inf2_spu_native_edge_0a798(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    return lifted(ctx, ls, csr);
}
uint32_t inf2_spu_native_edge_0d0a8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    return lifted(ctx, ls, csr);
}
void inf2_spu_native_resume_check(spu_context* ctx, uint8_t* ls, uint32_t entry)
{
    (void)ctx; (void)ls; (void)entry;
}
#endif /* SPU_REGIONS_OK && __aarch64__ */
