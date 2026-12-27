#!/usr/bin/env python3
"""gen_liftopt2.py apply|revert|check|status <infamous2-lle dir> [--passes mg,ic,...] [-j N]     (run with python3 -I)

Round 2 of the post-lift codegen passes for inFAMOUS 2's GENERATED lifted sources (untracked, so not a git
patch). Sibling of gen_liftopt.py: edits the tree IN PLACE, exact revert, same `check` md5 as the other generators.

Order (apply):   gen_tramp.sh, gen_memfast.sh, gen_musttail.sh, gen_liftopt.py, THIS, gen_reglocals.sh ... none
Order (revert):  gen_reglocals.sh, THIS, gen_liftopt.py, gen_musttail.sh, gen_memfast.sh, gen_tramp.sh

Passes (default: all of ALL_PASSES):
  mg     Guest-memory guard table (headers only). Every inline guest load/store tested
             vm_inline_ok && ea >= 0x10000 && ea < 0xE0000000 && ea != ppu_hle_inject_base + 0x2008 &&
             (ppu_vm_size == 0 || ea + n <= ppu_vm_size)
         (15 instructions and three global loads per access on arm64). All five terms depend only on values the
         runtime fixes before guest code runs (gen_memfast.sh's premise: it declares them const in the lifted
         TUs), so they fold into one byte per 64 KB guest block: ppu_mg_tbl[ea >> 16] != 0 means "the original
         guard is true for every access of 1..8 bytes that STARTS in this block". The table starts zeroed and
         is filled on the first miss (cold path); a miss runs the ORIGINAL inline accessor unchanged. So
             new(a) = tbl[ea >> 16] ? plain access : original(a),   and tbl != 0 implies original(a) = plain access.
         Blocks the table leaves out although the original guard holds for part of them (block 0x2000: the
         GCM window; the block that ends at the mapping's end) just take the original accessor.
         Stores keep the dynamic g_barrier_sync_watch | g_null_sweep_hi test and the SPU reservation
         store-then-recheck exactly as they were; the raw value handed to vm_store_coh_locked is copied in
         the cold branch only, so the hot path does not spill it.
         On arm64 the plain access is one volatile ldr/str (the two arms of the original, aligned atomic and
         unaligned memcpy, are that same instruction), and the reservation bitmap is tested a byte (1 KB) at a
         time on the hot path, a non-zero byte going to a cold function that redoes the original bit test.
         Optional -DPPU_MG_KNOBS_DIAG (needs 01-mg-knobs-diag.toolkit.patch in the runtime): stores stop
         testing the two diagnostic knobs, which that patch turns into ordinary memory diagnostics.

Every added line ends with ADD_MARK; every changed line carries the original after MARK (byte-exact revert).
"""
import glob
import hashlib
import os
import re
import sys
from multiprocessing import Pool

MARK = ' // PPU_LIFTOPT2 (gen_liftopt2.py) was: '
ADD_MARK = ' /* PPU_LIFTOPT2+ (gen_liftopt2.py) */'
ALL_PASSES = ('mg',)
TMP = '.liftopt2.tmp'
RL_BACKUP = '.reglocals_orig'


class Refuse(Exception):
    pass


def tree_files(root):
    H = sorted(glob.glob(os.path.join(root, 'recompiled/ppu_recomp.h'))) + sorted(glob.glob(os.path.join(root, 'lle/*/*_recomp.h')))
    C = sorted(glob.glob(os.path.join(root, 'recompiled/ppu_recomp_*.cpp'))) + sorted(glob.glob(os.path.join(root, 'lle/*/*_recomp_*.cpp')))
    return H, C


def read(path):
    with open(path, 'rb') as f:
        return f.read().decode('utf-8', errors='surrogateescape')


def write(path, text):
    with open(path, 'wb') as f:
        f.write(text.encode('utf-8', errors='surrogateescape'))


