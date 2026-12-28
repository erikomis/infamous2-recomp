/* j210_host.h: what spu_native_j210.c needs from the runtime, for the host tests (j210_replay.c, j210_fuzz.c) */
#ifndef J210_HOST_H
#define J210_HOST_H
#include <stdint.h>
#include <string.h>
#define spu_fa   spu_fa_lean
#define spu_fs   spu_fs_lean
#define spu_fm   spu_fm_lean
#define spu_fma  spu_fma_lean
#define spu_fms  spu_fms_lean
#define spu_fnms spu_fnms_lean
int j210h_ea_ok(uint32_t ea, uint32_t size);
#define spu_native_ea_ok j210h_ea_ok
uint32_t spu_native_atomic_add32(spu_context* ctx, uint32_t ea, uint32_t v);
void j210h_put(spu_context* ctx, uint32_t lsa, uint32_t ea, uint32_t size);
#define INF2_J210_PUT j210h_put
#endif
