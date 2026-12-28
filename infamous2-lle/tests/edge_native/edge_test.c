/* edge_test.c -- host tests of spu_native_edge.c (inFAMOUS 2, Edge geometry job jobmod_d0d15ec83992_ea2a0):
 *   edge_test <jobmod .bin> cmp dec|enc|idx <cases> [seed]    native (mode 1) against the region (mode 0) through the
 *                                                            region hook: all of LS, pc, r0, r1, r3, r80-r127
 *                                                            (volatile r2, r4-r79 counted apart)
 *   edge_test <jobmod .bin> check dec|enc|idx <cases> [seed]  the live compare (mode 2): 0 differ on good cases, and
 *                                                            every case differs with a byte of the native's copy flipped
 *   edge_test <jobmod .bin> hostile <cases> [seed]            the kernels alone on a 256 KB heap block (build it with
 *                                                            ASan + UBSan): good cases with hostile offsets and counts
 *   edge_test <jobmod .bin> replay <file>...                  entry states written by PS3_SPU_NATIVE_EDGE_DUMP
 *                                                            (edge_<dec|enc|idx>_N.bin: 128 registers, then LS)
 * The .bin is the job image from the game (spu/jobmods/), loaded at LS 0x4000; build.sh builds against a copy of the
 * job's spu_regions.c with the NATIVE entries in (apply_spu_regions.py --native-only on the copy). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "spu_region.h"

int jobmod_d0d15ec83992_ea2a0_region_hook_04448(spu_context* ctx);
int jobmod_d0d15ec83992_ea2a0_region_hook_099E8(spu_context* ctx);
int jobmod_d0d15ec83992_ea2a0_region_hook_0C7B8(spu_context* ctx);
void inf2_edge_test_set_mode(int m);
int inf2_edge_test_dec(u128* g, uint8_t* ls, uint32_t csr);
int inf2_edge_test_enc(u128* g, uint8_t* ls, uint32_t csr);
int inf2_edge_test_idx(u128* g, uint8_t* ls);
void inf2_edge_test_counts(unsigned long long* cmp, unsigned long long* bad, unsigned long long* vol, unsigned long long* fb);
extern int inf2_edge_test_flip;
extern jmp_buf* inf2_edge_test_label_jmp;

/* what the regions' file links against; the tested paths never reach them */
static void die(const char* s) { fprintf(stderr, "edge_test: unexpected %s\n", s); _exit(77); }
void spu_drain_call(spu_context* c, uint32_t r) { (void)c; (void)r; die("spu_drain_call"); }
void spu_indirect_branch(spu_context* c) { (void)c; die("spu_indirect_branch"); }
u128 spu_rdch(spu_context* c, uint32_t ch) { (void)c; (void)ch; die("spu_rdch"); u128 z; memset(&z, 0, sizeof z); return z; }
void (spu_wrch)(spu_context* c, uint32_t ch, u128 v) { (void)c; (void)ch; (void)v; die("spu_wrch"); }
void spu_wrch_mfc_cmd(spu_context* c, uint32_t v) { (void)c; (void)v; die("spu_wrch_mfc_cmd"); }
void spu_wrch_tag_update(spu_context* c, uint32_t v) { (void)c; (void)v; die("spu_wrch_tag_update"); }
uint32_t spu_rchcnt(spu_context* c, uint32_t ch) { (void)c; (void)ch; die("spu_rchcnt"); return 0; }
void spu_stop(spu_context* c) { (void)c; die("spu_stop"); }
void spu_halt(spu_context* c) { (void)c; die("spu_halt"); }
void spu_img_restore(spu_context* c, int32_t i) { (void)c; (void)i; die("spu_img_restore"); }
volatile unsigned g_spurt_on;
int infamous2_edge_skip_trim(spu_context* c) { (void)c; return 0; }
typedef uint32_t (*rfn)(spu_context*, uint8_t*, uint32_t);
uint32_t ps3_spu_hle_edge(spu_context* ctx, uint8_t* ls, uint32_t csr, rfn region, void (*lifted)(spu_context*), int stage, uint64_t a, uint64_t b)
{ (void)lifted; (void)stage; (void)a; (void)b; return region(ctx, ls, csr); }
#define STUBF(a) void jobmod_d0d15ec83992_ea2a0_spu_func_0000##a(spu_context* c) { (void)c; die("spu_func_" #a); }
STUBF(5230) STUBF(75B8) STUBF(7720) STUBF(F280) STUBF(A3C8) STUBF(A798) STUBF(D0A8)