# =============================================================================================
# mg: guard table (headers)
# =============================================================================================
MG_ANCHOR_ST = ['#define vm_write64(a, v) vm_write64_inl(a, v)', '#endif']      # main header: inline loads and stores
MG_ANCHOR_LD = ['#define vm_read64(a) vm_read64_inl(a)', '#endif']             # lle headers: inline loads only
MG_NEEDS_LD = ['extern uint8_t* PPU_MEMC vm_base; /* PPU_MEMFAST (gen_memfast.sh) */',
               'extern PPU_MEMC int vm_inline_ok; /* PPU_MEMFAST (gen_memfast.sh) */',
               'extern PPU_MEMC uint32_t ppu_vm_size; /* PPU_MEMFAST (gen_memfast.sh) */',
               'extern PPU_MEMC uint32_t ppu_hle_inject_base; /* PPU_MEMFAST (gen_memfast.sh) */',
               '    return __builtin_expect(vm_inline_ok, 1) && ea >= 0x10000u && ea < 0xE0000000u &&',
               '           ea != ppu_hle_inject_base + 0x2008u &&',
               '           (ppu_vm_size == 0 || (uint64_t)ea + n <= ppu_vm_size);',
               '#define vm_read8(a)  vm_read8_inl(a)', '#define vm_read16(a) vm_read16_inl(a)',
               '#define vm_read32(a) vm_read32_inl(a)', '#define vm_read64(a) vm_read64_inl(a)']
MG_NEEDS_ST = ['PPU_ACC_INL int vm_inl_ok(uint32_t ea, uint32_t n)',
               'PPU_ACC_INL int vm_coh_reserved(uint32_t ea)',
               '#define VM_RAW_ST(T, ea, val) do { uint8_t* _p = vm_base + (uint32_t)(ea); T _v = (val);     if (!((uintptr_t)_p & (sizeof(T) - 1))) __atomic_store_n((T*)_p, _v, __ATOMIC_RELAXED);     else memcpy(_p, &_v, sizeof(T)); } while (0)',
               '    return vm_inl_ok(ea, n) && __builtin_expect(!(g_barrier_sync_watch | g_null_sweep_hi), 1);',
               '    if (__builtin_expect(vm_coh_reserved(ea), 0)) { vm_store_coh_locked(ea, &_r, sizeof(T)); break; } \\',
               '    VM_RAW_ST(T, ea, _r); \\',
               '    __asm__ volatile("" : "+m"(*(T*)(vm_base + (uint32_t)(ea))), "+m"(s_coh_bitmap[(uint32_t)(ea) >> 10])); /* PPU_MEMFAST (gen_memfast.sh) */ \\',
               '    if (__builtin_expect(vm_coh_reserved(ea), 0)) vm_store_coh_after(ea, sizeof(T)); } while (0)',
               '#define vm_write8(a, v)  vm_write8_inl(a, v)', '#define vm_write16(a, v) vm_write16_inl(a, v)',
               '#define vm_write32(a, v) vm_write32_inl(a, v)']

