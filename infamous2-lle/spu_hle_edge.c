/*
 * spu_hle_edge.c -- the switch and the checker for the host-compiled stages of
 * Sony's Edge geometry SPU job.
 *
 * inFAMOUS 2: jobmod_d0d15ec83992 (image 223). inFAMOUS 1: jobmod_2e6aac472eee.
 * Nothing in this file knows an address: the generated spu_regions.c hands
 * over, for each stage, the stage compiled as ONE host function (registers in
 * locals, NEON, the SPU's arithmetic under round toward zero -- spu_region.h)
 * and the lifted function at the same address (tools/edge_regions.py puts the
 * calls in).
 *
 *   stage 0  skinning          edgeGeomSkinVertexes   inF2 LS 0xD0A8
 *   stage 1  triangle culling  edgeGeomCullTriangles  inF2 LS 0xA798
 *   stage 2  the culling's vertex transform           inF2 LS 0xA3C8
 *
 * What the stages were before:
 *   - skinning ran as five region functions that tail-called each other
 *     twice in every iteration of the four-weight blend loop (two vertices),
 *     writing ~20 and reading ~80 registers of the context each time: the
 *     function-start detector took `ila $r0, 0x63F0` for a jump table and
 *     the instructions there for offsets into the loop;
 *   - the culling ran as lifted blocks (registers in memory, single precision
 *     through the checked double path), because one of its branches is the
 *     port's PS3_MESH_TRIM guard and the region compiler left such a function
 *     alone. The guard is now compiled into the region.
 *
 * PS3_SPU_HLE_EDGE
 *   unset, 1   all stages host-compiled
 *   0          all stages on the lifted functions
 *   skin       stage 0 host-compiled, the culling lifted (the culling exactly
 *              as it was shipped, PORT_SPU_APPROX_FLOAT included)
 *   cull       stages 1 and 2 host-compiled, skinning lifted
 *   stats      1, with call counters in the log
 *   check      every call runs twice from the same registers and local
 *              store: host-compiled, then the lifted function with the
 *              function's own hook standing aside. Any difference in the
 *              256 KB of local store or in a register the function leaves
 *              for its callers (the live-out set of the regions' liveness
 *              analysis; for skinning and culling that is nearly all 128) is
 *              printed and the process aborts. Needs a build whose lifted code has the exact float
 *              (not PORT_SPU_APPROX_FLOAT), or it reports that model's last
 *              bits.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spu_region.h"

typedef uint32_t (*ps3_edge_region_fn)(spu_context* ctx, uint8_t* ls, uint32_t csr);
typedef void (*ps3_edge_lifted_fn)(spu_context* ctx);
uint32_t ps3_spu_hle_edge(spu_context* ctx, uint8_t* ls, uint32_t csr, ps3_edge_region_fn region,
                          ps3_edge_lifted_fn lifted, int stage, uint64_t live_lo, uint64_t live_hi);
uint32_t inf2_spu_native_edge_0a3c8(spu_context* ctx, uint8_t* ls, uint32_t csr, ps3_edge_region_fn lifted);
uint32_t inf2_spu_native_edge_0a798(spu_context* ctx, uint8_t* ls, uint32_t csr, ps3_edge_region_fn lifted);
uint32_t inf2_spu_native_edge_0d0a8(spu_context* ctx, uint8_t* ls, uint32_t csr, ps3_edge_region_fn lifted);

#if SPU_REGIONS_OK

static inline __attribute__((unused)) void edge_unused(void) { (void)spu_regions_const_changed; (void)spu_regions_init; }

enum { EDGE_STAGES = 3, EDGE_NEST = 4 };
enum { EM_UNREAD = -1, EM_CHECK = 0x100, EM_STATS = 0x200 };   /* low bits: stage k host-compiled */
static int s_mode = EM_UNREAD;
static const char* const s_stage[EDGE_STAGES] = { "skin", "cull", "cull-xform" };
static struct { uint64_t calls, checked, unchecked, lifted; } s_st[EDGE_STAGES];
static uint64_t s_report_every = 100000;

static void edge_print(const char* why)
{
    fprintf(stderr, "[edge hle] %s:", why);
    for (int k = 0; k < EDGE_STAGES; k++)
        fprintf(stderr, " %s calls=%llu checked=%llu unchecked=%llu lifted=%llu%s", s_stage[k],
                (unsigned long long)s_st[k].calls, (unsigned long long)s_st[k].checked,
                (unsigned long long)s_st[k].unchecked, (unsigned long long)s_st[k].lifted, k + 1 < EDGE_STAGES ? " |" : "\n");
}
static void edge_atexit(void) { edge_print("exit"); }

