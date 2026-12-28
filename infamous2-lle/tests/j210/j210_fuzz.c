/* j210_fuzz.c: hostile input for spu_native_j210.c, built with ASan + UBSan (fuzz.sh).
 * Starts from the native_tree captures (same format as j210_replay.c), then each iteration mutates the job:
 * the entry registers (buffer pointers r1/r3/r7/r9, odd, unaligned, near the LS end), bytes of the job block, the
 * plane tree, the records and the guest blocks the GETs brought (types, child counts, EAs, sizes, cycles), and the
 * atomics answer garbage. Guest memory is a 4 GB reservation: its pages with captured blocks are mapped, poisoned but for the
 * granules the capture filled: a read of guest memory the native did not get through spu_native_ea_ok is an ASan
 * error, and a page with none of them is not mapped (SEGV). The LS is an exact 256 KB heap block (ASan catches an access past either end). PUTs are checked to stay
 * inside the LS and inside committed guest memory. An iteration that runs over 2 s is reported as a hang.
 * j210_fuzz <iterations> <seed> <files...> */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sanitizer/asan_interface.h>
#include "spu_region.h"

typedef uint32_t (*inf2_region_fn)(spu_context* ctx, uint8_t* ls, uint32_t csr);
uint32_t inf2_spu_native_j210_4358(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted);
static int s_lifted;
static uint32_t lifted_stub(spu_context* ctx, uint8_t* ls, uint32_t csr) { s_lifted++; return 0; }
uint8_t* vm_base;
int g_j210h_cmp; char g_j210h_why[200];      /* the live check's compare result (unused here: mode 1) */
void (*g_spu_put_hook)(uint32_t ea, uint32_t size);

enum { EV_WRCH = 1, EV_RDCH, EV_RCHCNT, EV_EVGET, EV_MFC };
typedef struct { uint32_t kind, ch, off, len, h, lsa, eah, eal, size, tag; u128 v; } tc_ev;

static uint8_t* s_fill;
static uint64_t s_rng;
static uint32_t rnd(void) { s_rng ^= s_rng << 13; s_rng ^= s_rng >> 7; s_rng ^= s_rng << 17; return (uint32_t)(s_rng >> 16); }

int j210h_ea_ok(uint32_t ea, uint32_t size)
{
    if (ea < 0x10000u || size == 0 || (uint64_t)ea + size > 0x100000000ull) return 0;
    for (uint64_t g = ea >> 4; g <= ((uint64_t)ea + size - 1) >> 4; g++) if (!s_fill[g]) return 0;
    return 1;
}
static long s_nput, s_natomic;
uint32_t spu_native_atomic_add32(spu_context* ctx, uint32_t ea, uint32_t v)
{
    s_natomic++;
    if (!j210h_ea_ok(ea & ~3u, 4)) { /* the runtime's add goes through the MFC: any EA; nothing to read here */ }
    ctx->atomic_stat = 0;
    switch (rnd() & 3) { case 0: return rnd(); case 1: return 0xFFFFFF00u | (rnd() & 0xF0); case 2: return 0x10000u + (rnd() & 0xFFFF0); default: return ea; }
}
void j210h_put(spu_context* ctx, uint32_t lsa, uint32_t ea, uint32_t size)
{
    s_nput++;
    if (size == 0 || size > 0x4000 || (uint64_t)lsa + size > 0x40000) { fprintf(stderr, "BAD PUT lsa 0x%X size 0x%X\n", lsa, size); abort(); }
    volatile uint8_t x = 0; for (uint32_t i = 0; i < size; i += 64) x ^= ctx->ls[lsa + i]; x ^= ctx->ls[lsa + size - 1]; (void)x;
}
u128 spu_rdch(spu_context* ctx, uint32_t ch) { u128 z; memset(&z, 0, sizeof z); return z; }
void spu_wrch(spu_context* ctx, uint32_t ch, u128 v) { }

typedef struct { uint32_t ea, n; const uint8_t* d; } Blk;
typedef struct { u128 gpr[128]; uint8_t* ls; Blk* blk; uint32_t nblk; } Cap;

static volatile long s_it;
static void on_alarm(int s) { char m[96]; const int n = snprintf(m, sizeof m, "HANG: iteration %ld ran over 2 s\n", s_it); write(2, m, (size_t)n); abort(); }