MG_BLOCK_LD = r'''#if !defined(PPU_NO_INLINE_LOADS) && !defined(PPU_NO_MG) && (defined(__GNUC__) || defined(__clang__))
#ifndef PPU_ACC_INL
#  define PPU_ACC_INL  static inline __attribute__((always_inline))
#  define PPU_ACC_COLD static __attribute__((noinline, cold, unused))
#endif
/* Guard table (gen_liftopt2.py, pass mg): ppu_mg_tbl[ea >> 16] != 0 <=> vm_inl_ok(ea, n) holds for EVERY ea in */
/* that 64 KB block and every n in 1..8. vm_inl_ok reads only vm_inline_ok, ppu_vm_size and ppu_hle_inject_base, */
/* which the runtime fixes before guest code runs (the premise gen_memfast.sh already relies on to declare them */
/* const here). Zero-initialised: until ppu_mg_fill has run, and for every block it leaves out, an access runs */
/* the original accessor (vm_readN_inl / vm_writeN_inl), which is also what a set byte is proven equal to. */
#ifdef __cplusplus
extern "C" {
#endif
__attribute__((weak, visibility("hidden"))) uint8_t ppu_mg_tbl[65536];
__attribute__((weak, visibility("hidden"))) int ppu_mg_ready;
#ifdef __cplusplus
}
#endif
PPU_ACC_COLD void ppu_mg_fill(void)
{
    if (__atomic_load_n(&ppu_mg_ready, __ATOMIC_RELAXED) || !vm_inline_ok) return;
    const uint32_t inj = ppu_hle_inject_base + 0x2008u;
    for (uint32_t b = 1; b < 65536u; b++) {
        const uint32_t lo = b << 16, hi = lo + 0xFFFFu;   /* first and last address of the block */
        /* an access of n <= 8 bytes at ea in [lo, hi]: ea >= 0x10000 (b >= 1); ea < 0xE0000000 and */
/*          * ea + n <= ppu_vm_size follow from hi; ea != inj unless inj is in the block */
        if (hi >= 0xE0000000u) break;
        if (ppu_vm_size != 0 && (uint64_t)hi + 8 > ppu_vm_size) break;
        if (inj >= lo && inj <= hi) continue;
        __atomic_store_n(&ppu_mg_tbl[b], (uint8_t)1, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&ppu_mg_ready, 1, __ATOMIC_RELAXED);
}
PPU_ACC_INL int vm_mg_ok(uint32_t ea)
{
    return __builtin_expect(__atomic_load_n(&ppu_mg_tbl[ea >> 16], __ATOMIC_RELAXED) != 0, 1);
}
PPU_ACC_COLD uint8_t  ppu_ld8_mg (uint64_t a) { ppu_mg_fill(); return vm_read8_inl(a); }
PPU_ACC_COLD uint16_t ppu_ld16_mg(uint64_t a) { ppu_mg_fill(); return vm_read16_inl(a); }
PPU_ACC_COLD uint32_t ppu_ld32_mg(uint64_t a) { ppu_mg_fill(); return vm_read32_inl(a); }
PPU_ACC_COLD uint64_t ppu_ld64_mg(uint64_t a) { ppu_mg_fill(); return vm_read64_inl(a); }
/* The plain access itself, as in vm_readN_inl / VM_RAW_ST: aligned ones single-copy atomic, as on Cell. */
/* arm64: both arms of the original (relaxed atomic load if aligned, memcpy if not) are the same single ldr/str; */
/* a volatile access through an alignment-1 type is that one instruction without the alignment test left behind */
/* (exactly one access of the full width, never torn, repeated or merged: the READ_ONCE / WRITE_ONCE idiom). */
#if defined(__aarch64__) && !defined(PPU_MG_NO_ONCE)
typedef uint16_t __attribute__((aligned(1), may_alias)) ppu_mg_u16;
typedef uint32_t __attribute__((aligned(1), may_alias)) ppu_mg_u32;
typedef uint64_t __attribute__((aligned(1), may_alias)) ppu_mg_u64;
#define VM_MG_LD(T, U, base, ea) (*(const volatile U*)((base) + (uint32_t)(ea)))
#define VM_MG_ST(T, U, base, ea, val) do { *(volatile U*)((base) + (uint32_t)(ea)) = (val); } while (0)
/* The store and the bitmap re-read after it are both volatile accesses, so they happen in program order: */
/* the ordering gen_memfast.sh's empty asm statement enforces, with no address held in a register for it. */
#define VM_MG_ORDER(T, base, ea) do { } while (0)
#define VM_MG_COH_AFTER(ea) (*(const volatile uint8_t*)&s_coh_bitmap[(uint32_t)(ea) >> 10])
#else
#define VM_MG_LD(T, U, base, ea) ({ const uint8_t* _p = (base) + (uint32_t)(ea); T _v; \
    if (!((uintptr_t)_p & (sizeof(T) - 1))) _v = __atomic_load_n((const T*)_p, __ATOMIC_RELAXED); \
    else memcpy(&_v, _p, sizeof(T)); _v; })
#define VM_MG_ST(T, U, base, ea, val) do { uint8_t* _p = (base) + (uint32_t)(ea); T _v = (val); \
    if (!((uintptr_t)_p & (sizeof(T) - 1))) __atomic_store_n((T*)_p, _v, __ATOMIC_RELAXED); \
    else memcpy(_p, &_v, sizeof(T)); } while (0)
#define VM_MG_ORDER(T, base, ea) __asm__ volatile("" : "+m"(*(T*)((base) + (uint32_t)(ea))), "+m"(s_coh_bitmap[(uint32_t)(ea) >> 10]))
#define VM_MG_COH_AFTER(ea) vm_mg_coh_byte(ea)
#endif
/* vm_base is read BEFORE the table test in every accessor: it is const here, so the first read in a function */
/* dominates the rest and the compiler keeps the one value instead of reloading it on each fast path. */
PPU_ACC_INL uint8_t vm_read8_mg(uint64_t a)
{
    const uint32_t ea = (uint32_t)a;
    const uint8_t* const base = vm_base;
    if (vm_mg_ok(ea)) return __atomic_load_n(base + ea, __ATOMIC_RELAXED);
    return ppu_ld8_mg(a);
}
PPU_ACC_INL uint16_t vm_read16_mg(uint64_t a)
{
    const uint32_t ea = (uint32_t)a;
    const uint8_t* const base = vm_base;
    if (vm_mg_ok(ea)) return __builtin_bswap16(VM_MG_LD(uint16_t, ppu_mg_u16, base, ea));
    return ppu_ld16_mg(a);
}
PPU_ACC_INL uint32_t vm_read32_mg(uint64_t a)
{
    const uint32_t ea = (uint32_t)a;
    const uint8_t* const base = vm_base;
    if (vm_mg_ok(ea)) return __builtin_bswap32(VM_MG_LD(uint32_t, ppu_mg_u32, base, ea));
    return ppu_ld32_mg(a);
}
PPU_ACC_INL uint64_t vm_read64_mg(uint64_t a)
{
    const uint32_t ea = (uint32_t)a;
    const uint8_t* const base = vm_base;
    if (vm_mg_ok(ea)) return __builtin_bswap64(VM_MG_LD(uint64_t, ppu_mg_u64, base, ea));
    return ppu_ld64_mg(a);
}
#undef vm_read8
#undef vm_read16
#undef vm_read32
#undef vm_read64
#define vm_read8(a)  vm_read8_mg(a)
#define vm_read16(a) vm_read16_mg(a)
#define vm_read32(a) vm_read32_mg(a)
#define vm_read64(a) vm_read64_mg(a)'''