static uint64_t s_rng = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) { s_rng ^= s_rng << 13; s_rng ^= s_rng >> 7; s_rng ^= s_rng << 17; return s_rng; }
static uint32_t rn(uint32_t n) { return (uint32_t)(rnd() % n); }
static float rf(float lo, float hi) { return lo + (hi - lo) * (float)(rnd() >> 40) / 16777216.0f; }
static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static uint32_t odd_bits(void)
{
    static const uint32_t k[] = { 0u, 0x80000000u, 1u, 0x80000001u, 0x007FFFFFu, 0x00800000u, 0x7F7FFFFFu, 0xFF7FFFFFu,
                                  0x7F800000u, 0xFF800000u, 0x7FC00000u, 0xFFFFFFFFu, 0x7F800001u, 0x3F800000u, 0xBF800000u,
                                  0x7E000000u, 0x3F7FFFFFu, 0xBF7FFFFFu, 0x3F800001u, 0x3F801000u, 0x3F000000u, 0x39FFFFFFu, 0x3A000000u, 0xBA000000u };
    const uint32_t r = rn(40);
    if (r < sizeof k / sizeof k[0]) return k[r];
    if (r < 32) return (uint32_t)rnd();
    return fbits(rf(-1.0f, 1.0f) * (float)(1ull << rn(63)) * (float)(1ull << rn(63)));
}
static void w32(uint8_t* ls, uint32_t a, uint32_t v) { for (int i = 0; i < 4; i++) ls[(a + (uint32_t)i) & 0x3FFFF] = (uint8_t)(v >> (24 - 8 * i)); }
static void rreg(u128* r) { for (int i = 0; i < 4; i++) r->_u32[i] = (uint32_t)rnd(); }
static u128 q4(uint32_t a, uint32_t b, uint32_t c, uint32_t d) { u128 r; r._u32[0] = a; r._u32[1] = b; r._u32[2] = c; r._u32[3] = d; return r; }

static uint8_t g_image[0x10000]; static size_t g_isz;
static spu_context* mkctx(void)
{
    spu_context* ctx = calloc(1, sizeof *ctx);
    ctx->ls = aligned_alloc(4096, 0x40000 + 4096);
    ctx->host_depth = 1;
    return ctx;
}
static void noise(uint8_t* ls, int kind)
{
    if (kind == 0) memset(ls, 0, 0x40000);
    else for (uint32_t i = 0; i < 0x40000; i += 8) { const uint64_t v = rnd(); memcpy(ls + i, &v, 8); }
    memcpy(ls + 0x4000, g_image, g_isz);
}
/* disjoint 16-aligned blocks out of [0x10000, 0x3F000) */
static uint32_t s_brk;
static uint32_t alloc16(uint32_t n) { const uint32_t a = s_brk; s_brk += (n + 15 + 16 * rn(4)) & ~15u; return a; }


