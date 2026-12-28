/* j210_replay.c: spu_native_j210.c against the culling-tree jobs native_tree captured on the tablet
 * (spu_tree_merge.c PS3_SPU_TREE_CAPTURE: entry registers + LS, the live run's end registers + LS, its channel
 * log with the bytes every GET brought and a hash of every PUT). Guest memory is rebuilt from the GETs; the
 * atomics answer what the live run's successful GETLLARs read. Checked: the native takes the job, its atomics hit
 * the same lines in the same order, its header PUTs hash as the live ones, and the end LS (but the dead ranges)
 * and r0, r1, r80-r127 equal the live run's.
 * check: PS3RECOMP_NATIVE_J210=2 against a stand-in for the lifted run (the live end LS and registers; for jobs
 * with one batch, the header and entry PUTs rebuilt from the live end LS), so the live check's compare is tested.
 * j210_replay [bench <reps> | check] <files...> */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include "spu_region.h"

typedef uint32_t (*inf2_region_fn)(spu_context* ctx, uint8_t* ls, uint32_t csr);
uint32_t inf2_spu_native_j210_4358(spu_context* ctx, uint8_t* ls, uint32_t csr, inf2_region_fn lifted);
static int s_lifted;
static uint32_t lifted_stub(spu_context* ctx, uint8_t* ls, uint32_t csr) { s_lifted++; return 0; }
int g_j210h_cmp = -9; char g_j210h_why[200];
static const uint8_t* s_live_ls; static const u128* s_live_gpr; static int s_fake_puts;
void (*g_spu_put_hook)(uint32_t ea, uint32_t size);
static void mark(uint32_t ea, const uint8_t* d, uint32_t n);
static uint32_t lifted_fake(spu_context* ctx, uint8_t* ls, uint32_t csr)
{
    const uint32_t buf2 = ctx->gpr[7]._u32[0] & 0x3FFF0;     /* the entry registers */
    memcpy(ls, s_live_ls, 0x40000); memcpy(ctx->gpr, s_live_gpr, 16 * 128);
    if (s_fake_puts) {                                       /* one batch: the header and its entries are still in buffer 2 */
        const uint32_t hdr = 0x20000000u, ent = (uint32_t)ls[buf2 + 0x188] << 24 | ls[buf2 + 0x189] << 16 | ls[buf2 + 0x18A] << 8 | ls[buf2 + 0x18B];
        mark(hdr, ls + buf2 + 0x180, 512); g_spu_put_hook(hdr, 512);
        if (ent) {
            uint32_t n = 0;                                  /* the sort's table ends at the batch's size */
            for (int k = 0; k < 248; k++) { const uint32_t v = (uint32_t)ls[buf2 + 0x190 + 2 * k] << 8 | ls[buf2 + 0x191 + 2 * k]; if (v > n) n = v; }
            const uint32_t bytes = (n * 8u + 127u) & ~127u;
            mark(ent, ls + buf2 + 0x380, bytes); g_spu_put_hook(ent, bytes);
        }
    }
    return s_live_gpr[0]._u32[0] & 0x3FFFC;
}
static int run(spu_context* ctx) { const uint32_t csr = _mm_getcsr(); s_lifted = 0; spr_csr(SPR_CSR_RZ); inf2_spu_native_j210_4358(ctx, ctx->ls, csr, lifted_stub); spr_csr(csr); return !s_lifted; }
uint8_t* vm_base;

enum { EV_WRCH = 1, EV_RDCH, EV_RCHCNT, EV_EVGET, EV_MFC };
typedef struct { uint32_t kind, ch, off, len, h, lsa, eah, eal, size, tag; u128 v; } tc_ev;

static uint8_t* s_fill;               /* one byte per 16-byte granule of guest memory: 1 = the log has it */
static uint32_t* s_touched; static size_t s_ntouched, s_captouched;
typedef struct { uint32_t line; const uint8_t* data; } Atom;
static Atom s_atom[4096]; static int s_natom, s_iatom;
typedef struct { uint32_t eal, size, h; } LPut;
static LPut s_lput[4096]; static int s_nlput, s_ilput;
static int s_err; static char s_msg[200];
static void err(const char* m) { if (!s_err) { s_err = 1; snprintf(s_msg, sizeof s_msg, "%s", m); } }