MG_BLOCK_ST = r'''#if !defined(PPU_NO_INLINE_STORES)
PPU_ACC_COLD void ppu_st8_mg (uint64_t a, uint8_t  v) { ppu_mg_fill(); vm_write8_inl(a, v); }
PPU_ACC_COLD void ppu_st16_mg(uint64_t a, uint16_t v) { ppu_mg_fill(); vm_write16_inl(a, v); }
PPU_ACC_COLD void ppu_st32_mg(uint64_t a, uint32_t v) { ppu_mg_fill(); vm_write32_inl(a, v); }
PPU_ACC_COLD void ppu_st64_mg(uint64_t a, uint64_t v) { ppu_mg_fill(); vm_write64_inl(a, v); }
/* VM_ST_INL, with the SPU-reservation test split in two. vm_coh_reserved(ea) is bit (ea >> 7) & 7 of */
/* s_coh_bitmap[ea >> 10]; the hot path tests the whole BYTE (no line of this 1 KB reserved => this line is not), */
/* and a non-zero byte goes to a cold function that does exactly what VM_ST_INL does from that point on: */
/*   before the store: ppu_stN_coh  = the whole VM_ST_INL (bit test, locked store or plain store + recheck); */
/*   after the store:  ppu_mg_coh_after = the recheck (bit test, vm_store_coh_after). */
/* The cold functions read the bitmap again, later than the byte test that sent them there and on the same side */
/* of the store, so every run is a run of VM_ST_INL with its test made at that later moment. */
PPU_ACC_INL uint8_t vm_mg_coh_byte(uint32_t ea)
{
    return __atomic_load_n(&s_coh_bitmap[ea >> 10], __ATOMIC_RELAXED);
}
PPU_ACC_COLD void ppu_st8_coh (uint32_t ea, uint8_t  raw) { VM_ST_INL(uint8_t,  ea, raw); }
PPU_ACC_COLD void ppu_st16_coh(uint32_t ea, uint16_t raw) { VM_ST_INL(uint16_t, ea, raw); }
PPU_ACC_COLD void ppu_st32_coh(uint32_t ea, uint32_t raw) { VM_ST_INL(uint32_t, ea, raw); }
PPU_ACC_COLD void ppu_st64_coh(uint32_t ea, uint64_t raw) { VM_ST_INL(uint64_t, ea, raw); }
PPU_ACC_COLD void ppu_mg_coh_after(uint32_t ea, uint32_t n) { if (vm_coh_reserved(ea)) vm_store_coh_after(ea, n); }
#define VM_ST_MG(T, U, N, base, ea, raw) do { \
    const T _r = (raw); \
    if (__builtin_expect(vm_mg_coh_byte(ea) != 0, 0)) { ppu_st##N##_coh(ea, _r); break; } \
    VM_MG_ST(T, U, base, ea, _r); \
    VM_MG_ORDER(T, base, ea); \
    if (__builtin_expect(VM_MG_COH_AFTER(ea) != 0, 0)) ppu_mg_coh_after(ea, sizeof(T)); } while (0)
/* g_barrier_sync_watch and g_null_sweep_hi are diagnostics armed at run time, so the table cannot hold them and */
/* a store tests them as before. -DPPU_MG_KNOBS_DIAG drops the test and is ONLY valid with the runtime patch */
/* 01-mg-knobs-diag.toolkit.patch: it makes the two variables that arm them (SPU_ATOM_EA, PS3_NULL_SWEEP) */
/* memory diagnostics, so vm_inline_ok is 0 whenever either can become non-zero, and the table stays empty. */
PPU_ACC_INL int vm_mg_st_ok(uint32_t ea)
{
#ifdef PPU_MG_KNOBS_DIAG
    return vm_mg_ok(ea);
#else
    return vm_mg_ok(ea) && __builtin_expect(!(g_barrier_sync_watch | g_null_sweep_hi), 1);
#endif
}
PPU_ACC_INL void vm_write8_mg(uint64_t a, uint8_t v)
{
    const uint32_t ea = (uint32_t)a;
    uint8_t* const base = vm_base;
    if (vm_mg_st_ok(ea)) { VM_ST_MG(uint8_t, uint8_t, 8, base, ea, v); return; }
    ppu_st8_mg(a, v);
}
PPU_ACC_INL void vm_write16_mg(uint64_t a, uint16_t v)
{
    const uint32_t ea = (uint32_t)a;
    uint8_t* const base = vm_base;
    if (vm_mg_st_ok(ea)) { VM_ST_MG(uint16_t, ppu_mg_u16, 16, base, ea, __builtin_bswap16(v)); return; }
    ppu_st16_mg(a, v);
}
PPU_ACC_INL void vm_write32_mg(uint64_t a, uint32_t v)
{
    const uint32_t ea = (uint32_t)a;
    uint8_t* const base = vm_base;
    if (vm_mg_st_ok(ea)) { VM_ST_MG(uint32_t, ppu_mg_u32, 32, base, ea, __builtin_bswap32(v)); return; }
    ppu_st32_mg(a, v);
}
PPU_ACC_INL void vm_write64_mg(uint64_t a, uint64_t v)
{
    const uint32_t ea = (uint32_t)a;
    uint8_t* const base = vm_base;
    if (vm_mg_st_ok(ea)) { VM_ST_MG(uint64_t, ppu_mg_u64, 64, base, ea, __builtin_bswap64(v)); return; }
    ppu_st64_mg(a, v);
}
#undef vm_write8
#undef vm_write16
#undef vm_write32
#undef vm_write64
#define vm_write8(a, v)  vm_write8_mg(a, v)
#define vm_write16(a, v) vm_write16_mg(a, v)
#define vm_write32(a, v) vm_write32_mg(a, v)
#define vm_write64(a, v) vm_write64_mg(a, v)
#endif'''

