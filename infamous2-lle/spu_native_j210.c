/* spu_native_j210.c -- the culling-tree walker of inFAMOUS 2's visibility job (job 210, jobmod_867e5d2348b3_e2898,
 * LS 0x4358) as host C. Derived from SamiEnazi/infamous2-port natives/spu/job210_native.c
 * (github.com/SamiEnazi/infamous2-port, MIT, Copyright (c) 2026 Sami Enazi; his notice is at the end of this
 * header). The walk, the record model, the tests and the commit order are his; what differs here:
 *   - the float arithmetic is the region compiler's (spu_region.h: NEON under round toward zero + flush to zero,
 *     each operation checked, the exact form where a result reaches FLT_MAX), so the tests run at host speed;
 *   - the toolkit glue is ours (inf2_native_compat.h: the guest range guard, the atomics through the MFC command
 *     channel; mfc_do_transfer for the PUTs);
 *   - record types 10 (0x5570), 13 (0x49E8) and 14 (0x4980), which his walker declines, are modelled (type 10
 *     instruction for instruction: the inverse 3x3 by frest + fi + a Newton step, the plane length by frsqest);
 *   - the tests are always the native ones (his J210_MATH=1 default); the lifted-test staging is gone, so the
 *     walk writes nothing to local store; a plane tree deeper than his 64-entry stack, or cyclic, declines the job;
 *   - no x86 speculative paths (his SSE plane walk and *_spec forms);
 *   - none of his view tweaks (PS3RECOMP_SHADOW_LOD, J210_K*_SCALE): they change what is culled;
 *   - hardening against hostile guest values: every local-store range the job uses is checked whole, plane-tree
 *     links wrap inside the 256 KB as on the SPU, guest blocks go through spu_native_ea_ok (VM_TOTAL_SIZE,
 *     per-page committed), lengths in 64 bits, the event and record lists are capped (a block tree that pushes
 *     itself loops forever on the SPU; here it declines), a record cursor that is not 4-aligned declines;
 *   - a live check (mode 2) against the lifted walker.
 *
 * How it is reached: tools/apply_spu_regions.py (NATIVE) makes the job's region_04358 a call of
 * inf2_spu_native_j210_4358, entered in the regions' float mode, which falls back to the region (the lifted
 * walker) for any job it declines.
 *
 * What the walker does: byte-coded record streams (21 types: box / LOD tests, transforms, child references) found
 * by pointer-chasing through main memory; the visible type-7 records are counting-sorted into 248 buckets and PUT
 * to two heaps reserved with atomic adds. Phase 1 walks the whole tree reading the blocks straight from guest
 * memory and writes nothing (records to a native array, the lifted code's GETs / tag waits / flushes to an event
 * list); any record type or input it does not model declines (nothing written) and the lifted walker runs.
 * Phase 2 commits in the lifted code's order: buffer 2 and its header, every flush (sort, the two atomic
 * reservations, the header PUT and the entry PUTL), buffer 3's records, the profiler word, and the MFC channel
 * latches the lifted code leaves. The local store ranges the native does not leave as the lifted code does are
 * dead (his job replay): the BSS 0x6D60-0xE620 (zeroed by the job's wrapper at every call), the stack below the
 * walker's caller, the two DMA landing buffers (buf1+0x4000..0xC000) and the atomic line 0x80.
 *
 * PS3RECOMP_NATIVE_J210 = 0 off | 1 on | 2 live check: the native walks without writing, the lifted walker then
 * runs, and every PUT it makes (headers, entries) plus what it leaves in buffers 2 and 3 are compared with the
 * native's. Default: INF2_J210_DEFAULT (1 on Android). J210_STATS=<n>: a counter line every n calls.
 * PS3RECOMP_AB_PERIOD with PS3RECOMP_AB_SCOPE=new: in-run A/B of mode 1. The host test (tests/j210: replay of
 * captured jobs, the live check's compare, an ASan/UBSan fuzz) builds this file with INF2_J210_HOST_TEST.
 *
 * Sami Enazi's LICENSE (MIT): Permission is hereby granted, free of charge, to any person obtaining a copy of this
 * software and associated documentation files (the "Software"), to deal in the Software without restriction,
 * including without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the following
 * conditions: The above copyright notice and this permission notice shall be included in all copies or substantial
 * portions of the Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED,
 * INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE. */
#ifndef INF2_J210_DEFAULT
#if defined(__ANDROID__)
#define INF2_J210_DEFAULT 1
#else
#define INF2_J210_DEFAULT 0
#endif
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spu_region.h"

typedef uint32_t (*inf2_region_fn)(spu_context* ctx, uint8_t* ls, uint32_t csr);
uint32_t inf2_spu_native_j210_4358(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted);

#if SPU_REGIONS_OK && defined(__aarch64__)
#ifdef INF2_J210_HOST_TEST
#include "j210_host.h"              /* the host harness: guest memory, channels and transfers from a captured job */
#else
#pragma push_macro("spu_wrch")
#undef spu_wrch                     /* spu_region.h's macro: the header declares the function */
#include "inf2_native_compat.h"     /* spu_native_ea_ok, spu_native_atomic_add32 (its float names are not used here) */
#pragma pop_macro("spu_wrch")
#include "spu_dma.h"
#include "rsx_ab.h"                 /* toolkit libs/video: PS3RECOMP_AB_PERIOD, PS3RECOMP_AB_SCOPE=new */
#define INF2_J210_PUT(ctx, lsa, ea, size) mfc_do_transfer((ctx), (lsa), (ea), (size), 0x20)
#endif

extern uint8_t* vm_base;

#define STACK_MAX    384
#define BATCH        1792
#define SLOT_BYTES   0x4000u

static inline uint32_t R32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline uint16_t R16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
static inline int16_t S16(const uint8_t* p) { return (int16_t)R16(p); }
static inline void P32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static inline void P16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline V V4(uint32_t a, uint32_t b, uint32_t c, uint32_t d) { return spr_c(a, b, c, d); }
static inline V LQ(const uint8_t* p) { return vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p))); }     /* four big-endian words */
#define SPLAT(v, i) vdupq_laneq_u32((v), (i))
static inline V SPLW(uint32_t x) { return vdupq_n_u32(x); }
/* the float operations in the regions' model (spu_region.h: FPCR toward zero + flush to zero, the exact form where a
 * result reaches FLT_MAX or a compare's operand is beyond it): the SPU's results bit for bit */
#define FA(a, b)     spr_r_fa((a), (b))
#define FS(a, b)     spr_r_fs((a), (b))
#define FM(a, b)     spr_r_fm((a), (b))
#define FMA(a, b, c) spr_r_fma((a), (b), (c))
#define FMS(a, b, c) spr_r_fms((a), (b), (c))
#define FCGT(a, b)   spr_r_fcgt((a), (b))