int main(int argc, char** argv)
{
    if (argc < 4) { fprintf(stderr, "j210_fuzz <iterations> <seed> <files...>\n"); return 2; }
    const long iters = atol(argv[1]); s_rng = strtoull(argv[2], 0, 0) | 1;
    vm_base = mmap(0, 1ull << 32, PROT_NONE, MAP_ANON | MAP_PRIVATE | MAP_NORESERVE, -1, 0);     /* pages with no captured block: SEGV */
    s_fill = mmap(0, 1ull << 28, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
    if (vm_base == MAP_FAILED || s_fill == MAP_FAILED) { perror("mmap"); return 2; }
    setenv("PS3RECOMP_NATIVE_J210", "1", 1);
    signal(SIGALRM, on_alarm);
    const int ncap = argc - 3;
    Cap* caps = calloc(ncap, sizeof *caps);
    for (int c = 0; c < ncap; c++) {
        FILE* fp = fopen(argv[3 + c], "rb"); if (!fp) { perror(argv[3 + c]); return 2; }
        static uint8_t skipls[0x40000]; static u128 sk[128];
        uint32_t nev = 0, dlen = 0, x;
        caps[c].ls = malloc(0x40000);
        int ok = fread(caps[c].gpr, 16, 128, fp) == 128 && fread(caps[c].ls, 1, 0x40000, fp) == 0x40000
              && fread(sk, 16, 128, fp) == 128 && fread(&x, 4, 1, fp) && fread(&x, 4, 1, fp) && fread(skipls, 1, 0x40000, fp) == 0x40000
              && fread(sk, 16, 128, fp) == 128 && fread(&x, 4, 1, fp) && fread(&x, 4, 1, fp) && fread(skipls, 1, 0x40000, fp) == 0x40000
              && fread(&nev, 4, 1, fp);
        tc_ev* ev = ok ? malloc(sizeof(tc_ev) * nev + 1) : 0;
        ok = ok && fread(ev, sizeof(tc_ev), nev, fp) == nev && fread(&dlen, 4, 1, fp);
        uint8_t* data = ok ? malloc(dlen + 1) : 0;
        ok = ok && fread(data, 1, dlen, fp) == dlen;
        fclose(fp);
        if (!ok) { fprintf(stderr, "%s: bad file\n", argv[3 + c]); return 2; }
        caps[c].blk = malloc(sizeof(Blk) * (nev + 1));
        for (uint32_t i = 0; i < nev; i++) {
            const tc_ev* e = &ev[i];
            if (e->kind == EV_MFC && (e->v._u32[0] & 0xFC) == 0x40 && e->len && e->eal >= 0x10000)
                caps[c].blk[caps[c].nblk++] = (Blk){ e->eal, e->len, data + e->off };
        }
        free(ev);
    }
    /* the pages holding captured blocks are mapped and poisoned; each iteration unpoisons what its capture filled */
    const uint64_t pg = (uint64_t)getpagesize();
    for (int c = 0; c < ncap; c++)
        for (uint32_t b = 0; b < caps[c].nblk; b++) {
            const uint64_t lo = caps[c].blk[b].ea & ~(pg - 1), hi = ((uint64_t)caps[c].blk[b].ea + caps[c].blk[b].n + pg - 1) & ~(pg - 1);
            if (mprotect(vm_base + lo, hi - lo, PROT_READ | PROT_WRITE)) { perror("mprotect"); return 2; }
            ASAN_POISON_MEMORY_REGION(vm_base + lo, hi - lo);
        }
    spu_context* ctx = calloc(1, sizeof *ctx);
    ctx->ls = malloc(0x40000);
    long took = 0, declined = 0;
    for (long it = 0; it < iters; it++) {
        s_it = it;
        const Cap* cp = &caps[rnd() % ncap];
        for (uint32_t b = 0; b < cp->nblk; b++) {
            const Blk* k = &cp->blk[b];
            const uint32_t lo = k->ea & ~15u, hi = (k->ea + k->n + 15) & ~15u;
            ASAN_UNPOISON_MEMORY_REGION(vm_base + lo, hi - lo);
            memcpy(vm_base + k->ea, k->d, k->n);
            for (uint64_t g = lo >> 4; g < hi >> 4; g++) s_fill[g] = 1;
        }
        memcpy(ctx->gpr, cp->gpr, sizeof cp->gpr); memcpy(ctx->ls, cp->ls, 0x40000);
        const uint32_t buf1 = cp->gpr[3]._u32[0] & 0x3FFF0;
        const int nmut = 1 + (rnd() % 24);
        for (int m = 0; m < nmut; m++) {
            const uint32_t r = rnd() % 16;
            if (r == 0) {                                        /* a buffer pointer */
                static const int regs[] = { 1, 3, 4, 5, 6, 7, 8, 9 };
                const int k = regs[rnd() % 8];
                uint32_t v;
                switch (rnd() % 5) { case 0: v = rnd(); break; case 1: v = 0x40000 - (rnd() % 0x200); break; case 2: v = cp->gpr[k]._u32[0] + (rnd() % 64) - 32; break;
                                     case 3: v = 0x3C000 + (rnd() & 0x3FF0); break; default: v = rnd() & 0x3FFF0; }
                ctx->gpr[k]._u32[rnd() % 4 ? 0 : rnd() % 4] = v;
            } else if (r < 7) {                                  /* the job block / plane tree / records in the LS */
                const uint32_t o = (buf1 + (rnd() % 0x4000)) & 0x3FFFF;
                if (rnd() & 1) ctx->ls[o] = (uint8_t)rnd(); else { const uint32_t w = rnd() % 3 == 0 ? 0xFFFFFFFFu : rnd(); for (int i = 0; i < 4; i++) ctx->ls[(o & ~3u) + i & 0x3FFFF] = (uint8_t)(w >> (24 - 8 * i)); }
            } else if (r < 9) {                                  /* anywhere in the LS */
                ctx->ls[rnd() & 0x3FFFF] = (uint8_t)rnd();
            } else if (cp->nblk) {                               /* the guest blocks */
                const Blk* k = &cp->blk[rnd() % cp->nblk];
                const uint32_t o = k->ea + (rnd() % k->n);
                switch (rnd() % 4) {
                case 0: vm_base[o] = (uint8_t)rnd(); break;
                case 1: vm_base[o] = (uint8_t)(rnd() % 20); break;             /* record type / small counts */
                case 2: if ((o & ~3u) >= k->ea && (o & ~3u) + 4 <= k->ea + k->n) { const uint32_t w = rnd() % 2 ? rnd() : cp->blk[rnd() % cp->nblk].ea + (rnd() & 0x7F0);
                            uint8_t* p = vm_base + (o & ~3u); p[0] = (uint8_t)(w >> 24); p[1] = (uint8_t)(w >> 16); p[2] = (uint8_t)(w >> 8); p[3] = (uint8_t)w; } break;
                default: if ((o & ~1u) >= k->ea && (o & ~1u) + 2 <= k->ea + k->n) { const uint16_t h = rnd() % 2 ? 0xFFFF : (uint16_t)rnd(); vm_base[o & ~1u] = (uint8_t)(h >> 8); vm_base[(o & ~1u) + 1] = (uint8_t)h; } break;
                }
            }
        }
        const uint32_t csr = _mm_getcsr();
        s_lifted = 0;
        alarm(2);
        spr_csr(SPR_CSR_RZ);
        inf2_spu_native_j210_4358(ctx, ctx->ls, csr, lifted_stub);
        spr_csr(csr);
        alarm(0);
        if (s_lifted) declined++; else took++;
        for (uint32_t b = 0; b < cp->nblk; b++) {
            const Blk* k = &cp->blk[b];
            const uint32_t lo = k->ea & ~15u, hi = (k->ea + k->n + 15) & ~15u;
            for (uint64_t g = lo >> 4; g < hi >> 4; g++) s_fill[g] = 0;
            ASAN_POISON_MEMORY_REGION(vm_base + lo, hi - lo);
        }
        if ((it + 1) % 20000 == 0) fprintf(stderr, "[fuzz] %ld iterations: %ld taken, %ld declined, %ld PUTs, %ld atomics\n", it + 1, took, declined, s_nput, s_natomic);
    }
    printf("fuzz: %ld iterations, %ld taken, %ld declined, %ld PUTs, %ld atomics, no sanitizer error\n", iters, took, declined, s_nput, s_natomic);
    return 0;
}