MG_BLOCK_END = '#endif'


def _mark_block(text):
    block = []
    for l in text.split('\n'):
        if l.count('/*') != l.count('*/') or '//' in l:
            raise Refuse('internal: block line with an open comment: %r' % l)
        if l.endswith('\\'):
            block.append(l[:-1].rstrip() + ADD_MARK + ' \\')
        else:
            block.append(l + ADD_MARK)
    return block


def _anchor(lines, anc):
    return [i for i in range(len(lines) - 1) if lines[i] == anc[0] and lines[i + 1] == anc[1]]


def mg_header(text, path):
    lines = text.split('\n')
    st = _anchor(lines, MG_ANCHOR_ST)
    ld = _anchor(lines, MG_ANCHOR_LD)
    if len(ld) != 1 or len(st) > 1:
        raise Refuse('mg: %s: no unique anchor' % path)
    for need in MG_NEEDS_LD + (MG_NEEDS_ST if st else []):
        if lines.count(need) != 1:
            raise Refuse('mg: %s: expected exactly one line %r (found %d): the accessor block is not the one this pass was proven against'
                         % (path, need[:60], lines.count(need)))
    if not st and any('vm_write' in l and '_inl' in l for l in lines):
        raise Refuse('mg: %s: inline stores without the known store block' % path)
    block = _mark_block(MG_BLOCK_LD + ('\n' + MG_BLOCK_ST if st else '') + '\n' + MG_BLOCK_END)
    i = (st[0] if st else ld[0]) + 2
    return '\n'.join(lines[:i] + block + lines[i:])