typedef struct { uint32_t a, b, ea; uint16_t size; uint8_t lod; V m[4]; } Ent;     /* the BSS stack entry + its matrix */
typedef struct { V m[4]; uint32_t a, b, ea, size, lod, tag, landing; } Slot;         /* a landing slot */
typedef struct { uint32_t w8, w12; uint8_t key; } Rec;                                   /* a type-7 record (buffer 3: key, -, w8, w12) */
enum { EV_GET = 1, EV_WAIT = 2, EV_FLUSH = 3 };
typedef struct { uint8_t kind; uint32_t x0, x1, x2, x3; } Ev;

enum { FB_TYPE = 1, FB_EA = 2, FB_SIZE = 4, FB_KEY = 8, FB_TAIL = 16, FB_ZERO = 32, FB_MEM = 64, FB_DEEP = 128, FB_LS = 256 };
#define FB_NBITS 9

typedef struct {
    spu_context* ctx;
    uint8_t* ls;
    uint32_t buf1, planes, stream, buf3, buf2, t2, t1, tagA;
    V cam, K;
    int fallback;
    uint32_t bad_ea, bad_size, bad_type;
    /* walk state */
    V M[4];
    uint32_t a, b, lod;
    Ent stack[STACK_MAX];
    uint32_t nstack;
    Slot S[2];
    /* outputs */
    Rec* recs; uint32_t nrec, caprec;
    Ev* evs; uint32_t nev, capev;
    uint32_t batch0;            /* first record of the open batch */
} J;

static void ev_add(J* j, uint8_t kind, uint32_t x0, uint32_t x1, uint32_t x2, uint32_t x3)
{
    if (j->nev == j->capev) {
        const uint32_t cap = j->capev ? j->capev * 2 : 1024;
        /* ~10 MB, far above any captured job; a tree whose blocks push themselves (it loops forever on the SPU)
         * ends here instead of growing without bound */
        if (cap > (1u << 19)) { j->fallback |= FB_MEM; return; }
        Ev* n = (Ev*)realloc(j->evs, (size_t)cap * sizeof(Ev));
        if (!n) { j->fallback |= FB_MEM; return; }
        j->evs = n; j->capev = cap;
    }
    Ev* e = &j->evs[j->nev++]; e->kind = kind; e->x0 = x0; e->x1 = x1; e->x2 = x2; e->x3 = x3;
}

/* 0x66F8 decode_aabb, lean path: the packed AABB at p[0..7] -> mn, mx */
static void decode_aabb(const uint8_t* p, V* mn, V* mx)
{
    const V sA = SPLW(p[0]), sB = SPLW(p[4]);
    const int32_t cx = (int8_t)p[1], cy = (int8_t)p[2], cz = (int8_t)p[3];
    const V c = spr_csflt(spr_shl(V4((uint32_t)cx, (uint32_t)cy, (uint32_t)cz, (uint32_t)cz), sA), 155);
    const V e = spr_csflt(spr_shl(V4(p[5], p[6], p[7], p[7]), sB), 155);
    *mx = FA(c, e);
    *mn = FS(c, e);
}

/* positions: int16 x4.0 (types 3/4/5) or three floats (12 at +8, 17 at +4) */
static inline V pos_i16(const uint8_t* q)
{
    const V v = spr_csflt(V4((uint32_t)(int32_t)S16(q), (uint32_t)(int32_t)S16(q + 2), (uint32_t)(int32_t)S16(q + 4), 0), 155);
    return FM(v, SPLW(0x40800000u));
}

static inline V SEL3(V a, V b) { return vcopyq_laneq_u32(a, 3, b, 3); }       /* selb(a, b, fsmbi(0x000F)) */
static inline V SEL2(V a, V b) { return vcopyq_laneq_u32(a, 2, b, 2); }       /* selb(a, b, fsmbi(0x00F0)) */
static inline V SEL1(V a, V b) { return vcopyq_laneq_u32(a, 1, b, 1); }       /* selb(a, b, fsmbi(0x0F00)) */
#define ROT(v, w) vextq_u32((v), (v), (w))                                        /* rotqbyi(v, 4w) */
static inline V HSUM(V v) { return FA(FA(v, ROT(v, 1)), ROT(v, 2)); }            /* fa(fa(v, shufb 0x6B60), shufb 0x6B70) */
static inline int GT0(V a, V b) { return vgetq_lane_u32(FCGT(a, b), 0) != 0; }  /* lane 0 of fcgt */
#define F_ONE  0x3F800000u
#define F_HALF 0x3F000000u

/* 0x6650 xform_aabb */
static void nat_xform(const V mnL, const V mxL, const V* R, V* mn, V* mx)
{
    const V c = FM(FA(mnL, mxL), SPLW(F_HALF));
    const V e = FS(mxL, c);
    const V c1 = SEL3(c, SPLW(F_ONE));
    const V t = FMA(R[2], SPLAT(c1, 2), FMA(R[1], SPLAT(c1, 1), FM(R[0], SPLAT(c1, 0))));
    const V wc = FA(t, R[3]);
    const V abs = vdupq_n_u32(0x7FFFFFFFu);
    const V A0 = vandq_u32(R[0], abs), A1 = vandq_u32(R[1], abs), A2 = vandq_u32(R[2], abs);
    const V we = FMA(SPLAT(e, 2), A2, FMA(SPLAT(e, 0), A0, FM(SPLAT(e, 1), A1)));
    *mx = FA(wc, we);
    *mn = FS(wc, we);
}

/* the plane tree's nodes: 16-aligned (checked at the job's start for the root; every link is a multiple of 32),
 * so a node and the two words at +0x10 / +0x14 lie inside the local store */
static inline uint32_t NODE(uint32_t n) { return n & (SPU_LS_MASK & ~15u); }
/* a node's link word at +0x10 / +0x14: the SPU loads its quad at (node + 0x10) & LS mask, so a node in the last
 * quad of the local store reads its links from the first one */
static inline uint32_t LINK(const uint8_t* base, uint32_t node, uint32_t off) { return R32(base + ((node + off) & (SPU_LS_MASK & ~3u))); }