/* ---- 0x4448 ---- */
typedef struct { uint32_t n, tan, b, adversarial; } DecCase;
static void dec_setup(spu_context* ctx, DecCase* dc)
{
    uint8_t* ls = ctx->ls;
    noise(ls, rn(8) != 0);
    for (int r = 0; r < 128; r++) rreg(&ctx->gpr[r]);
    s_brk = 0x10000 + 16 * rn(64);
    const uint32_t adv = dc->adversarial = rn(6) == 0;
    const uint32_t n = dc->n = rn(40) == 0 ? 1 + rn(1400) : 1 + rn(160);
    const uint32_t n2 = (n + 1) & ~1u, n8 = (n + 7) & ~7u;
    const uint32_t tan = dc->tan = rn(3) != 0;
    const uint32_t b = dc->b = adv && rn(3) == 0 ? rn(256) : rn(17);
    uint32_t S = alloc16(0x1B0), T = alloc16(0x40), D = alloc16(0x50), F = alloc16(0x40), F2 = alloc16(0x40), X = alloc16(0x20);
    uint32_t P = alloc16(9 * n2 + 48) + (adv ? rn(16) : rn(2) ? 0 : rn(16)), P2 = alloc16(3 * n2 + 48) + rn(16);
    /* the uniform tables: back to back, 16 * n8 apart, as the job lays them out (0x7198), or apart */
    uint32_t U[16];
    const int packed = rn(3) != 0;
    if (packed) { const uint32_t base = alloc16(16 * n8 * 16 + 64); for (int i = 0; i < 16; i++) U[i] = base + 16 * n8 * (uint32_t)i; }
    else for (int i = 0; i < 16; i++) U[i] = alloc16(16 * (n2 + 2) + 16 * rn(3));
    if (s_brk > 0x3E000) { dc->n = 0; return; }
    uint32_t sp = 0x3F000 - 16 * rn(32);
    w32(ls, S + 8, n << 16 | rn(0x10000));
    for (int i = 0; i < 16; i++) w32(ls, S + 16 + 4 * (uint32_t)i, U[i] + (adv && rn(8) == 0 ? rn(16) : 0));
    {   /* slot bytes: some taken */
        const uint32_t taken = rn(4) == 0 ? rn(14) : rn(4);
        for (int i = 0; i < 16; i++) ls[S + 0x170 + i] = 0;
        for (uint32_t i = 0; i < taken; i++) ls[S + 0x170 + rn(16)] = (uint8_t)(4 + rn(8));
        if (adv && rn(20) == 0) for (int i = 0; i < 16; i++) ls[S + 0x170 + i] = (uint8_t)(rn(3) ? 5 : 0);
    }
    ls[T + 0x1B] = (uint8_t)b;
    w32(ls, D + 20, P); w32(ls, D + 24, P2); w32(ls, D + 40, X); w32(ls, D + 44, F); w32(ls, D + 0x30, tan ? F2 : 0);
    ls[F] = 2; ls[F + 11] = 1; ls[F + 16 + 3] = 2;
    ls[F2] = 1; ls[F2 + 11] = 3;
    for (int c = 0; c < 4; c++) w32(ls, X + 4 * (uint32_t)c, rn(4) == 0 ? (uint32_t)rnd() : (uint32_t)(int32_t)(rn(0x20000) - 0x10000));
    /* streams: random bytes are there already; make selectors mostly 0..11 */
    for (uint32_t i = 0; i < n2 + 4; i++) {
        if (rn(64)) ls[P + 9 * i + 8] = (uint8_t)((ls[P + 9 * i + 8] & 0xF0) | rn(12));
        if (rn(64)) ls[P2 + 3 * i + 2] = (uint8_t)((ls[P2 + 3 * i + 2] & 0xF0) | rn(12));
    }
    if (adv) {
        switch (rn(16)) {
        case 0: w32(ls, S + 16 + 4 * rn(16), P & ~15u); break;                       /* a table over the stream */
        case 1: w32(ls, S + 16 + 4 * rn(16), S); break;                               /* a table over S */
        case 2: w32(ls, S + 16 + 4 * rn(16), sp - 0x50); break;                       /* a table over the frame */
        case 3: w32(ls, S + 16 + 4 * rn(3), U[rn(3)] + 16 * rn(n2 + 3)); break;       /* tables over each other */
        case 4: w32(ls, D + 20, U[rn(3)] + rn(64)); break;                            /* the stream inside a table */
        case 5: w32(ls, D + 40, U[rn(3)]); break;
        case 6: w32(ls, D + 44, U[rn(3)]); ls[U[0]] = 2; break;
        case 7: w32(ls, S + 16 + 4 * rn(3), 0x3FFF0 - 16 * rn(n2 + 4)); break;        /* at the end of LS */
        case 8: w32(ls, D + 20, 0x40000 - 9 * n2 - rn(40)); break;
        /* near misses of the special format pair: the region then takes its generic loop */
        case 9: ls[F] = (uint8_t)(rn(2) ? 1 + rn(3) : rnd()); break;
        case 10: ls[F + 11] = (uint8_t)(rn(2) ? rn(4) : rnd()); break;
        case 11: ls[F + 19] = (uint8_t)(rn(2) ? 1 + rn(3) : rnd()); break;
        case 12: ls[F2] = (uint8_t)(rn(2) ? rn(3) : rnd()); break;
        case 13: ls[F2 + 11] = (uint8_t)(rn(2) ? 2 + rn(3) : rnd()); break;
        case 14: w32(ls, D + 44, F + rn(16)); break;                                  /* format pointers off a quad: the loads round down */
        default: break;
        }
    }
    ctx->gpr[0] = q4(0x5898, 0, 0, 0); ctx->gpr[1] = q4(sp, rn(0x1000), sp, sp);
    ctx->gpr[3] = q4(S, (uint32_t)rnd(), (uint32_t)rnd(), (uint32_t)rnd()); ctx->gpr[4] = q4(T, 0, 0, 0); ctx->gpr[5] = q4(D, 0, 0, 0);
    ctx->pc = 0x4448;
}