static uint32_t fnv(const uint8_t* ls, uint32_t a, uint32_t n)
{
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) h = (h ^ ls[(a + i) & 0x3FFFF]) * 16777619u;
    return h;
}
int j210h_ea_ok(uint32_t ea, uint32_t size)
{
    if (ea < 0x10000u || size == 0 || (uint64_t)ea + size > 0x100000000ull) return 0;
    for (uint64_t g = ea >> 4; g <= ((uint64_t)ea + size - 1) >> 4; g++) if (!s_fill[g]) return 0;
    return 1;
}
uint32_t spu_native_atomic_add32(spu_context* ctx, uint32_t ea, uint32_t v)
{
    if (s_iatom >= s_natom) { err("more atomics than the live run"); return 0; }
    const Atom* a = &s_atom[s_iatom++];
    if (a->line != (ea & ~127u)) { err("atomic on another line"); return 0; }
    const uint8_t* p = a->data + (ea & 127u);
    ctx->atomic_stat = 0;
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static int s_nhdr;
void j210h_put(spu_context* ctx, uint32_t lsa, uint32_t ea, uint32_t size)
{
    if (size != 512) return;                                  /* the entries: a list in the live run (no per-element hash) */
    s_nhdr++;
    while (s_ilput < s_nlput && s_lput[s_ilput].size != 512) s_ilput++;
    if (s_ilput >= s_nlput) { err("more header PUTs than the live run"); return; }
    const LPut* p = &s_lput[s_ilput++];
    if (p->eal != ea) err("header PUT to another address");
    else if (p->h != fnv(ctx->ls, lsa, size)) err("header PUT data differs");
}
u128 spu_rdch(spu_context* ctx, uint32_t ch) { u128 z; memset(&z, 0, sizeof z); return z; }
void spu_wrch(spu_context* ctx, uint32_t ch, u128 v) { }

static void mark(uint32_t ea, const uint8_t* d, uint32_t n)
{
    memcpy(vm_base + ea, d, n);
    for (uint64_t g = ea >> 4; g <= ((uint64_t)ea + n - 1) >> 4; g++) {
        if (!s_fill[g]) {
            if (s_ntouched == s_captouched) { s_captouched = s_captouched ? 2 * s_captouched : 65536; s_touched = realloc(s_touched, s_captouched * 4); }
            s_touched[s_ntouched++] = (uint32_t)g;
        }
        s_fill[g] = 1;
    }
}
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec * 1e9 + (double)t.tv_nsec; }
static int dead(uint32_t q, uint32_t buf1, uint32_t buf2, uint32_t sp)
{
    if (q >= 0x6D60 && q < 0xE620) return 1;
    if (q >= buf1 + 0x4000 && q < buf1 + 0xC000) return 1;
    if (q >= 0x80 && q < 0x100) return 1;
    if (q + 0x1800 >= sp && q < sp) return 1;
    if (q >= buf2 && q < buf2 + 4) return 1;                  /* the profiler word (decrementer ticks) */
    return 0;
}