/* 0x6220 planes_visible (0x644C loop): 1 = not rejected, 0 = rejected; -1 = its 64-deep local stack would overflow */
static int nat_planes(J* j, const V mn, const V mx)
{
    const uint8_t* base = j->ls;
    const uint32_t count = R32(base + j->buf1 + 0x30);
    if (count == 0) return 1;
    const V mn1 = SEL3(mn, SPLW(F_ONE)), mx1 = SEL3(mx, SPLW(F_ONE));
    uint32_t n[4];
    n[0] = j->planes;
    for (int k = 1; k < 4; k++) n[k] = NODE(n[k - 1] + 32u * LINK(base, n[k - 1], 0x14));
    for (int k = 0; k < 4; k++) {
        const V P = LQ(base + n[k]);
        const V a = FM(P, mx1), b = FM(P, mn1);
        const V g = FCGT(b, a);
        const V hi = spr_selb(a, b, g);
        if (GT0(SPLAT(P, 3), FA(FA(SPLAT(hi, 0), SPLAT(hi, 1)), SPLAT(hi, 2)))) return 0;
    }
    uint32_t node = NODE(n[3] + 32u * LINK(base, n[3], 0x14));
    uint32_t stack[64];
    int sp = 0;
    for (uint32_t guard = 0; guard < (1u << 20); guard++) {
        const V P = LQ(base + node);
        const V a = FM(P, mn), b = FM(P, mx);
        const V g = FCGT(a, b);
        const V hi = spr_selb(b, a, g), lo = spr_selb(a, b, g);
        const V hs = FA(FA(SPLAT(hi, 0), SPLAT(hi, 1)), SPLAT(hi, 2));
        const V lsum = FA(FA(SPLAT(lo, 0), SPLAT(lo, 1)), SPLAT(lo, 2));
        const V d = FS(SEL1(lsum, hs), SPLAT(P, 3));
        const V zero = SPLW(0);
        if (!GT0(SPLAT(d, 0), zero)) {                                   /* not wholly in front */
            const uint32_t c = LINK(base, node, 0x10);
            if (GT0(zero, SPLAT(d, 1))) {                                /* wholly behind: down, or pop */
                node = NODE(node + 32u * c);
                if (c) continue;
                if (sp == 0) return 0;
                node = stack[--sp];
                continue;
            }
            if (c) { if (sp >= 64) return -1; stack[sp++] = NODE(node + 32u * c); }
        }
        const uint32_t sib = LINK(base, node, 0x14);
        if (sib == 0) return 1;
        node = NODE(node + 32u * sib);
    }
    return -1;                                                           /* a cyclic plane tree: the lifted test decides */
}

/* 0x4030 aabb_visible lean path: 1 = visible, 0 = culled, -1 = not modelled (the job declines) */
static int nat_visible(J* j, const V mnL, const V mxL, const V* M)
{
    V mn, mx;
    nat_xform(mnL, mxL, M, &mn, &mx);
    const V K = j->K;
    if (j->ls[j->buf1 + 0x81] != 0) {
        const V thr = SPLAT(K, 3);
        if (GT0(thr, SPLAT(mx, 2))) return 0;
        const V z = GT0(thr, SPLAT(mn, 2)) ? thr : SPLAT(mn, 2);
        mn = SEL2(mn, z);
    }
    const V d = FS(mx, mn);
    const V S2 = SPLAT(HSUM(FM(d, d)), 0);
    if (GT0(ROT(K, 1), S2)) return 0;
    const V c2 = FA(mn, mx);
    const V K2 = ROT(K, 2);
    if (GT0(K2, SPLW(0))) {
        V v = FMS(c2, SPLW(F_HALF), j->cam);
        v = SEL2(v, FM(SPLAT(v, 2), SPLAT(K, 0)));
        const V D = SPLAT(HSUM(FM(v, v)), 0);
        if (GT0(FM(D, K2), S2)) return 0;
    }
    const int r = nat_planes(j, mn, mx);
    return r < 0 ? -1 : (r & 0xFF) != 0;
}

/* 0x5E20 lod_inside: 1 = inside */
static int nat_lod(J* j, uint32_t idx, const V p)
{
    if (!((j->lod & 255u) > (idx & 255u))) return 1;
    const uint32_t R = R32(j->ls + j->buf1 + 0x54 + 4u * (idx & 255u));
    const V* M = j->M;
    const V t = FMA(M[2], SPLAT(p, 2), FMA(M[1], SPLAT(p, 1), FM(M[0], SPLAT(p, 0))));
    V v = FS(FA(t, M[3]), j->cam);
    v = SEL2(v, FM(SPLAT(v, 2), SPLAT(j->K, 0)));
    const V D = SPLAT(HSUM(FM(v, v)), 0);
    return GT0(FM(SPLW(R), SPLW(R)), D);
}

static int aabb_visible(J* j, const uint8_t* p, const V* Mrows)
{
    V mn, mx; decode_aabb(p, &mn, &mx);
    const int v = nat_visible(j, mn, mx, Mrows);
    if (__builtin_expect(v < 0, 0)) { j->fallback |= FB_DEEP; return 0; }
    return v;
}

/* ---------------- the stack (0x4278 push, 0x5EE8 pop + GET) ---------------- */
static void push(J* j, uint32_t size, uint32_t ea, uint32_t a, uint32_t b, const V* m, uint32_t lod)
{
    size &= 0xFFFFu;
    if (size == 0) return;
    const uint32_t n = j->nstack;
    if (n > STACK_MAX - 1) return;                          /* silent drop, as the lifted push */
    Ent* e = &j->stack[n];
    e->a = a; e->b = b; e->ea = ea; e->size = (uint16_t)size; e->lod = (uint8_t)lod;
    memcpy(e->m, m, sizeof e->m);
    j->nstack = n + 1;
}

static int pop_get(J* j, Slot* s)
{
    if (j->nstack == 0) return 0;
    const Ent* e = &j->stack[--j->nstack];
    s->ea = e->ea; s->size = e->size; s->lod = e->lod; s->a = e->a; s->b = e->b;
    memcpy(s->m, e->m, sizeof s->m);
    const uint32_t lsa = s->landing, eal = e->ea & ~15u;
    const uint32_t sz = ((e->ea & 15u) + (uint32_t)e->size + 15u) & ~15u;     /* <= 0x10010: no wrap */
    if (sz > SLOT_BYTES) { j->fallback |= FB_SIZE; j->bad_size = sz; return 1; }
    if (!spu_native_ea_ok(eal, sz)) { if (!(j->fallback & FB_EA)) { j->bad_ea = eal; j->bad_size = sz; } j->fallback |= FB_EA; return 1; }
    ev_add(j, EV_GET, lsa, eal, sz, s->tag);
    return 1;
}

/* ---------------- records ---------------- */
static void emit(J* j, uint8_t key, uint32_t w8, uint32_t w12)
{
    if (key >= 248) { j->fallback |= FB_KEY; return; }
    if (j->nrec - j->batch0 + 1 > BATCH) {                  /* the 1793rd: flush the 1792 first */
        ev_add(j, EV_FLUSH, j->batch0, j->nrec, 0, 0);
        j->batch0 = j->nrec;
    }
    if (j->nrec == j->caprec) {
        const uint32_t cap = j->caprec ? j->caprec * 2 : 4096;
        if (cap > (1u << 20)) { j->fallback |= FB_MEM; return; }     /* 12 MB */
        Rec* n = (Rec*)realloc(j->recs, (size_t)cap * sizeof(Rec));
        if (!n) { j->fallback |= FB_MEM; return; }
        j->recs = n; j->caprec = cap;
    }
    Rec* r = &j->recs[j->nrec++]; r->key = key; r->w8 = w8; r->w12 = w12;
}