static uint32_t enc_setup(spu_context* ctx)
{
    uint8_t* ls = ctx->ls;
    noise(ls, rn(8) != 0);
    for (int r = 0; r < 128; r++) rreg(&ctx->gpr[r]);
    s_brk = 0x10000 + 16 * rn(64);
    const uint32_t n2 = 2 * (rn(40) == 0 ? 1 + rn(700) : 1 + rn(80));
    const uint32_t S = alloc16(0x1B0);
    uint32_t U[16];
    for (int i = 0; i < 16; i++) U[i] = alloc16(16 * (n2 + 4) + 16 * rn(4));
    const uint32_t O = alloc16(20 * n2 + 96) + rn(48);
    if (s_brk > 0x3E000) return 0;
    for (int i = 0; i < 16; i++) { w32(ls, S + 16 + 4 * (uint32_t)i, U[i] + (rn(16) == 0 ? rn(16) : 0)); ls[S + 0x170 + i] = (uint8_t)(rn(3) ? 0 : 4 + rn(6)); }
    int a = (int)rn(16), b, c; do b = (int)rn(16); while (b == a); do c = (int)rn(16); while (c == a || c == b);
    ls[S + 0x170 + a] = 1; ls[S + 0x170 + b] = 2; ls[S + 0x170 + c] = 3;
    const int kind = (int)rn(8);       /* 0..5 unit vectors, 6 anything, 7 edges */
    for (int t = 0; t < 3; t++) {
        const uint32_t u = U[t == 0 ? a : t == 1 ? b : c];
        for (uint32_t v = 0; v < n2 + 4; v++) for (int k = 0; k < 4; k++) {
            uint32_t bits;
            if (t == 0 || kind == 6) bits = rn(3) ? fbits(rf(-100.0f, 100.0f)) : odd_bits();
            else if (kind == 7) bits = odd_bits();
            else bits = rn(50) == 0 ? odd_bits() : k == 3 ? (rn(2) ? 0x3F800000u : 0xBF800000u) : fbits(rf(-1.001f, 1.001f));
            w32(ls, u + 16 * v + 4 * (uint32_t)k, bits);
        }
    }
    ctx->gpr[81] = q4(S, 0, 0, 0); ctx->gpr[82] = q4(O, 0, 0, 0); ctx->gpr[33] = q4(n2, n2, n2, n2); ctx->gpr[27] = q4(S + 16, 0, 0, 0);
    ctx->gpr[37] = q4(0x003FF800u, 0x003FF800u, 0x003FF800u, 0x003FF800u);
    ctx->gpr[44] = q4(0x03030303u, 0x03030303u, 0x03030303u, 0x03030303u);
    ctx->gpr[26] = q4(0x20212223u, 0x24252627u, 0x28292A2Bu, 0x2C2D2E2Fu);
    ctx->gpr[30] = q4(0x10111213u, 0x14151617u, 0x18191A1Bu, 0x1C1D1E1Fu);
    ctx->gpr[41] = q4(0x08090001u, 0x18191011u, 0x08090001u, 0x18191011u);
    ctx->gpr[31] = q4(0x0D04051Cu, 0x1D14150Cu, 0x0D04051Cu, 0x1D14150Cu);
    ctx->gpr[29] = spr_u(spr_ld(ls, 0xE920)); ctx->gpr[28] = spr_u(spr_ld(ls, 0xE930));
    ctx->gpr[1] = q4(0x3F000, 0, 0, 0);
    ctx->pc = 0x99E8;
    return n2;
}

/* ---- 0xC7B8: compressed indexes. Header at B: N0 (u16), bias (u16), L (u16 flag bytes), c (u8 bits per value);
 * then L flag bytes, the 2-bit triangle codes, the c-bit values. S+0x1A0 holds 3 * the triangle count. ---- */
typedef struct { uint32_t T, L, c, N0, adversarial; } IdxCase;
static void idx_setup(spu_context* ctx, IdxCase* ic)
{
    uint8_t* ls = ctx->ls;
    noise(ls, rn(8) != 0);
    for (int r = 0; r < 128; r++) rreg(&ctx->gpr[r]);
    const uint32_t adv = ic->adversarial = rn(8) == 0;
    const uint32_t T = ic->T = rn(30) == 0 ? 1 + rn(8192) : 1 + rn(400);
    const uint32_t L = ic->L = rn(30) == 0 ? 1 + rn(4096) : 1 + rn(160);
    const uint32_t c = ic->c = rn(10) == 0 ? 0 : 1 + rn(15);
    const uint32_t S = 0x3E000 + 16 * rn(8), sp = 0x3F800 - 16 * rn(8);
    const uint32_t B = 0x10000 + 16 * rn(1024);
    /* flag density: none, all, or anything between */
    const uint32_t dens = rn(6) == 0 ? 0 : rn(6) == 0 ? 256 : rn(257);
    uint32_t nflag = 0;
    for (uint32_t i = 0; i < L + 2; i++) {
        uint8_t f = 0;
        for (int b = 0; b < 8; b++) if (rn(256) < dens) f |= (uint8_t)(1u << b);
        if (B + 8 + i < 0x3E000) ls[B + 8 + i] = f;
    }
    for (uint32_t i = 0; i < 2u * ((8u * L + 15u) >> 4); i++) nflag += (uint32_t)__builtin_popcount(ls[B + 8 + i]);
    const uint32_t N0 = ic->N0 = c == 0 ? (rn(3) ? 0 : rn(64)) : rn(3) ? (nflag ? nflag : 1) : 1 + rn(rn(10) ? 600 : 8192);
    ls[B] = (uint8_t)(N0 >> 8); ls[B + 1] = (uint8_t)N0;
    const uint32_t bias = rn(3) ? rn(16) : (uint32_t)rnd() & 0xFFFF;
    ls[B + 2] = (uint8_t)(bias >> 8); ls[B + 3] = (uint8_t)bias;
    ls[B + 4] = (uint8_t)(L >> 8); ls[B + 5] = (uint8_t)L;
    ls[B + 6] = (uint8_t)c;
    const uint32_t cnt = 3 * T;
    ls[S + 0x1A0] = (uint8_t)(cnt >> 8); ls[S + 0x1A1] = (uint8_t)cnt;
    if (adv) {
        switch (rn(10)) {
        case 0: ls[B + 6] = (uint8_t)rnd(); break;                                     /* c past 15 */
        case 1: ls[B + 4] = (uint8_t)rnd(); ls[B + 5] = (uint8_t)rnd(); break;        /* L anything */
        case 2: ls[B] = (uint8_t)rnd(); ls[B + 1] = (uint8_t)rnd(); break;            /* N0 anything */
        case 3: ls[S + 0x1A0] = (uint8_t)rnd(); ls[S + 0x1A1] = (uint8_t)rnd(); break; /* a count not 3 * T */
        default: break;
        }
    }
    ctx->gpr[0] = q4(0x0D0A0, 0, 0, 0); ctx->gpr[1] = q4(sp, rn(0x1000), sp, sp);
    ctx->gpr[3] = q4(S, (uint32_t)rnd(), (uint32_t)rnd(), (uint32_t)rnd()); ctx->gpr[4] = q4(B, 0, 0, 0);
    ctx->pc = 0xC7B8;
}