# =============================================================================================
# driver
# =============================================================================================
ADD_TAILS = (ADD_MARK, ADD_MARK + ' \\')


def revert_text(text):
    out = []
    changed = False
    for l in text.split('\n'):
        if l.endswith(ADD_TAILS):
            changed = True
            continue
        k = l.find(MARK)
        if k >= 0:
            l = l[k + len(MARK):]
            changed = True
        out.append(l)
    return '\n'.join(out), changed


def revert_file(path):
    t, c = revert_text(read(path))
    if c:
        write(path, t)
    return path, c


def applied(text):
    return MARK in text or ADD_MARK in text


def main():
    args = sys.argv[1:]
    passes = set(ALL_PASSES)
    j = os.cpu_count() or 4
    rest = []
    i = 0
    while i < len(args):
        if args[i] == '--passes':
            passes = set(p for p in args[i + 1].split(',') if p)
            i += 2
        elif args[i] == '-j':
            j = int(args[i + 1])
            i += 2
        else:
            rest.append(args[i])
            i += 1
    if len(rest) != 2 or rest[0] not in ('apply', 'revert', 'check', 'status'):
        sys.exit(__doc__)
    if passes - set(ALL_PASSES):
        sys.exit('gen_liftopt2: unknown pass %s' % ','.join(sorted(passes - set(ALL_PASSES))))
    mode, root = rest
    H, C = tree_files(root)
    if not C or not H:
        sys.exit('gen_liftopt2: no lifted sources under %s' % root)
    if mode == 'check':
        h = hashlib.md5()
        for f in H + C:
            with open(f, 'rb') as fh:
                h.update(fh.read())
        print(h.hexdigest())
        return
    if mode == 'status':
        for f in H + C:
            t = read(f)
            n = sum(1 for l in t.split('\n') if l.endswith(ADD_TAILS))
            if n or MARK in t:
                print('%6d changed %5d added  %s' % (t.count(MARK), n, f))
        return
    if os.path.exists(os.path.join(root, RL_BACKUP)):
        sys.exit('gen_liftopt2: %s exists: gen_reglocals.sh is applied; this tool applies BEFORE it and reverts AFTER it' % RL_BACKUP)
    if mode == 'revert':
        with Pool(j) as p:
            n = sum(1 for _, c in p.imap_unordered(revert_file, H + C) if c)
        print('reverted %d files' % n)
        return
    out = {}
    stats = {}
    try:
        for f in H + C:
            if applied(read(f)):
                raise Refuse('already applied: %s' % f)
        if 'mg' in passes:
            for h in H:
                out[h] = mg_header(out.get(h) or read(h), h)
            stats['mg headers'] = len(H)
    except Refuse as e:
        sys.exit('gen_liftopt2: refused, nothing changed: %s' % e)
    for f, t in out.items():
        write(f + TMP, t)
    for f in out:
        os.replace(f + TMP, f)
    print('applied (%s): %s' % (','.join(sorted(passes)), ', '.join('%s %d' % kv for kv in sorted(stats.items()))))


if __name__ == '__main__':
    main()