/* one record at cur (end: the block's end); returns the next cursor, or NULL to decline */
static const uint8_t* record(J* j, const uint8_t* cur, const uint8_t* end)
{
    static const uint8_t need[21] = { 4, 12, 16, 12, 16, 24, 24, 8, 8, 4, 24, 72, 20, 28, 28, 12, 8, 16, 8, 24, 8 };
    const uint8_t t = cur[0];
    if (t > 20) { j->fallback |= FB_TYPE; j->bad_type = t; return NULL; }
    if ((size_t)(end - cur) < need[t]) { j->fallback |= FB_TAIL; return NULL; }   /* the lifted code would read stale LS past the block */
    if ((uintptr_t)cur & 3u) { j->fallback |= FB_TAIL; return NULL; }   /* the SPU reads a field crossing a quad from that quad's start */
    const uint32_t lod = j->lod, idx = cur[1], minlod = idx < lod ? idx : lod;
    switch (t) {
    case 0: {
        const uint32_t s = R16(cur + 2);
        if (!s) { j->fallback |= FB_ZERO; return NULL; }
        if ((size_t)(end - cur) < s) return end;            /* past the block: the loop ends there */
        return cur + s;
    }
    case 1: {
        const int v = aabb_visible(j, cur + 4, j->M);
        if (j->fallback) return NULL;
        if (v) return cur + 12;
        const size_t s = 12u + R16(cur + 2);
        return (size_t)(end - cur) < s ? end : cur + s;
    }
    case 2:
        if (aabb_visible(j, cur + 4, j->M)) push(j, R16(cur + 2), R32(cur + 12), j->a, j->b, j->M, lod);
        return j->fallback ? NULL : cur + 16;
    case 3: {
        if (nat_lod(j, idx, pos_i16(cur + 2))) return cur + 12;
        const size_t s = 12u + R16(cur + 8);
        return (size_t)(end - cur) < s ? end : cur + s;
    }
    case 4:
        if (nat_lod(j, idx, pos_i16(cur + 2))) push(j, R16(cur + 8), R32(cur + 12), j->a, j->b, j->M, minlod);
        return cur + 16;
    case 5:
        if (nat_lod(j, idx, pos_i16(cur + 2))) push(j, R16(cur + 8), R32(cur + 12), j->a, j->b, j->M, minlod);
        else push(j, R16(cur + 20), R32(cur + 16), j->a, j->b, j->M, lod);
        return cur + 24;
    case 7:
        emit(j, cur[1], j->a + 16u * R16(cur + 2), j->b);
        return cur + 8;
    case 10: {
        /* 0x5570, instruction for instruction: the point (w8, w12, w16) through the inverse of the current 3x3
         * (adjugate / determinant, the reciprocal by frest + fi + one Newton step), a plane (x', y', z',
         * w20 + row3 . p'), normalized when its length^2 > 0x0DA2425F (frsqest + fi + one step), dotted with the
         * camera; behind it (< 0) with bit 32 of buf1 + 0x38 set: skipped, else the near push */
        const V M0 = j->M[0], M1 = j->M[1], M2 = j->M[2], M3 = j->M[3];
        const V zero = SPLW(0), one = SPLW(F_ONE), m3 = V4(~0u, ~0u, ~0u, 0), mw = V4(0, 0, 0, ~0u);
#define YZXX(v)   __builtin_shufflevector((v), (v), 1, 2, 0, 0)
#define HI(a, b)  vzip1q_u32((a), (b))
#define LO(a, b)  vzip2q_u32((a), (b))
#define R1(v)     vextq_u32((v), (v), 1)
#define R2(v)     vextq_u32((v), (v), 2)
        const V y1 = YZXX(M1), y0 = YZXX(M0), y2 = YZXX(M2);
        const V c01 = spr_r_fnms(M1, y0, FM(M0, y1)), c20 = spr_r_fnms(M0, y2, FM(M2, y0)), c12 = spr_r_fnms(M2, y1, FM(M1, y2));
        const V nM3 = veorq_u32(M3, SPLW(0x80000000u));
        const V a01 = YZXX(c01), a20 = YZXX(c20), a12 = YZXX(c12);
        const V d3 = FM(a01, M2);
        const V t0 = HI(a12, a01), t1 = HI(a20, zero), t2 = LO(a12, a01), t3 = LO(a20, zero);
        const V col0 = HI(t0, t1), col1 = LO(t0, t1), col2 = HI(t2, t3);
        const V det = SPLAT(FA(FA(d3, R1(d3)), R2(d3)), 0);
        const V tr = FMA(col2, SPLAT(nM3, 2), FMA(col1, SPLAT(nM3, 1), FM(col0, SPLAT(nM3, 0))));
        const V e = spr_fi(det, spr_frest(det));
        const V inv = vandq_u32(FMA(spr_r_fnms(e, det, one), e, e), m3);
        const V i1 = vandq_u32(FM(col1, inv), m3), i0 = vandq_u32(FM(col0, inv), m3), i2 = vandq_u32(FM(col2, inv), m3);
        const V itr = spr_selb(FMA(tr, inv, V4(0, 0, 0, F_ONE)), one, mw);
        const V u0 = HI(i0, i2), u1 = HI(i1, itr), u2 = LO(i0, i2), u3 = LO(i1, itr);
        const V row0 = HI(u0, u1), row1 = LO(u0, u1), row2 = HI(u2, u3);
        const V lp = FMA(row2, SPLW(R32(cur + 16)), FMA(row1, SPLW(R32(cur + 12)), FM(row0, SPLW(R32(cur + 8)))));
        const V q = FM(spr_selb(M3, one, mw), vandq_u32(lp, m3));
        const V pl = spr_selb(lp, FA(SPLW(R32(cur + 20)), SPLAT(FA(FA(q, R1(q)), R2(q)), 0)), mw);
        const V sq = FM(pl, pl);
        const V l2 = SPLAT(FA(FA(sq, R1(sq)), R2(sq)), 0);
        const V big = FCGT(l2, SPLW(0x0DA2425Fu));
        const V g = spr_fi(l2, spr_frsqest(l2));
        const V rs = FMA(spr_r_fnms(l2, FM(g, g), one), FM(g, SPLW(F_HALF)), g);
        const V n = spr_selb(pl, vandq_u32(big, FM(pl, rs)), big);
        const V dc = FM(n, j->cam);
        const V side = FS(SPLAT(FA(FA(dc, R1(dc)), R2(dc)), 0), SPLAT(n, 3));
#undef YZXX
#undef HI
#undef LO
#undef R1
#undef R2
        if (GT0(zero, side) && (R32(j->ls + j->buf1 + 0x38) & 32u)) return cur + 24;
        push(j, R16(cur + 2), R32(cur + 4), j->a, j->b, j->M, lod);
        return j->fallback ? NULL : cur + 24;
    }
    case 11: {
        /* 0x4F10 lean: N = local 3x4 (m0..m11 at +16) x M */
        const V* P = j->M;
        V m[12];
        for (int i = 0; i < 12; i++) m[i] = SPLW(R32(cur + 16 + 4 * i));
        V N[4];
        N[0] = FMA(P[2], m[2], FMA(P[1], m[1], FM(P[0], m[0])));
        N[1] = FMA(P[2], m[5], FMA(P[1], m[4], FM(P[0], m[3])));
        N[2] = FMA(P[2], m[8], FMA(P[1], m[7], FM(P[0], m[6])));
        N[3] = FA(FMA(P[2], m[11], FMA(P[1], m[10], FM(P[0], m[9]))), P[3]);
        if (cur[1] != 0 && !aabb_visible(j, cur + 64, N)) return j->fallback ? NULL : cur + 72;
        if (j->fallback) return NULL;
        push(j, R16(cur + 2), R32(cur + 4), R32(cur + 8), R32(cur + 12), N, lod);
        return cur + 72;
    }
    case 12: {
        const V p = V4(R32(cur + 8), R32(cur + 12), R32(cur + 16), R32(cur + 16));
        if (nat_lod(j, idx, p)) push(j, R16(cur + 2), R32(cur + 4), j->a, j->b, j->M, minlod);
        return cur + 20;
    }
    case 14: {
        /* 0x4980: bit (cur[26] & 127) of the 128-bit mask at buf1 + 0x10 (cur[26] < 128) or + 0x20 (a big-endian
         * quad, bit 0 = its last byte's low bit); clear: the far push (0x5A78), set: type 13 */
        const uint32_t bit = cur[26];
        const uint8_t* q = j->ls + j->buf1 + 0x10u + 16u * (bit >> 7);
        if (!(q[15 - ((bit & 127u) >> 3)] >> (bit & 7u) & 1u)) {
            push(j, R16(cur + 24), R32(cur + 20), j->a, j->b, j->M, lod);
            return j->fallback ? NULL : cur + 28;
        }
    }   /* fall through */
    case 13: {
        /* 0x49E8: the detail test on (w8, w12, w16, w16); inside: the near push (0x5808), else the far one (0x4A70) */
        const V p = V4(R32(cur + 8), R32(cur + 12), R32(cur + 16), R32(cur + 16));
        if (nat_lod(j, idx, p)) push(j, R16(cur + 2), R32(cur + 4), j->a, j->b, j->M, minlod);
        else push(j, R16(cur + 24), R32(cur + 20), j->a, j->b, j->M, lod);
        return j->fallback ? NULL : cur + 28;
    }
    case 17: {
        const V p = V4(R32(cur + 4), R32(cur + 8), R32(cur + 12), R32(cur + 12));
        if (nat_lod(j, idx, p)) return cur + 16;
        const size_t s = 16u + R16(cur + 2);
        return (size_t)(end - cur) < s ? end : cur + s;
    }
    case 18:
        if (R32(cur + 4)) push(j, (uint32_t)cur[1] * cur[3] + 8u, R32(cur + 4), j->a, j->b, j->M, 7);
        return cur + 8;
    default:
        j->fallback |= FB_TYPE; j->bad_type = t;
        return NULL;
    }
}