/* ---- common ---- */
static void cpctx(spu_context* d, const spu_context* s) { uint8_t* ls = d->ls; memcpy(ls, s->ls, 0x40000); *d = *s; d->ls = ls; }

/* 1 = differ in LS / pc / r0, r1, r3, r80-r127; *vol = the volatile registers differ */
static int cmp_state(const char* what, long it, const spu_context* a, const spu_context* b, int* vol)
{
    int bad = 0;
    if (memcmp(a->ls, b->ls, 0x40000)) {
        uint32_t first = 0x40000, last = 0, nq = 0;
        for (uint32_t q = 0; q < 0x40000; q += 16) if (memcmp(a->ls + q, b->ls + q, 16)) { if (first == 0x40000) first = q; last = q; nq++; }
        fprintf(stderr, "%s case %ld: LS differs in %u quads, 0x%05X..0x%05X\n  region:", what, it, nq, first, last);
        for (int i = 0; i < 16; i++) fprintf(stderr, " %02X", a->ls[first + i]);
        fprintf(stderr, "\n  native:"); for (int i = 0; i < 16; i++) fprintf(stderr, " %02X", b->ls[first + i]);
        fprintf(stderr, "\n");
        bad = 1;
    }
    static const int strict[] = { 0, 1, 3 };
    for (int i = 0; i < 3 + 48; i++) {
        const int r = i < 3 ? strict[i] : 80 + i - 3;
        if (memcmp(&a->gpr[r], &b->gpr[r], 16)) {
            fprintf(stderr, "%s case %ld: r%d region %08X %08X %08X %08X native %08X %08X %08X %08X\n", what, it, r,
                    a->gpr[r]._u32[0], a->gpr[r]._u32[1], a->gpr[r]._u32[2], a->gpr[r]._u32[3],
                    b->gpr[r]._u32[0], b->gpr[r]._u32[1], b->gpr[r]._u32[2], b->gpr[r]._u32[3]);
            bad = 1;
        }
    }
    if ((a->pc & 0x3FFFC) != (b->pc & 0x3FFFC)) { fprintf(stderr, "%s case %ld: pc region %X native %X\n", what, it, (unsigned)a->pc, (unsigned)b->pc); bad = 1; }
    *vol = memcmp(&a->gpr[2], &b->gpr[2], 16) || memcmp(&a->gpr[4], &b->gpr[4], 76 * 16);
    return bad;
}

typedef int (*hookfn)(spu_context*);
static void run_hook(spu_context* ctx, hookfn hook, int mode)
{
    inf2_edge_test_set_mode(mode);
    if (!hook(ctx)) { fprintf(stderr, "edge_test: the region hook refused (constants?)\n"); _exit(78); }
}

/* one case of `kind` into `in`; 0 = no case (layout did not fit); *adv = odd layout; *size = vertices / indexes */
static int setup(int kind, spu_context* in, int* adv, long* size)
{
    if (kind == 0) { DecCase dc; dec_setup(in, &dc); *adv = (int)dc.adversarial; *size = dc.n; return dc.n != 0; }
    if (kind == 1) { const uint32_t n2 = enc_setup(in); *adv = 0; *size = n2; return n2 != 0; }
    IdxCase ic; idx_setup(in, &ic); *adv = (int)ic.adversarial; *size = 3 * ic.T; return 1;
}
static int native_alone(int kind, spu_context* c)
{
    const uint32_t csr = _mm_getcsr();
    spr_csr(SPR_CSR_RZ);
    const int r = kind == 0 ? inf2_edge_test_dec(c->gpr, c->ls, csr) : kind == 1 ? inf2_edge_test_enc(c->gpr, c->ls, csr)
                                                                              : inf2_edge_test_idx(c->gpr, c->ls);
    spr_csr(csr);
    return r;
}
static const hookfn k_hook[3] = { jobmod_d0d15ec83992_ea2a0_region_hook_04448, jobmod_d0d15ec83992_ea2a0_region_hook_099E8,
                                  jobmod_d0d15ec83992_ea2a0_region_hook_0C7B8 };
