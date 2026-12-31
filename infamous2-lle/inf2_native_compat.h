/* inf2_native_compat.h -- what new-marais-recomp-android's SPU natives (natives/spu/, MIT) expect
 * of its toolkit (spu_jobrec.h, native_float.h, spu_native_register), on OUR runtime. Include after
 * spu_context.h and spu_helpers.h.
 *
 * No job recorder here, so the replay half is constant-folded away; the game half is:
 *   spu_native_ea_ok          the guest arena bound and the DMA engine's guard, page by page
 *   spu_native_atomic_add32   GETLLAR into LS 0x80 / add / PUTLLC through the MFC command channel,
 *   spu_native_atomic_line    again on a lost reservation (as the job's own loops)
 *   float ops                 the exact *_lean forms (never SPU_APPROX_FLOAT: this file is not in
 *                             the approx source list), the SPU's own results
 */
#ifndef INF2_NATIVE_COMPAT_H
#define INF2_NATIVE_COMPAT_H
#include <stdint.h>
#include <string.h>
#include "spu_dma.h"
#include "vm.h"                  /* VM_TOTAL_SIZE: the guest arena vm_base reserves */

u128 spu_rdch(spu_context* ctx, uint32_t channel);
void spu_wrch(spu_context* ctx, uint32_t channel, u128 value);
void spu_wrch_mfc_cmd(spu_context* ctx, uint32_t v);
extern volatile unsigned g_spurt_on;

#ifdef SPU_APPROX_FLOAT
#error "the natives keep the SPU's exact float results: do not build them with SPU_APPROX_FLOAT"
#endif
#define spu_fa   spu_fa_lean
#define spu_fs   spu_fs_lean
#define spu_fm   spu_fm_lean
#define spu_fma  spu_fma_lean
#define spu_fms  spu_fms_lean
#define spu_fnms spu_fnms_lean

#define SPU_JOBREC_RECORD 1
#define g_spu_jobrec_mode 0
#define spu_native_dead_ls(lo, hi)      ((void)0)
#define spu_native_replay_end(ctx, ran) ((void)0)
#define spu_wrch_raw(ctx, ch, v)        ((void)0)
#define spu_rdch_raw(ctx, ch)           0u

/* A guest range the native may read or write through vm_base: inside the guest arena (vm.h's VM_TOTAL_SIZE
 * reservation), above the first 64 KB, and committed in every 64 KB page it touches. The DMA engine's own guard
 * (mfc_ea_range_committed) tests the first and the last page only, which covers its transfers (16 KB at most);
 * the native reads ranges up to 1 MB, so it asks page by page. */
static inline int spu_native_ea_ok(uint32_t ea, uint32_t size)
{
    if (__builtin_expect(ea < 0x10000u || size == 0 || (uint64_t)ea + size > (uint64_t)VM_TOTAL_SIZE, 0)) return 0;
    /* Fast path: mfc_ea_range_committed already tests both first and last 64 KB pages,
     * which covers 100% of touched pages whenever size <= 65536 (99.9%+ of calls). */
    if (__builtin_expect(size <= 65536u, 1))
        return mfc_ea_range_committed(ea, size);
    const uint64_t end = (uint64_t)ea + size;
    for (uint64_t a = ea; a < end; ) {
        const uint64_t next = (a | 0xFFFFull) + 1;
        const uint32_t n = (uint32_t)((next < end ? next : end) - a);
        if (!mfc_ea_range_committed(a, n)) return 0;
        a += n;
    }
    return 1;
}
static inline void inf2_nat_cmd(spu_context* ctx, uint32_t line, uint32_t cmd)
{
    ctx->mfc_lsa = 0x80; ctx->mfc_eal = line; ctx->mfc_size = 128;
    if (__builtin_expect((g_spurt_on & 32u) != 0u, 1)) {
        spu_wrch_mfc_cmd(ctx, cmd);
    } else {
        u128 v; memset(&v, 0, sizeof v); v._u32[0] = cmd;
        spu_wrch(ctx, MFC_Cmd, v);
    }
}
static inline uint32_t spu_native_atomic_add32(spu_context* ctx, uint32_t ea, uint32_t v)
{
    for (;;) {
        inf2_nat_cmd(ctx, ea & ~127u, 0xD0);                       /* GETLLAR */
        uint32_t be; memcpy(&be, ctx->ls + 0x80 + (ea & 127u), 4);
        const uint32_t old = __builtin_bswap32(be), nw = __builtin_bswap32(old + v);
        memcpy(ctx->ls + 0x80 + (ea & 127u), &nw, 4);
        inf2_nat_cmd(ctx, ea & ~127u, 0xB4);                       /* PUTLLC */
        if (ctx->atomic_stat == 0) return old;
    }
}
static inline uint32_t spu_native_atomic_line(spu_context* ctx, uint32_t ea, uint32_t (*fn)(uint8_t* line, void* arg), void* arg)
{
    for (;;) {
        inf2_nat_cmd(ctx, ea & ~127u, 0xD0);
        const uint32_t r = fn(ctx->ls + 0x80, arg);
        inf2_nat_cmd(ctx, ea & ~127u, 0xB4);
        if (ctx->atomic_stat == 0) return r;
    }
}
static inline unsigned long long inf2_nat_ticks(void)
{
#if defined(__aarch64__)
    unsigned long long t; __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t)); return t;
#else
    return 0;
#endif
}
#endif