static int walk(J* j)
{
    j->M[0] = V4(F_ONE, 0, 0, 0); j->M[1] = V4(0, F_ONE, 0, 0); j->M[2] = V4(0, 0, F_ONE, 0); j->M[3] = V4(0, 0, 0, F_ONE);
    j->a = j->b = 0; j->lod = 7;
    j->nstack = 0; j->nrec = 0; j->batch0 = 0; j->nev = 0;
    j->S[0].landing = j->buf1 + 0x4000u; j->S[0].tag = j->t1;
    j->S[1].landing = j->buf1 + 0x8000u; j->S[1].tag = j->tagA;
    const uint32_t L = R32(j->ls + j->buf1 + 0x34);
    if ((uint64_t)j->stream + L > SPU_LS_SIZE) { j->fallback |= FB_SIZE; return 0; }
    const uint8_t* cur = j->ls + j->stream;
    const uint8_t* end = cur + L;
    int pending = 0, cur_slot = 1;
    for (;;) {
        while (end > cur) {
            cur = record(j, cur, end);
            if (!cur || j->fallback) return 0;
        }
        if (!pending) { if (!pop_get(j, &j->S[cur_slot])) break; }
        const int other = 1 - cur_slot;
        pending = pop_get(j, &j->S[other]);
        if (j->fallback) return 0;
        const Slot* s = &j->S[cur_slot];
        j->a = s->a; j->b = s->b; j->lod = s->lod;
        memcpy(j->M, s->m, sizeof j->M);
        ev_add(j, EV_WAIT, 1u << (s->tag & 31), 0, 0, 0);
        cur = vm_base + s->ea;                              /* checked by pop_get: [ea, ea + size) is committed guest memory */
        end = cur + s->size;
        cur_slot = other;
    }
    if (j->nrec > j->batch0) ev_add(j, EV_FLUSH, j->batch0, j->nrec, 1, 0);
    return !j->fallback;
}

/* ---------------- phase 2 ---------------- */
static void latch(J* j, uint32_t ch, uint32_t v)
{
    u128 x; memset(&x, 0, sizeof x); x._u32[0] = v;
    spu_wrch(j->ctx, ch, x);
}

static void tag_wait(J* j, uint32_t mask)
{
    latch(j, MFC_WrTagMask, mask);
    latch(j, MFC_WrTagUpdate, 1);
    (void)spu_rdch(j->ctx, MFC_RdTagStat);
}

/* 0x6050 counting sort of records [r0, r1) into H = b2+0x180 (table at +16) and OUT = b2+0x380 (b2: buffer 2) */
static void sort_batch(const J* j, uint8_t* b2, uint32_t r0, uint32_t r1)
{
    uint8_t* H = b2 + 0x180;
    uint8_t* OUT = b2 + 0x380;
    uint16_t hist[248];
    memset(hist, 0, sizeof hist);
    for (uint32_t i = r0; i < r1; i++) hist[j->recs[i].key]++;
    uint16_t s = 0;
    for (int k = 0; k < 248; k++) { P16(H + 16 + 2 * k, s); s = (uint16_t)(s + hist[k]); }
    for (uint32_t i = r0; i < r1; i++) {
        const Rec* r = &j->recs[i];
        uint8_t* h = H + 16 + 2 * r->key;
        const uint16_t p = R16(h);                          /* < r1 - r0 <= BATCH */
        P16(h, (uint16_t)(p + 1));
        P32(OUT + 8u * p, r->w8);
        P32(OUT + 8u * p + 4, r->w12);
    }
}
static void put_b3(const J* j, uint8_t* ls, uint32_t r0, uint32_t r1)
{
    for (uint32_t i = 0; i < r1 - r0; i++) {
        uint8_t* p = ls + j->buf3 + 16u * i;
        p[0] = j->recs[r0 + i].key; P32(p + 8, j->recs[r0 + i].w8); P32(p + 12, j->recs[r0 + i].w12);
    }
}