static __attribute__((cold, noinline)) int edge_mode_init(void)
{
    const char* e = getenv("PS3_SPU_HLE_EDGE");
    int m = 7;
    if (e && *e) {
        if (!strcmp(e, "0") || !strcmp(e, "off")) m = 0;
        else if (!strcmp(e, "skin")) m = 1;
        else if (!strcmp(e, "cull")) m = 6;
        else if (!strcmp(e, "check")) m = 7 | EM_CHECK | EM_STATS;
        else if (!strcmp(e, "stats")) m = 7 | EM_STATS;
    }
    const char* r = getenv("PS3_SPU_HLE_EDGE_REPORT");
    if (r && *r) { const long v = strtol(r, NULL, 0); if (v > 0) s_report_every = (uint64_t)v; }
    int was = EM_UNREAD;
    if (__atomic_compare_exchange_n(&s_mode, &was, m, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        fprintf(stderr, "[edge hle] Edge geometry: skinning %s, triangle culling %s%s\n",
                (m & 1) ? "host-compiled" : "lifted", (m & 2) ? "host-compiled" : "lifted",
                (m & EM_CHECK) ? "; CHECK: every call also on the lifted code, abort on a difference" : "");
        if (m & EM_STATS) atexit(edge_atexit);
    }
    return s_mode;
}

/* The lifted function, from region code. host_depth 0 for its own frame: every region hook of the image asks for a
 * host frame (the hook of this very function too, which would come straight back here), so the function's own blocks
 * are the lifted ones; it returns through the drain loop. */
static __attribute__((noinline)) uint32_t edge_run_lifted(spu_context* ctx, uint32_t csr, ps3_edge_lifted_fn lifted)
{
    const uint32_t ret = ctx->gpr[0]._u32[0] & (SPU_LS_MASK & ~3u);
    spr_csr(csr);
    const int32_t si = (int32_t)ctx->image_id;
    const uint32_t dr = ctx->drain_ret_pc, hd = ctx->host_depth;
    ctx->drain_ret_pc = ret;
    ctx->host_depth = 0;
    lifted(ctx);
    spu_drain_call(ctx, ret);
    ctx->host_depth = hd;
    ctx->drain_ret_pc = dr;
    spu_img_restore(ctx, si);
    spr_csr(SPR_CSR_RZ);
    return ret;
}

typedef struct { u128 g0[128], g1[128]; uint8_t ls0[SPU_LS_SIZE], ls1[SPU_LS_SIZE]; } edge_snap;
static _Thread_local edge_snap* t_snap[EDGE_NEST];
static _Thread_local int t_nest;

/* the registers a region writes to the context when it returns: what any caller may read of them (the report's
 * live_out, from the liveness analysis over the whole image). The others hold the lifted code's scratch values there
 * and stale ones here. */
static inline int edge_live(int r, uint64_t lo, uint64_t hi) { return (int)((r < 64 ? lo >> r : hi >> (r - 64)) & 1u); }

static __attribute__((cold, noinline)) void edge_mismatch(const spu_context* ctx, const edge_snap* s, const uint8_t* ls, int stage,
                                                          uint64_t live_lo, uint64_t live_hi)
{
    fprintf(stderr, "[edge hle] MISMATCH in %s (img=%d, r0=0x%05X r3=0x%08X r4=0x%08X r5=0x%08X at entry)\n", s_stage[stage],
            ctx->image_id, s->g0[0]._u32[0], s->g0[3]._u32[0], s->g0[4]._u32[0], s->g0[5]._u32[0]);
    int n = 0;
    for (int r = 0; r < 128; r++)
        if (edge_live(r, live_lo, live_hi) && memcmp(&ctx->gpr[r], &s->g1[r], 16))
            fprintf(stderr, "  r%d lifted %08X %08X %08X %08X host %08X %08X %08X %08X\n", r,
                    ctx->gpr[r]._u32[0], ctx->gpr[r]._u32[1], ctx->gpr[r]._u32[2], ctx->gpr[r]._u32[3],
                    s->g1[r]._u32[0], s->g1[r]._u32[1], s->g1[r]._u32[2], s->g1[r]._u32[3]);
    for (uint32_t a = 0; a < SPU_LS_SIZE; a += 16)
        if (memcmp(ls + a, s->ls1 + a, 16)) {
            if (n++ < 24) {
                fprintf(stderr, "  LS 0x%05X lifted", a);
                for (int k = 0; k < 16; k++) fprintf(stderr, "%s%02X", (k & 3) ? "" : " ", ls[a + k]);
                fprintf(stderr, "  host");
                for (int k = 0; k < 16; k++) fprintf(stderr, "%s%02X", (k & 3) ? "" : " ", s->ls1[a + k]);
                fprintf(stderr, "  (entry");
                for (int k = 0; k < 16; k++) fprintf(stderr, "%s%02X", (k & 3) ? "" : " ", s->ls0[a + k]);
                fprintf(stderr, ")\n");
            }
        }
    fprintf(stderr, "  %d quadwords of local store differ\n", n);
    edge_print("at the mismatch");
    abort();
}

static __attribute__((noinline)) uint32_t edge_check(spu_context* ctx, uint8_t* ls, uint32_t csr, ps3_edge_region_fn region,
                                                     ps3_edge_lifted_fn lifted, int stage, uint64_t live_lo, uint64_t live_hi)
{
    if (t_nest >= EDGE_NEST) { (void)__atomic_fetch_add(&s_st[stage].unchecked, 1, __ATOMIC_RELAXED); return region(ctx, ls, csr); }
    edge_snap* s = t_snap[t_nest];
    if (!s) { s = t_snap[t_nest] = (edge_snap*)malloc(sizeof *s); if (!s) abort(); }
    t_nest++;
    memcpy(s->g0, ctx->gpr, sizeof s->g0);
    memcpy(s->ls0, ls, SPU_LS_SIZE);
    const uint32_t r = region(ctx, ls, csr);
    const uint32_t ret = s->g0[0]._u32[0] & (SPU_LS_MASK & ~3u);
    if (r != ret) {                     /* left with a transfer pending (the job's assert): nothing to run again */
        (void)__atomic_fetch_add(&s_st[stage].unchecked, 1, __ATOMIC_RELAXED);
        t_nest--;
        return r;
    }
    memcpy(s->g1, ctx->gpr, sizeof s->g1);
    memcpy(s->ls1, ls, SPU_LS_SIZE);
    memcpy(ctx->gpr, s->g0, sizeof s->g0);
    memcpy(ls, s->ls0, SPU_LS_SIZE);
    (void)edge_run_lifted(ctx, csr, lifted);
    int bad = memcmp(ls, s->ls1, SPU_LS_SIZE) != 0;
    for (int k = 0; k < 128 && !bad; k++)
        if (edge_live(k, live_lo, live_hi)) bad = memcmp(&ctx->gpr[k], &s->g1[k], 16) != 0;
    if (SPR_UNLIKELY(bad)) edge_mismatch(ctx, s, ls, stage, live_lo, live_hi);
    const uint64_t n = __atomic_add_fetch(&s_st[stage].checked, 1, __ATOMIC_RELAXED);
    if (stage == 0 && n % s_report_every == 0) edge_print("so far");
    t_nest--;
    return ret;
}

uint32_t ps3_spu_hle_edge(spu_context* ctx, uint8_t* ls, uint32_t csr, ps3_edge_region_fn region,
                          ps3_edge_lifted_fn lifted, int stage, uint64_t live_lo, uint64_t live_hi)
{
    int m = s_mode;
    if (SPR_UNLIKELY(m == EM_UNREAD)) m = edge_mode_init();
    if (SPR_UNLIKELY(m != 7)) {
        if (m & EM_STATS) {
            const uint64_t n = __atomic_add_fetch(&s_st[stage].calls, 1, __ATOMIC_RELAXED);
            if (!(m & EM_CHECK) && stage == 0 && n % s_report_every == 0) edge_print("so far");
        }
        if (!(m >> stage & 1)) {
            if (m & EM_STATS) (void)__atomic_fetch_add(&s_st[stage].lifted, 1, __ATOMIC_RELAXED);
            return edge_run_lifted(ctx, csr, lifted);
        }
        if (m & EM_CHECK) return edge_check(ctx, ls, csr, region, lifted, stage, live_lo, live_hi);
    }
    if (stage == 0) return inf2_spu_native_edge_0d0a8(ctx, ls, csr, region);
    if (stage == 1) return inf2_spu_native_edge_0a798(ctx, ls, csr, region);
    if (stage == 2) return inf2_spu_native_edge_0a3c8(ctx, ls, csr, region);
    return region(ctx, ls, csr);
}

#else  /* no regions in this build: the wrappers are not compiled either */
uint32_t ps3_spu_hle_edge(spu_context* ctx, uint8_t* ls, uint32_t csr, ps3_edge_region_fn region,
                          ps3_edge_lifted_fn lifted, int stage, uint64_t live_lo, uint64_t live_hi)
{
    (void)ctx; (void)ls; (void)csr; (void)region; (void)lifted; (void)stage; (void)live_lo; (void)live_hi;
    return 0;
}
#endif