static const char* const k_name[3] = { "dec 0x4448", "enc 0x99E8", "idx 0xC7B8" };

/* 0x99E8: the region in mode 2 up to 0x98B0, where the live compare runs and the test stops it (the rest of the
 * function at 0x9780 dispatches through the runtime). 1 = it got there. */
static int region_to_label(spu_context* a)
{
    jmp_buf jb;
    const uint32_t csr = _mm_getcsr();
    if (!setjmp(jb)) {
        inf2_edge_test_label_jmp = &jb;
        run_hook(a, k_hook[1], 2);
        inf2_edge_test_label_jmp = NULL;
        return 0;
    }
    inf2_edge_test_label_jmp = NULL;
    spr_csr(csr);
    return 1;
}

static int do_cmp(int kind, long cases)
{
    spu_context *in = mkctx(), *a = mkctx(), *b = mkctx(), *c = mkctx();
    long nat = 0, declined = 0, bad = 0, vol = 0, forked = 0, died = 0, size = 0, advnat = 0;
    for (long it = 0; it < cases; it++) {
        int adv; long sz;
        if (!setup(kind, in, &adv, &sz)) { it--; continue; }
        cpctx(c, in);
        const int took = native_alone(kind, c);
        if (took) { nat++; size += sz; if (adv) advnat++; } else declined++;
        if (!took && adv) continue;               /* declined and odd: the region may not come back (not compared) */
        if (kind == 1) {                          /* the chunk: native alone against the region up to 0x98B0 */
            if (!took) continue;                  /* (the whole region needs the runtime: not run here) */
            cpctx(a, in);
            if (!region_to_label(a)) { bad++; fprintf(stderr, "%s case %ld: the region did not reach 0x98B0\n", k_name[1], it); continue; }
            if (memcmp(a->ls, c->ls, 0x40000)) {
                int v; a->pc = c->pc = 0; memcpy(a->gpr, c->gpr, sizeof a->gpr);
                cmp_state(k_name[1], it, a, c, &v); bad++; fprintf(stderr, "  size=%ld\n", sz); if (bad > 20) break;
            }
            continue;
        }
        cpctx(a, in); cpctx(b, in);
        if (adv) {                                /* taken, odd layout: the region in a child with a time limit */
            forked++;
            fflush(stdout); fflush(stderr);
            const pid_t pid = fork();
            if (!pid) { alarm(20); run_hook(a, k_hook[kind], 0); run_hook(b, k_hook[kind], 1); int v; _exit(cmp_state(k_name[kind], it, a, b, &v) ? 1 : 0); }
            int st = 0; waitpid(pid, &st, 0);
            if (WIFSIGNALED(st)) { died++; bad++; fprintf(stderr, "%s case %ld: child died of signal %d\n", k_name[kind], it, WTERMSIG(st)); }
            else if (WEXITSTATUS(st)) { bad++; if (WEXITSTATUS(st) > 1) fprintf(stderr, "%s case %ld: child exit %d\n", k_name[kind], it, WEXITSTATUS(st)); }
            continue;
        }
        run_hook(a, k_hook[kind], 0);
        run_hook(b, k_hook[kind], 1);
        int v = 0;
        if (cmp_state(k_name[kind], it, a, b, &v)) { bad++; fprintf(stderr, "  native=%d size=%ld\n", took, sz); if (bad > 20) break; }
        else if (v) vol++;
    }
    printf("%s: %ld cases, native took %ld (%ld %s; %ld odd layouts in %ld forked children), declined %ld, "
           "volatile-only %ld, died %ld, MISMATCHES %ld\n", k_name[kind], cases, nat, size, kind == 2 ? "indexes" : "vertices",
           advnat, forked, declined, vol, died, bad);
    return bad != 0;
}

/* the live compare itself: good cases 0 differ; with a byte of the native's copy flipped inside what the call
 * writes, every compared case differs */