static void flush(J* j, uint32_t r0, uint32_t r1)
{
    spu_context* ctx = j->ctx;
    uint8_t* ls = j->ls;
    const uint32_t n = r1 - r0;
    tag_wait(j, 1u << (j->t2 & 31));
    put_b3(j, ls, r0, r1);                                  /* buffer 3 holds the batch as the lifted code wrote it */
    sort_batch(j, ls + j->buf2, r0, r1);
    const uint32_t hdr = spu_native_atomic_add32(ctx, R32(ls + j->buf1 + 0x44), 512);
    if (hdr + 512u > R32(ls + j->buf1 + 0x48) || hdr == 0) return;   /* the batch is dropped (u32 compare, as the SPU's) */
    const uint32_t bytes = (n * 8u + 127u) & ~127u;
    uint32_t ent = spu_native_atomic_add32(ctx, R32(ls + j->buf1 + 0x4C), bytes);
    if (ent + bytes > R32(ls + j->buf1 + 0x50)) ent = 0;
    if (ent == 0) memset(ls + j->buf2 + 0x190, 0, 496);
    P32(ls + j->buf2 + 0x188, ent);
    /* the header PUT (0x5B60): LSA buf2+0x180, EA hdr, 512 bytes, tag t2 */
    latch(j, MFC_LSA, j->buf2 + 0x180); latch(j, MFC_EAL, hdr);
    latch(j, MFC_Size, 512); latch(j, MFC_TagID, j->t2);
    INF2_J210_PUT(ctx, j->buf2 + 0x180, hdr, 512);
    if (ent) {
        /* the entry PUTL (0x6500): list at buf2+0xE0, one element per 16 KB */
        uint32_t rem = bytes, ea = ent, k = 0, lsa = j->buf2 + 0x380;
        while (rem) {
            const uint32_t c = rem > 16384u ? 16384u : rem;
            P32(ls + j->buf2 + 0xE0 + 8 * k, c); P32(ls + j->buf2 + 0xE0 + 8 * k + 4, ea);
            INF2_J210_PUT(ctx, lsa, ea, c);
            ea += c; lsa += c; rem -= c; k++;
        }
        latch(j, MFC_LSA, j->buf2 + 0x380); latch(j, MFC_EAL, j->buf2 + 0xE0);
        latch(j, MFC_Size, 8 * k); latch(j, MFC_TagID, j->t2);
    }
}

static void commit(J* j)
{
    uint8_t* ls = j->ls;
    memset(ls + j->buf2, 0, 384);
    const uint32_t d0 = spu_rdch(j->ctx, SPU_RdDec)._u32[0];
    P32(ls + j->buf2 + 0x180, R32(ls + j->buf1 + 0x3C));
    P32(ls + j->buf2 + 0x184, R32(ls + j->buf1 + 0x40));
    ls[j->buf2 + 0x18C] = ls[j->buf1 + 0x80];
    P16(ls + j->buf2 + 0x18E, 0);
    for (uint32_t i = 0; i < j->nev; i++) {
        const Ev* e = &j->evs[i];
        if (e->kind == EV_GET) {
            latch(j, MFC_LSA, e->x0); latch(j, MFC_EAL, e->x1);
            latch(j, MFC_Size, e->x2); latch(j, MFC_TagID, e->x3);
        } else if (e->kind == EV_WAIT) {
            tag_wait(j, e->x0);
        } else {
            flush(j, e->x0, e->x1);
        }
    }
    const uint32_t d1 = spu_rdch(j->ctx, SPU_RdDec)._u32[0];
    P32(ls + j->buf2, R32(ls + j->buf2) + (~d1 - (~d0 + 2u)));
}

/* ---------------- the job's arguments ---------------- */
/* The local-store ranges the job uses, each whole inside the 256 KB (the SPU would wrap; the native declines):
 * buf1 .. +0xC000 (inputs, the LOD radii at +0x54, the landing buffers), buf2 .. +0x380 + one batch of entries,
 * buf3 .. one batch of 16-byte records, the plane tree's root 16-aligned. */
static int job_args(J* j, spu_context* ctx)
{
    j->ctx = ctx; j->ls = ctx->ls;
    j->buf1 = ctx->gpr[3]._u32[0] & SPU_LS_MASK; j->planes = ctx->gpr[4]._u32[0] & SPU_LS_MASK;
    j->stream = ctx->gpr[5]._u32[0] & SPU_LS_MASK; j->buf3 = ctx->gpr[6]._u32[0] & SPU_LS_MASK;
    j->buf2 = ctx->gpr[7]._u32[0] & SPU_LS_MASK; j->t2 = ctx->gpr[8]._u32[0];
    j->t1 = ctx->gpr[10]._u32[0]; j->tagA = ctx->gpr[11]._u32[0];
    j->fallback = 0; j->bad_type = 0; j->bad_ea = 0; j->bad_size = 0;
    if (ctx->gpr[9]._u32[0] != ctx->gpr[3]._u32[0]) return 0;     /* the landing buffers are r9-relative (0x4440): r9 = r3 at 0x5DEC */
    if ((j->buf1 & 15u) || (j->planes & 15u) || (j->buf2 & 15u) || (j->buf3 & 15u)) return 0;
    if ((uint64_t)j->buf1 + 0xC000u > SPU_LS_SIZE) return 0;
    if ((uint64_t)j->buf2 + 0x380u + 8u * BATCH + 128u > SPU_LS_SIZE) return 0;
    if ((uint64_t)j->buf3 + 16u * BATCH > SPU_LS_SIZE) return 0;
    j->cam = LQ(j->ls + j->buf1);
    j->K = LQ(j->ls + j->buf1 + 0x70);
    return 1;
}

/* ---------------- the live check (mode 2) ---------------- */
typedef struct { uint32_t ea, size, off; } Put;
typedef struct {
    int on;
    Put* puts; uint32_t nput, capput;
    uint8_t* data; uint32_t dlen, dcap;
    int over;
} Cap;
static _Thread_local Cap t_cap;
static void (*s_prev_put)(uint32_t ea, uint32_t size);
static void j210_put_hook(uint32_t ea, uint32_t size)
{
    Cap* c = &t_cap;
    if (c->on && !c->over) {
        if (size > 0x4000u || !spu_native_ea_ok(ea, size)) c->over = 1;
        else {
            if (c->nput == c->capput) {
                const uint32_t cap = c->capput ? 2 * c->capput : 64;
                Put* n = (Put*)realloc(c->puts, (size_t)cap * sizeof(Put));
                if (!n) c->over = 1; else { c->puts = n; c->capput = cap; }
            }
            if (!c->over && c->dlen + size > c->dcap) {
                const uint32_t cap = c->dcap ? 2 * c->dcap : (1u << 20);
                uint8_t* n = cap <= (64u << 20) ? (uint8_t*)realloc(c->data, cap) : 0;
                if (!n) c->over = 1; else { c->data = n; c->dcap = cap; }
            }
            if (!c->over && c->dlen + size <= c->dcap) {
                memcpy(c->data + c->dlen, vm_base + ea, size);
                c->puts[c->nput].ea = ea; c->puts[c->nput].size = size; c->puts[c->nput].off = c->dlen;
                c->nput++; c->dlen += size;
            } else c->over = 1;
        }
    }
    void (*p)(uint32_t, uint32_t) = s_prev_put;
    if (p && p != j210_put_hook) p(ea, size);
}