int main(int argc, char** argv)
{
    int reps = 0, a = 1;
    int check = 0;
    if (argc > 2 && !strcmp(argv[1], "bench")) { reps = atoi(argv[2]); a = 3; }
    else if (argc > 1 && !strcmp(argv[1], "check")) { check = 1; a = 2; }
    vm_base = mmap(0, 1ull << 32, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
    s_fill = mmap(0, 1ull << 28, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
    if (vm_base == MAP_FAILED || s_fill == MAP_FAILED) { perror("mmap"); return 2; }
    setenv("PS3RECOMP_NATIVE_J210", check ? "2" : "1", 1);
    spu_context* ctx = calloc(1, sizeof *ctx);
    ctx->ls = aligned_alloc(4096, 0x40000);
    uint8_t* entry_ls = malloc(0x40000), *live_ls = malloc(0x40000), *skip = malloc(0x40000);
    u128 entry_gpr[128], live_gpr[128], sk[128];
    long files = 0, bad = 0, declined = 0; double tn = 0;
    for (; a < argc; a++) {
        FILE* fp = fopen(argv[a], "rb"); if (!fp) { perror(argv[a]); return 2; }
        uint32_t nev = 0, dlen = 0, lpc, lr, x;
        int ok = fread(entry_gpr, 16, 128, fp) == 128 && fread(entry_ls, 1, 0x40000, fp) == 0x40000
              && fread(live_gpr, 16, 128, fp) == 128 && fread(&lpc, 4, 1, fp) && fread(&lr, 4, 1, fp) && fread(live_ls, 1, 0x40000, fp) == 0x40000
              && fread(sk, 16, 128, fp) == 128 && fread(&x, 4, 1, fp) && fread(&x, 4, 1, fp) && fread(skip, 1, 0x40000, fp) == 0x40000
              && fread(&nev, 4, 1, fp);
        tc_ev* ev = ok ? malloc(sizeof(tc_ev) * nev + 1) : 0;
        ok = ok && fread(ev, sizeof(tc_ev), nev, fp) == nev && fread(&dlen, 4, 1, fp);
        uint8_t* data = ok ? malloc(dlen + 1) : 0;
        ok = ok && fread(data, 1, dlen, fp) == dlen && fgetc(fp) == EOF;
        fclose(fp);
        if (!ok) { fprintf(stderr, "%s: bad file\n", argv[a]); return 2; }
        files++;
        for (size_t i = 0; i < s_ntouched; i++) s_fill[s_touched[i]] = 0;
        s_ntouched = 0; s_natom = s_iatom = s_nlput = s_ilput = 0; s_err = 0; s_nhdr = 0;
        const uint8_t* lla = 0; uint32_t llline = 0, lastcmd = 0;
        for (uint32_t i = 0; i < nev; i++) {
            const tc_ev* e = &ev[i];
            if (e->kind == EV_MFC) {
                const uint32_t cmd = e->v._u32[0] & 0xFF;
                lastcmd = cmd;
                const int list = (cmd & 0xF4) == 0x44 || (cmd & 0xF4) == 0x24;
                if (cmd == 0xD0) { lla = data + e->off; llline = e->eal & ~127u; }
                else if (((cmd & 0xFC) == 0x40) && e->len) mark(e->eal, data + e->off, e->len);
                else if ((cmd & 0xF0) == 0x20 && !list && s_nlput < 4096) { s_lput[s_nlput].eal = e->eal; s_lput[s_nlput].size = e->size; s_lput[s_nlput].h = e->h; s_nlput++; }
            } else if (e->kind == EV_RDCH && e->ch == MFC_RdAtomicStat && lastcmd == 0xB4 && !(e->v._u32[0] & 1) && lla && s_natom < 4096) {
                s_atom[s_natom].line = llline; s_atom[s_natom].data = lla; s_natom++; lla = 0;
            }
        }
        memcpy(ctx->gpr, entry_gpr, sizeof entry_gpr); memcpy(ctx->ls, entry_ls, 0x40000);
        if (check) {
            int nl = 0; for (int i = 0; i < s_nlput; i++) nl += s_lput[i].size == 512;
            s_live_ls = live_ls; s_live_gpr = live_gpr; s_fake_puts = nl == 1;
            g_j210h_cmp = -9; g_j210h_why[0] = 0;
            const uint32_t csr = _mm_getcsr(); spr_csr(SPR_CSR_RZ);
            inf2_spu_native_j210_4358(ctx, ctx->ls, csr, lifted_fake);
            spr_csr(csr);
            printf("%s: %d header PUT(s), compare %d %s\n", argv[a], nl, g_j210h_cmp, g_j210h_why);
            bad += g_j210h_cmp > 0;
            free(ev); free(data);
            continue;
        }
        const int took = run(ctx);
        const uint32_t buf1 = entry_gpr[3]._u32[0] & 0x3FFFF, buf2 = entry_gpr[7]._u32[0] & 0x3FFFF, sp = entry_gpr[1]._u32[0] & 0x3FFFF;
        char msg[240] = "";
        if (!took) { snprintf(msg, sizeof msg, "declined"); declined++; }
        else if (s_err) snprintf(msg, sizeof msg, "%s", s_msg);
        else if (s_iatom != s_natom) snprintf(msg, sizeof msg, "%d atomics, live %d", s_iatom, s_natom);
        else {
            int nl = 0; for (int i = 0; i < s_nlput; i++) nl += s_lput[i].size == 512;
            if (nl != s_nhdr) snprintf(msg, sizeof msg, "%d header PUTs, live %d", s_nhdr, nl);
            for (uint32_t q = 0; q < 0x40000 && !msg[0]; q++)
                if (!dead(q, buf1, buf2, sp) && ctx->ls[q] != live_ls[q]) snprintf(msg, sizeof msg, "LS differs at 0x%05X (%02X, live %02X)", q, ctx->ls[q], live_ls[q]);
            for (int k = 0; k < 128 && !msg[0]; k++)
                if ((k < 2 || k >= 80) && memcmp(&ctx->gpr[k], &live_gpr[k], 16)) snprintf(msg, sizeof msg, "r%d differs", k);
        }
        if (msg[0]) { printf("%s: %s\n", argv[a], msg); bad++; }
        else if (getenv("V")) printf("%s: ok (%d atomics, %d header PUTs, %u events)\n", argv[a], s_natom, s_nhdr, nev);
        if (reps && took && !s_err) {
            double t0 = now();
            for (int k = 0; k < reps; k++) {
                memcpy(ctx->gpr, entry_gpr, sizeof entry_gpr); memcpy(ctx->ls, entry_ls, 0x40000);
                s_iatom = 0; s_ilput = 0; s_nhdr = 0;
                run(ctx);
            }
            tn += now() - t0;
        }
        free(ev); free(data);
    }
    printf("replay: %ld files, %ld bad (%ld declined)\n", files, bad, declined);
    if (reps) printf("bench (each incl. a 256 KB copy): native %.2f us/job\n", tn / (files - declined) / reps / 1e3);
    return bad ? 1 : 0;
}