static int do_check(int kind, long cases)
{
    spu_context *in = mkctx(), *a = mkctx(), *c = mkctx();
    unsigned long long cmp[3], bad[3], vol[3], fb[3];
    long flipped = 0, ran = 0;
    for (int pass = 0; pass < 2; pass++) {
        unsigned long long cmp0[3], bad0[3];
        inf2_edge_test_set_mode(2);
        inf2_edge_test_counts(cmp0, bad0, vol, fb);
        flipped = 0; ran = 0;
        for (long it = 0; it < cases; it++) {
            int adv; long sz;
            if (!setup(kind, in, &adv, &sz) || adv) { it--; continue; }
            cpctx(c, in);
            const int took = native_alone(kind, c);
            inf2_edge_test_flip = 0;
            if (pass == 1 && took) {               /* a byte the native wrote (differs from the entry), else none */
                for (uint32_t q = 0x10000; q < 0x3F000; q++) if (c->ls[q] != in->ls[q]) { inf2_edge_test_flip = (int)q + 1; break; }
                if (inf2_edge_test_flip) flipped++;
            }
            cpctx(a, in);
            if (kind == 1) { if (!took) { it--; continue; } region_to_label(a); }
            else run_hook(a, k_hook[kind], 2);
            ran++;
        }
        inf2_edge_test_flip = 0;
        inf2_edge_test_counts(cmp, bad, vol, fb);
        printf("%s check pass %d (%s): %ld calls, compared %llu, differ %llu, declined %llu%s\n", k_name[kind], pass,
               pass ? "a byte of the native's copy flipped" : "as is", ran, cmp[kind] - cmp0[kind], bad[kind] - bad0[kind],
               fb[kind], pass ? "" : "");
        if (pass == 0 && bad[kind] != bad0[kind]) return 1;
        if (pass == 1 && (long long)(bad[kind] - bad0[kind]) != flipped) {
            printf("  FAIL: %ld flipped, %llu seen\n", flipped, bad[kind] - bad0[kind]);
            return 1;
        }
    }
    return 0;
}

/* hostile: a good case, then 1-3 of its offsets/counts made hostile; the kernel alone on a heap block of exactly
 * 256 KB (ASan sees one byte outside) */
