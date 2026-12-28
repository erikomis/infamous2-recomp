/* spu_native_hook.c -- the region-side entry of the host-C SPU jobs that are not region code themselves.
 *
 * tools/apply_spu_regions.py (NATIVE) turns a region function into a call of a host function that gets the region
 * as its fallback. spu_hle_cull.c is region code and runs under the regions' float mode; the render-list builder
 * (spu_native_j204.c) is not: it uses the exact float helpers, which want the float mode of the lifted code. So this
 * file, compiled as region code, switches the mode around it, as every call out of a region does.
 *
 * The native does the whole function, `bi $lr` included: when it took the job, the next pc is the return address
 * in $lr. When it did not (off, an unmodelled job type, a range it refuses), the region runs. */
#include <stdint.h>

#include "spu_region.h"

typedef uint32_t (*inf2_region_fn)(spu_context* ctx, uint8_t* ls, uint32_t csr);
uint32_t inf2_spu_native_j204_12c60(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted);
uint32_t inf2_spu_native_edge_04448(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted);
uint32_t inf2_spu_native_edge_099e8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted);
uint32_t inf2_spu_native_edge_0c7b8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted);

#if SPU_REGIONS_OK && defined(__aarch64__)
int inf2_spu_native_j204(spu_context* ctx);
int inf2_spu_native_edge_dec(spu_context* ctx, uint8_t* ls, uint32_t csr);
int inf2_spu_native_edge_enc(spu_context* ctx, uint8_t* ls, uint32_t csr);
int inf2_spu_native_edge_idx(spu_context* ctx, uint8_t* ls);

uint32_t inf2_spu_native_j204_12c60(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    spr_csr(csr);                                   /* the native runs as non-region code does */
    const int done = inf2_spu_native_j204(ctx);
    spr_csr(SPR_CSR_RZ);
    if (done) {
        ctx->pc = ctx->gpr[0]._u32[0] & 0x3FFFCu;
        return (uint32_t)ctx->pc;
    }
    return lifted(ctx, ls, csr);
}

uint32_t inf2_spu_native_edge_04448(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    if (inf2_spu_native_edge_dec(ctx, ls, csr)) {
        ctx->pc = ctx->gpr[0]._u32[0] & 0x3FFFCu;
        return (uint32_t)ctx->pc;
    }
    return lifted(ctx, ls, csr);
}

uint32_t inf2_spu_native_edge_099e8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    if (inf2_spu_native_edge_enc(ctx, ls, csr)) {
        ctx->pc = 0x098B0u;
        return 0x098B0u;
    }
    return lifted(ctx, ls, csr);
}

uint32_t inf2_spu_native_edge_0c7b8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    if (inf2_spu_native_edge_idx(ctx, ls)) {
        ctx->pc = ctx->gpr[0]._u32[0] & 0x3FFFCu;
        return (uint32_t)ctx->pc;
    }
    return lifted(ctx, ls, csr);
}
#else
uint32_t inf2_spu_native_j204_12c60(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    return lifted(ctx, ls, csr);
}
uint32_t inf2_spu_native_edge_04448(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    return lifted(ctx, ls, csr);
}
uint32_t inf2_spu_native_edge_099e8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    return lifted(ctx, ls, csr);
}
uint32_t inf2_spu_native_edge_0c7b8(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    return lifted(ctx, ls, csr);
}
#endif