static unsigned long long s_cmp, s_bad, s_unmatched, s_over;

/* the lifted walker ran with its PUTs captured: compare them, and buffers 2 / 3 as it left them, with the native's
 * walk. e2 = buffer 2's 0x180..0x3B80 at entry (the stale bytes the PUTs carry). 0 = same. */
static _Thread_local char t_why[200];                        /* the first difference, for the log */
static _Thread_local uint8_t t_pre[0x180];                   /* buffer 2's first 0x180 bytes before the lifted run */
static int first_diff(const uint8_t* a, const uint8_t* b, uint32_t n) { for (uint32_t i = 0; i < n; i++) if (a[i] != b[i]) return (int)i; return -1; }
static int j210_compare(J* j, const uint8_t* e2)
{
    t_why[0] = 0;
    const Cap* c = &t_cap;
    if (c->over) { s_over++; return 0; }
    uint32_t nflush = 0, nhdr = 0;
    for (uint32_t i = 0; i < j->nev; i++) nflush += j->evs[i].kind == EV_FLUSH;
    for (uint32_t i = 0; i < c->nput; i++) nhdr += c->puts[i].size == 512;
    if (nhdr != nflush) { s_unmatched++; return 0; }        /* a dropped batch (heap full): not comparable */
    static _Thread_local uint8_t* b2;                        /* buffer 2 as the native would leave it, 0x3C00 bytes */
    if (!b2) { b2 = (uint8_t*)malloc(0x3C00); if (!b2) return 0; }
    memset(b2, 0, 0x180);
    memcpy(b2 + 0x180, e2, 0x3A00);
    P32(b2 + 0x180, R32(j->ls + j->buf1 + 0x3C));
    P32(b2 + 0x184, R32(j->ls + j->buf1 + 0x40));
    b2[0x18C] = j->ls[j->buf1 + 0x80];
    P16(b2 + 0x18E, 0);
    uint32_t pi = 0, last0 = 0, last1 = 0;
    uint8_t lst[0x180];                                      /* buffer 2's first 0x180 bytes: zero but the last PUTL list at +0xE0 */
    memset(lst, 0, sizeof lst);
    for (uint32_t i = 0; i < j->nev; i++) {
        const Ev* e = &j->evs[i];
        if (e->kind != EV_FLUSH) continue;
        const uint32_t n = e->x1 - e->x0, bytes = (n * 8u + 127u) & ~127u;
        sort_batch(j, b2, e->x0, e->x1);
        while (pi < c->nput && c->puts[pi].size != 512) pi++;
        if (pi >= c->nput) return 10;
        const uint8_t* h = c->data + c->puts[pi].off;
        const uint32_t ent = R32(h + 8);
        if (ent == 0) memset(b2 + 0x190, 0, 496);
        P32(b2 + 0x188, ent);
        if (memcmp(h, b2 + 0x180, 512)) {                  /* header: buffer words, flag, histogram */
            const int d = first_diff(h, b2 + 0x180, 512);
            snprintf(t_why, sizeof t_why, "header +0x%X: lifted %08X native %08X", d, R32(h + (d & ~3)), R32(b2 + 0x180 + (d & ~3)));
            return 11;
        }
        pi++;
        if (ent) {
            for (uint32_t k = 0, r = bytes; r; k++) { const uint32_t cs = r > 16384u ? 16384u : r; P32(lst + 0xE0 + 8 * k, cs); P32(lst + 0xE4 + 8 * k, ent + (bytes - r)); r -= cs; }
            uint32_t got = 0;
            while (got < bytes) {
                if (pi >= c->nput || c->puts[pi].ea != ent + got) return 12;
                const uint32_t sz = c->puts[pi].size;
                if (sz > bytes - got || memcmp(c->data + c->puts[pi].off, b2 + 0x380 + got, sz)) {
                    const int d = sz > bytes - got ? -1 : first_diff(c->data + c->puts[pi].off, b2 + 0x380 + got, sz);
                    snprintf(t_why, sizeof t_why, "entries PUT size 0x%X of 0x%X at +0x%X: first difference +0x%X", sz, bytes, got, d);
                    return 13;
                }
                got += sz; pi++;
            }
        }
        last0 = e->x0; last1 = e->x1;
    }
    /* what the lifted walker left: buffer 2's cleared block (but the profiler word; the last entry list at +0xE0), the header block and the last
     * batch's entries; buffer 3's records (key, w8, w12) */
    for (uint32_t q = 4; q < 0x180; q++)
        if (j->ls[j->buf2 + q] != lst[q]) {
            uint32_t nd = 0, last = q;
            for (uint32_t k = q; k < 0x180; k++) if (j->ls[j->buf2 + k] != lst[k]) { nd++; last = k; }
            snprintf(t_why, sizeof t_why, "buf2 0x%05X +0x%X..+0x%X: %u bytes differ, lifted %08X %08X native %08X %08X (before the lifted run %08X), flushes %u",
                     j->buf2, q, last, nd, R32(j->ls + j->buf2 + (q & ~3u)), R32(j->ls + j->buf2 + (q & ~3u) + 4),
                     R32(lst + (q & ~3u)), R32(lst + (q & ~3u) + 4), R32(t_pre + (q & ~3u)), nflush);
            return 20;
        }
    if (nflush) {
        const uint32_t bytes = ((last1 - last0) * 8u + 127u) & ~127u;
        if (memcmp(j->ls + j->buf2 + 0x180, b2 + 0x180, 0x200 + bytes)) {
            const int d = first_diff(j->ls + j->buf2 + 0x180, b2 + 0x180, 0x200 + bytes);
            snprintf(t_why, sizeof t_why, "buf2 +0x%X of 0x%X: lifted %08X native %08X", 0x180 + d, 0x200 + bytes,
                     R32(j->ls + j->buf2 + 0x180 + (d & ~3)), R32(b2 + 0x180 + (d & ~3)));
            return 21;
        }
        for (uint32_t i = 0; i < last1 - last0; i++) {
            const uint8_t* p = j->ls + j->buf3 + 16u * i;
            const Rec* r = &j->recs[last0 + i];
            if (p[0] != r->key || R32(p + 8) != r->w8 || R32(p + 12) != r->w12) {
                snprintf(t_why, sizeof t_why, "buf3 record %u of %u: lifted %02X %08X %08X native %02X %08X %08X", i, last1 - last0,
                         p[0], R32(p + 8), R32(p + 12), r->key, r->w8, r->w12);
                return 22;
            }
        }
    }
    return 0;
}