static uint32_t hostile_u32(uint32_t good)
{
    switch (rn(14)) {
    case 12: return 0u - 16u * (1u + rn(0x30));          /* aligned, wraps past 4 GB with a small add */
    case 13: return 0u - 16u * (1u + rn(4)) + rn(16);
    case 0: return 0xFFFFFFFFu - rn(64);
    case 1: return 0xFFFFFFF0u - 16u * rn(64);
    case 2: return 0x40000u - rn(0x200);
    case 3: return 0x40000u + rn(0x200);
    case 4: return 0x3FFF0u - 16u * rn(32);
    case 5: return (uint32_t)rnd();
    case 6: return good + rn(16);
    case 7: return good ^ (1u << rn(32));
    case 8: return 0x80000000u + rn(0x40000);
    case 9: return rn(0x400);
    case 10: return good - 16u * rn(64);
    default: return good + 0x40000u * (1 + rn(0x3FFF));
    }
}
static int do_hostile(long cases)
{
    spu_context* in = mkctx();
    /* LS inside a reserved PROT_NONE range of 8 GB + 2 pages: any access within +-4 GB of it but outside the
     * 256 KB faults (ASan alone misses a wild ls + 4 GB access that lands in other mapped memory) */
    const size_t pg = 0x4000, span = (8ull << 30) + 2 * pg;
    uint8_t* base = mmap(NULL, span, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (base == MAP_FAILED) { perror("mmap"); return 2; }
    uint8_t* ls = base + (4ull << 30);
    if (mprotect(ls, 0x40000, PROT_READ | PROT_WRITE)) { perror("mprotect"); return 2; }
    long took[3] = { 0 }, ran[3] = { 0 };
    for (long it = 0; it < cases; it++) {
        const int kind = (int)rn(3);
        int adv; long sz;
        if (!setup(kind, in, &adv, &sz)) { it--; continue; }
        const int nm = 1 + (int)rn(3);
        for (int m = 0; m < nm; m++) {
            switch (kind * 10 + (int)rn(6)) {
            /* dec: r1, r3, r4, r5 and the pointers they lead to */
            case 0: in->gpr[1]._u32[0] = hostile_u32(in->gpr[1]._u32[0]); break;
            case 1: in->gpr[3]._u32[0] = hostile_u32(in->gpr[3]._u32[0]); break;
            case 2: in->gpr[4]._u32[0] = hostile_u32(in->gpr[4]._u32[0]); break;
            case 3: in->gpr[5]._u32[0] = hostile_u32(in->gpr[5]._u32[0]); break;
            case 4: { const uint32_t D = in->gpr[5]._u32[0] & 0x3FFF0; const uint32_t o = (uint32_t[]){ 20, 24, 40, 44, 48 }[rn(5)];
                      w32(in->ls, D + o, hostile_u32(0)); break; }
            case 5: { const uint32_t S = in->gpr[3]._u32[0] & 0x3FFF0;
                      if (rn(2)) w32(in->ls, S + 16 + 4 * rn(16), hostile_u32(0)); else w32(in->ls, S + 8, (uint32_t)rnd()); break; }
            /* enc: r81 (S), r82 (O), r33 (count) and the tables */
            case 10: in->gpr[81]._u32[0] = hostile_u32(in->gpr[81]._u32[0]); in->gpr[27]._u32[0] = in->gpr[81]._u32[0] + 16; break;
            case 11: in->gpr[82]._u32[0] = hostile_u32(in->gpr[82]._u32[0]); break;
            case 12: in->gpr[33]._u32[0] = rn(2) ? hostile_u32(in->gpr[33]._u32[0]) : 2u * rn(0x1100); break;
            case 13: case 14: case 15: { const uint32_t S = in->gpr[81]._u32[0] & 0x3FFF0; w32(in->ls, S + 16 + 4 * rn(16), hostile_u32(0)); break; }
            /* idx: r3 (S), r4 (B), r1 and the header */
            case 20: in->gpr[4]._u32[0] = hostile_u32(in->gpr[4]._u32[0]); break;
            case 21: in->gpr[3]._u32[0] = hostile_u32(in->gpr[3]._u32[0]); break;
            case 22: in->gpr[1]._u32[0] = hostile_u32(in->gpr[1]._u32[0]); break;
            default: { const uint32_t B = in->gpr[4]._u32[0] & 0x3FFF0; const uint32_t o = rn(7);
                       in->ls[B + o] = (uint8_t)(rn(2) ? 0xFF : rnd()); break; }
            }
        }
        memcpy(ls, in->ls, 0x40000);
        u128 g[128]; memcpy(g, in->gpr, sizeof g);
        const uint32_t csr = _mm_getcsr();
        spr_csr(SPR_CSR_RZ);
        const int r = kind == 0 ? inf2_edge_test_dec(g, ls, csr) : kind == 1 ? inf2_edge_test_enc(g, ls, csr) : inf2_edge_test_idx(g, ls);
        spr_csr(csr);
        ran[kind]++; if (r) took[kind]++;
    }
    printf("hostile: %ld cases; dec %ld (took %ld), enc %ld (took %ld), idx %ld (took %ld); no sanitizer report = pass\n",
           cases, ran[0], took[0], ran[1], took[1], ran[2], took[2]);
    munmap(base, span);
    return 0;
}

static int do_replay(int argc, char** argv)
{
    spu_context *in = mkctx(), *a = mkctx(), *b = mkctx();
    int bad = 0;
    for (int i = 0; i < argc; i++) {
        const int kind = strstr(argv[i], "_dec_") ? 0 : strstr(argv[i], "_enc_") ? 1 : strstr(argv[i], "_idx_") ? 2 : -1;
        FILE* f = fopen(argv[i], "rb");
        if (!f || kind < 0) { fprintf(stderr, "%s: cannot read / unknown kind\n", argv[i]); bad++; if (f) fclose(f); continue; }
        const size_t n = fread(in->gpr, 16, 128, f) + fread(in->ls, 1, 0x40000, f);
        fclose(f);
        if (n != 128 + 0x40000) { fprintf(stderr, "%s: short file\n", argv[i]); bad++; continue; }
        in->host_depth = 1;
        cpctx(a, in); cpctx(b, in);
        run_hook(a, k_hook[kind], 0);
        run_hook(b, k_hook[kind], 1);
        int v = 0;
        const int d = cmp_state(argv[i], 0, a, b, &v);
        printf("%s: %s%s\n", argv[i], d ? "DIFFERS" : "same", v ? " (volatile registers differ)" : "");
        bad += d;
    }
    return bad != 0;
}

int main(int argc, char** argv)
{
    if (argc < 3) { fprintf(stderr, "usage: edge_test <jobmod.bin> cmp|check <dec|enc|idx> <cases> [seed] | hostile <cases> [seed] | replay <files>\n"); return 2; }
    FILE* f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 2; }
    g_isz = fread(g_image, 1, sizeof g_image, f); fclose(f);
    if (!strcmp(argv[2], "replay")) return do_replay(argc - 3, argv + 3);
    if (!strcmp(argv[2], "hostile")) {
        if (argc > 4) s_rng ^= strtoull(argv[4], NULL, 0) * 0xD6E8FEB86659FD93ull;
        return do_hostile(argc > 3 ? strtol(argv[3], NULL, 0) : 10000);
    }
    if (argc < 4) return 2;
    const int kind = !strcmp(argv[3], "dec") ? 0 : !strcmp(argv[3], "enc") ? 1 : !strcmp(argv[3], "idx") ? 2 : -1;
    if (kind < 0) return 2;
    const long cases = argc > 4 ? strtol(argv[4], NULL, 0) : 1000;
    if (argc > 5) s_rng ^= strtoull(argv[5], NULL, 0) * 0xD6E8FEB86659FD93ull;
    if (!strcmp(argv[2], "cmp")) return do_cmp(kind, cases);
    if (!strcmp(argv[2], "check")) return do_check(kind, cases);
    return 2;
}