static int s_mode = -1, s_stats;
static unsigned long long s_calls, s_declined, s_why[FB_NBITS];
static _Thread_local J* t_j;

static inline int inf2_j210_ab(void)
{
#ifdef INF2_J210_HOST_TEST
    return 1;
#else
    return rsx_ab_period() <= 0.0 || rsx_ab_new_on();
#endif
}

/* the whole function, `bi $lr` included (next pc = the return address); 0 = declined, nothing written: the region runs.
 * Entered from a region: FPCR is the regions' (toward zero, flush to zero), which the walk's float tests use; the
 * commit's runtime calls (channels, transfers, atomics) run in the caller's mode, csr. */
uint32_t inf2_spu_native_j210_4358(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    int mode = __atomic_load_n(&s_mode, __ATOMIC_ACQUIRE);
    if (__builtin_expect(mode < 0, 0)) {
        static int s_init;
        if (__atomic_exchange_n(&s_init, 1, __ATOMIC_ACQ_REL)) return lifted(ctx, ls, csr);   /* another thread sets up */
        spr_csr(csr);
        const char* e = getenv("PS3RECOMP_NATIVE_J210");
        mode = e && *e ? atoi(e) : INF2_J210_DEFAULT;
        if (mode < 0 || mode > 2) mode = 0;
        const char* st = getenv("J210_STATS");
        s_stats = st ? atoi(st) : 0;
        if (mode == 2) {
            extern void (*g_spu_put_hook)(uint32_t ea, uint32_t size);
            s_prev_put = g_spu_put_hook; g_spu_put_hook = j210_put_hook;
        }
        fprintf(stderr, "[j210] native culling-tree walker: %s\n", mode == 2 ? "live check" : mode ? "on" : "off (PS3RECOMP_NATIVE_J210=0)");
        spr_csr(SPR_CSR_RZ);
        __atomic_store_n(&s_mode, mode, __ATOMIC_RELEASE);
    }
    if (!mode || (mode == 1 && !inf2_j210_ab())) return lifted(ctx, ls, csr);
    if (!t_j) { t_j = (J*)calloc(1, sizeof(J)); if (!t_j) return lifted(ctx, ls, csr); }
    J* j = t_j;
    int ok = ctx->ls == ls && job_args(j, ctx);
    if (!ok) j->fallback |= FB_LS;
    else ok = walk(j);
#ifdef INF2_J210_HOST_TEST
    if (getenv("J210_SIZES")) fprintf(stderr, "[j210] %u events, %u records\n", j->nev, j->nrec);
#endif
    if (s_stats > 0) {
        const unsigned long long c = __atomic_add_fetch(&s_calls, 1, __ATOMIC_RELAXED);
        if (!ok) {
            __atomic_add_fetch(&s_declined, 1, __ATOMIC_RELAXED);
            for (int i = 0; i < FB_NBITS; i++) if (j->fallback >> i & 1) __atomic_add_fetch(&s_why[i], 1, __ATOMIC_RELAXED);
        }
        if (c % (unsigned long long)s_stats == 0) {
            spr_csr(csr);
            fprintf(stderr, "[j210] %llu calls, %llu declined (type %llu ea %llu size %llu key %llu tail %llu zero %llu mem %llu deep %llu ls %llu)",
                    c, s_declined, s_why[0], s_why[1], s_why[2], s_why[3], s_why[4], s_why[5], s_why[6], s_why[7], s_why[8]);
            if (mode == 2) fprintf(stderr, "; compared %llu, %llu differ, %llu not comparable (dropped batch), %llu capture overflow",
                                   s_cmp, s_bad, s_unmatched, s_over);
            fputc('\n', stderr);
            if (getenv("J210_WHY") && !ok) fprintf(stderr, "[j210] last decline: reasons 0x%X type %u ea 0x%08X size 0x%X\n", j->fallback, j->bad_type, j->bad_ea, j->bad_size);
            spr_csr(SPR_CSR_RZ);
        }
    }
    if (!ok) return lifted(ctx, ls, csr);
    if (mode == 2) {
        static _Thread_local uint8_t* e2;
        if (!e2) { e2 = (uint8_t*)malloc(0x3A00); if (!e2) return lifted(ctx, ls, csr); }
        memcpy(e2, ls + j->buf2 + 0x180, 0x3A00);
        memcpy(t_pre, ls + j->buf2, 0x180);
        Cap* c = &t_cap;
        c->nput = 0; c->dlen = 0; c->over = 0; c->on = 1;
        const uint32_t r = lifted(ctx, ls, csr);
        c->on = 0;
        spr_csr(csr);
        const int bad = (r & 0x3FFFCu) == (ctx->gpr[0]._u32[0] & 0x3FFFCu) ? j210_compare(j, e2) : -1;
#ifdef INF2_J210_HOST_TEST
        { extern int g_j210h_cmp; extern char g_j210h_why[200]; g_j210h_cmp = bad; memcpy(g_j210h_why, t_why, sizeof t_why); }
#endif
        const unsigned long long n = __atomic_add_fetch(&s_cmp, 1, __ATOMIC_RELAXED);
        if (bad > 0) {
            const unsigned long long b = __atomic_add_fetch(&s_bad, 1, __ATOMIC_RELAXED);
            if (b <= 24) fprintf(stderr, "[j210] job differs (%d): %u records, %u events, %u PUTs; %s\n", bad, j->nrec, j->nev, c->nput, t_why);
        } else if (bad < 0) __atomic_add_fetch(&s_over, 1, __ATOMIC_RELAXED);
        if ((n & 4095) == 0) fprintf(stderr, "[j210] compared %llu jobs, %llu differ, %llu not comparable, %llu not replayable\n",
                                     n, s_bad, s_unmatched, s_over);
        spr_csr(SPR_CSR_RZ);
        return r;
    }
    spr_csr(csr);
    commit(j);
    spr_csr(SPR_CSR_RZ);
    /* the walker's prologue stores $lr in its caller's frame (stqd $lr, 16($sp)): the caller's link slot */
    {
        const uint32_t q = ((ctx->gpr[1]._u32[0] & SPU_LS_MASK) + 16u) & (SPU_LS_MASK & ~15u);
        for (int i = 0; i < 4; i++) P32(ls + q + 4 * i, ctx->gpr[0]._u32[i]);
    }
    ctx->pc = ctx->gpr[0]._u32[0] & 0x3FFFCu;
    return (uint32_t)ctx->pc;
}
#else
uint32_t inf2_spu_native_j210_4358(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted)
{
    return lifted(ctx, ls, csr);
}
#endif
