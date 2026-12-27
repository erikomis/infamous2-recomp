#!/usr/bin/env python3
"""gen_spuopt.py apply|revert|check|status|stats <lle dir> [--passes rc,ls,fc] [--helpers PATH] [-j N]   (python3 -I)

Post-lift codegen passes for the GENERATED lifted SPU sources (<lle dir>/spu/*/spu_recomp.c and
<lle dir>/lle_spu/*/spu_recomp.c; untracked, so not a git patch). Edits IN PLACE like gen_liftopt.py:
every changed line keeps the original after MARK, every added line ends with ADD_MARK, so `revert` is
byte-exact; `check` prints the md5 over the sources (equal before apply and after revert). `stats`
counts what apply would do without writing. apply refuses (and writes nothing) on a tree already
applied or on a goto/label form it does not parse.

Why: the lifted code keeps the 128 SPU registers in ctx->gpr[] and reaches local store with 16-byte
uint8_t loads/stores through ctx->ls, which normally points INTO *ctx (ls_store). A uint8_t access may
alias anything (and the build has -fno-strict-aliasing), so clang reloads every register -- and ctx->ls
-- after each LS store. The guest cannot reach ctx->gpr / ctx->ls through LS: an LS address is masked to
[0, 256K) & ~15 and lands inside ls_store (after gpr[], before `ls`) or a raw SPU's guest mapping.

Passes (default rc,ls,fc):
  rc   Register locals, write-through. In each lifted function the registers named by "simple" lines --
       pure helper assignments (audited allowlist of spu_* helpers that take no ctx), LS reads/writes
       (spu_ls_*128_lean), `if (pure) goto`, `goto`, labels, conditional exits `if (pure) { SPU_DIRECT }`,
       nops -- become locals gN. A read takes the local, loaded from ctx->gpr lazily: right before the
       first read on a path where it is not known valid (must-analysis over the goto CFG), or on the
       fall-through edge into a loop label when the loop keeps it valid. A write still stores to
       ctx->gpr at once, except when a backward analysis proves the stored value is overwritten before
       anything can observe it (barrier, exit, conditional exit, falling off the end, a lazy reload): then
       the store is dropped (dead store). Every other line is a barrier: left unchanged, it sees ctx->gpr
       exactly as the original (stores are never delayed), and it invalidates every local.
       spu_selb in rewritten lines becomes SPUOPT_SELB (mask behind an empty asm): with the values in
       locals, NDK r29 clang folds selb(shufb, shufb, fsmbi(K)) into a shuffle its AArch64 backend cannot
       select (ISel crash / "Cannot select insert_vector_elt v16i8") for some K.
  ls   (needs rc) ctx->ls in a local (lazily loaded like a register, invalid after barriers); under
       SPU_LS_NO_DIAG + NEON the accessors are the same vld1q/vrev32q/vst1q as spu_ls_*128_lean, else the
       spu_ls_*128_lean call itself (debug hooks kept).
  fc   (needs rc; refused unless --helpers / <lle>/../ps3recomp-fork/runtime/spu/spu_helpers.h has the
       expected SPU_APPROX_FLOAT lean float ops). Under SPU_APPROX_FLOAT a lean float op returns
       spu__ax_out(..) = +0 or a normal single per lane, and spu__ax_in of that is the identity (checked
       on all 2^32 patterns: tests/test_axin_axout.c). A must-analysis tracks registers holding such
       values (float-op results, moves of them, clean ilhu/il 0/fsmbi 0 constants) and the float ops skip
       spu__ax_in for those operands (4 NEON ops each). Without SPU_APPROX_FLOAT the flags are ignored.

Lines the passes do not understand are barriers: an unknown lifter form costs speed, never correctness.
Tests: tests/test_gen_spuopt.py (analyses), tests/test_axin_axout.c (fc premise), tools/fuzz (differential
fuzz of every lifted function, original vs rewritten), tools/mutants.py (seeded bugs the fuzz must catch).
"""
import glob
import hashlib
import os
import re
import sys
from multiprocessing import Pool

MARK = ' // SPU_OPT (gen_spuopt.py) was: '
ADD_MARK = ' // SPU_OPT+ (gen_spuopt.py)'
ALL_PASSES = ('rc', 'ls', 'fc')
TMP = '.spuopt.tmp'
IND = '        '


class Refuse(Exception):
    pass


# Helpers that take no spu_context and touch nothing reachable from it (audited against
# runtime/spu/spu_helpers.h: the float ones may bump weak stats globals / print, nothing else).
PURE_HELPERS = set('''
spu_shufb_lean spu_shufb spu_ai spu_il spu_rotqby spu_a spu_ori spu_rotqbyi spu_fm_lean spu_selb spu_cwd
spu_shlqbyi spu_fma_lean spu_ilhu spu_ila spu_shli spu_and spu_andi spu_fa_lean spu_fsmbi spu_ceqi spu_sfi
spu_sf spu_iohl spu_fs_lean spu_fcgt_lean spu_or spu_clgt spu_fnms_lean spu_ceq spu_xsbh spu_ceqbi spu_cgti
spu_cbd spu_fi spu_rotmi spu_nor spu_clgti spu_cgt spu_rotqmbyi spu_shlqbii spu_mpyh spu_xshw spu_shl
spu_frest spu_csflt spu_chd spu_rotqmbii spu_andc spu_rotqmby spu_fsm spu_xor spu_rotmai spu_cwx spu_mpyu
spu_rotqbii spu_frsqest spu_clz spu_andbi spu_ceqhi spu_cflts spu_cuflt spu_gb spu_rotm spu_shlqby
spu_fms_lean spu_cdd spu_ah spu_fceq_lean spu_roti spu_ahi spu_cfltu spu_rotqbi spu_rotqbybi spu_xori
spu_cbx spu_cg spu_addx spu_shlqbybi spu_shlqbi spu_cgthi spu_ilh spu_cntb spu_clgtb spu_chx
spu_fcmgt_lean spu_orx spu_fsmb spu_gbb spu_rothmi spu_rotma spu_clgth spu_sumb spu_cdx spu_rotqmbybi
spu_andhi spu_xorhi spu_rot spu_clgtbi spu_rotqmbi spu_mpyui spu_mpyi spu_ceqb spu_mpya spu_xorbi spu_orc
spu_ceqh spu_sfhi spu_cgth spu_shlhi spu_cgtbi spu_mpy spu_xswd spu_clgthi spu_sfh spu_mpyhhu spu_orbi
spu_fsmh spu_fesd spu_gbh spu_orhi spu_frds spu_dfm spu_rothm spu_sfx spu_nand spu_dfs spu_bgx spu_bg
spu_mpyhh spu_rotmahi spu_rothma spu_roth spu_fscrrd spu_eqv spu_dfceq spu_dfa spu_fa spu_fs spu_fm
spu_fma spu_fms spu_fnms spu_fcgt spu_fceq spu_fcmgt spu_fcmeq spu_fcmeq_lean spu_mpys spu_mpyhha
spu_mpyhhau spu_absdb spu_avgb spu_shlh spu_rotmh spu_rotmah spu_rothi spu_shlhi spu_rotmhi spu_rotmahi
spu_ahi spu_sfhi spu_xorbi spu_zero spu_dfma spu_dfms spu_dfnms spu_dfnma spu_dfcgt spu_dfcmgt spu_dftsv
spu_dfcmeq spu_cltb spu_mpyhhaa
'''.split())

FDEF_RE = re.compile(r'^void (\w+)\(spu_context\* ctx\) \{$')
GPR_RE = re.compile(r'ctx->gpr\[(\d+)\]')
CALL_RE = re.compile(r'\b([A-Za-z_]\w*)\s*\(')
LABEL_RE = re.compile(r'^(loc_[0-9A-Fa-f]+):$')
GOTO_RE = re.compile(r'^goto (loc_[0-9A-Fa-f]+);$')
CGOTO_RE = re.compile(r'^if \((.+)\) goto (loc_[0-9A-Fa-f]+);$')
CEXIT_RE = re.compile(r'^if \((.+)\) \{ (SPU_DIRECT\(ctx, .+\);) \}$')
ASSIGN_RE = re.compile(r'^ctx->gpr\[(\d+)\] = (.+);$')
LSR_RE = re.compile(r'^spu_ls_read128_lean\(ctx, (.+)\)$')
LSW_RE = re.compile(r'^spu_ls_write128_lean\(ctx, (.+)\);$')
NOP_RE = re.compile(r'^/\*[^*]*\*/;$')
EXIT_RES = (re.compile(r'^\{ SPU_DIRECT\(ctx, .+\); \}$'), re.compile(r'^SPU_RET(?:_REG)?\(ctx(?:, \d+)?\);$'))


def tree_files(root):
    return sorted(glob.glob(os.path.join(root, 'spu/*/spu_recomp.c')) +
                  glob.glob(os.path.join(root, 'lle_spu/*/spu_recomp.c')))


def read(path):
    with open(path, 'rb') as f:
        return f.read().decode('utf-8', errors='surrogateescape')


def write(path, text):
    with open(path, 'wb') as f:
        f.write(text.encode('utf-8', errors='surrogateescape'))


def balanced(s):
    d = 0
    for ch in s:
        if ch == '(':
            d += 1
        elif ch == ')':
            d -= 1
            if d < 0:
                return False
    return d == 0


def pure(expr):
    """expr reads the context only through ctx->gpr[N] and calls only allowlisted helpers."""
    if not balanced(expr) or ';' in expr or '{' in expr or '=' in expr.replace('==', '').replace('!=', '').replace('<=', '').replace('>=', ''):
        return False
    rest = GPR_RE.sub('G', expr).replace('ctx->code_base', 'CB')   # code_base: a ctx field LS cannot reach
    if re.search(r'\bctx\b', rest):
        return False
    for m in CALL_RE.finditer(rest):
        if m.group(1) not in PURE_HELPERS:
            return False
    return True


def classify(s):
    """(kind, info) for one body line s (indentation stripped)."""
    if s == '' or NOP_RE.match(s) or s == 'SPU_LSDBG_LOCALS':   # (inF1: a per-function debug-gate snapshot)
        return 'nop', None
    m = LABEL_RE.match(s)
    if m:
        return 'label', m.group(1)
    m = GOTO_RE.match(s)
    if m:
        return 'goto', m.group(1)
    m = CGOTO_RE.match(s)
    if m and pure(m.group(1)):
        return 'cgoto', m.group(2)
    m = CEXIT_RE.match(s)
    if m and pure(m.group(1)) and balanced(m.group(2)):
        return 'cexit', None
    m = ASSIGN_RE.match(s)
    if m:
        rhs = m.group(2)
        k = LSR_RE.match(rhs)
        if k and pure(k.group(1)):
            return 'lsr', int(m.group(1))
        if pure(rhs):
            return 'pure', int(m.group(1))
    m = LSW_RE.match(s)
    if m and pure(m.group(1)):
        return 'lsw', None
    if any(r.match(s) for r in EXIT_RES) or (s.endswith('return;') and not s.startswith('if')):
        return 'exit', None
    return 'barrier', None


def functions(lines):
    i, n = 0, len(lines)
    while i < n:
        m = FDEF_RE.match(lines[i])
        if not m:
            i += 1
            continue
        j = i + 1
        while j < n and lines[j] != '}':
            if FDEF_RE.match(lines[j]):
                raise Refuse('function %s has no closing brace' % m.group(1))
            j += 1
        if j >= n:
            raise Refuse('function %s runs off the file' % m.group(1))
        yield m.group(1), i + 1, j
        i = j + 1


def bits(mask):
    out, k = [], 0
    while mask:
        if mask & 1:
            out.append(k)
        mask >>= 1
        k += 1
    return out


FOP_RE = re.compile(r'\bspu_(fa|fs|fm|fma|fms|fnms)_lean\(([^()]*)\)')
MOVE_RE = re.compile(r'^spu_(?:ori|shlqbyi|rotqbyi)\(ctx->gpr\[(\d+)\], 0\)$')


def clean_word(w):
    w &= 0xFFFFFFFF
    e = (w >> 23) & 0xFF
    return w == 0 or 1 <= e <= 254


def clean_rhs(rhs, v):
    """rhs (original text) gives a clean approx float in every lane?"""
    if re.match(r'^spu_(?:fa|fs|fm|fma|fms|fnms)_lean\(', rhs) and balanced(rhs):
        return True
    m = MOVE_RE.match(rhs)
    if m:
        return bool(v >> int(m.group(1)) & 1)
    m = re.match(r'^spu_ilhu\((0x[0-9A-Fa-f]+|\d+)\)$', rhs)
    if m:
        return clean_word((int(m.group(1), 0) & 0xFFFF) << 16)
    m = re.match(r'^spu_(?:il|ila|fsmbi)\((0x[0-9A-Fa-f]+|\d+)\)$', rhs)
    if m:
        return int(m.group(1), 0) == 0
    return False


def fc_rewrite(t, clean):
    """spu_fX_lean(a, b[, c]) -> SPUOPT_FX(ca, cb[, cc], a, b[, c]) with cN = 1 for a clean local."""
    n = [0]

    def rep(m):
        ops = [o.strip() for o in m.group(2).split(',')]
        fl = []
        for o in ops:
            g = re.match(r'^g(\d+)$', o)
            c = 1 if g and clean >> int(g.group(1)) & 1 else 0
            n[0] += c
            fl.append(str(c))
        if not any(c == '1' for c in fl):
            return m.group(0)
        return 'SPUOPT_%s(%s, %s)' % (m.group(1).upper(), ', '.join(fl), ', '.join(ops))
    return FOP_RE.sub(rep, t), n[0]


LSREG = 128          # pseudo register: the cached ctx->ls (pass ls)
ALL = (1 << 129) - 1


def opt_function(lines, lo, hi, passes, edits, adds, st):
    """lines[lo:hi] = body. edits[i] = replacement of line i; adds[i] = (before, after) added lines.

    Scheme (write-through, read-local): every register write in a rewritten line still stores to
    ctx->gpr at once unless the tool proves the stored value is never observed (DSE below); reads
    come from the local, loaded from ctx->gpr lazily (just before the first read on a path where it
    is not known valid; before a loop label on the fall-through edge when the loop keeps it valid).
    Barriers (anything not understood) invalidate every local. So ctx->gpr is current at every
    barrier, exit and conditional exit, and between them only LS accesses run, which cannot reach
    ctx->gpr or ctx->ls."""
    body = list(range(lo, hi))
    if not body:
        return
    kinds = {}
    labels = {}
    for i in body:
        k, info = classify(lines[i].strip())
        kinds[i] = (k, info)
        if k == 'label':
            if info in labels:
                raise Refuse('duplicate label %s' % info)
            labels[info] = i
    for i in body:
        k, info = kinds[i]
        if k in ('barrier', 'exit', 'cexit', 'pure', 'lsr', 'lsw') and re.search(r'\bgoto\b|\bloc_[0-9A-Fa-f]+:', lines[i]):
            raise Refuse('a goto/label the passes do not parse at line %d' % (i + 1))
        if k in ('goto', 'cgoto') and info not in labels:
            raise Refuse('goto to a label outside its function at line %d' % (i + 1))
    use_ls_pass = 'ls' in passes
    RD, WR = {}, {}
    for i in body:
        k, info = kinds[i]
        r = 0
        if k in ('pure', 'lsr', 'lsw', 'cgoto', 'cexit'):
            t = lines[i].strip()
            if k in ('pure', 'lsr'):
                t = t.split(' = ', 1)[1]
            for g in GPR_RE.findall(t):
                r |= 1 << int(g)
            if k in ('lsr', 'lsw') and use_ls_pass:
                r |= 1 << LSREG
        RD[i] = r
        WR[i] = (1 << info) if k in ('pure', 'lsr') else 0

    def succs(i):
        k, info = kinds[i]
        nxt = i + 1 if i + 1 < hi else 'end'
        if k == 'goto':
            return [labels[info]]
        if k == 'cgoto':
            return [labels[info], nxt]
        if k == 'exit':
            return []
        return [nxt]

    # reachability
    reach = set()
    work = [lo]
    while work:
        i = work.pop()
        if i in reach or i == 'end':
            continue
        reach.add(i)
        work.extend(succs(i))
    order = [i for i in body if i in reach]
    preds = {i: [] for i in order}
    end_reached = False
    for i in order:
        for s2 in succs(i):
            if s2 == 'end':
                end_reached = True
            else:
                preds[s2].append(i)
    if not any(RD[i] or WR[i] for i in order):
        return

    # upward-exposed local reads after each line (for loop pre-label reloads)
    def live_reads():
        lin = {i: 0 for i in order}
        changed = True
        while changed:
            changed = False
            for i in reversed(order):
                k = kinds[i][0]
                out = 0
                for s2 in succs(i):
                    if s2 != 'end':
                        out |= lin[s2]
                if k in ('barrier', 'exit'):
                    v = 0
                else:
                    v = RD[i] | (out & ~WR[i])
                if v != lin[i]:
                    lin[i] = v
                    changed = True
        return lin

    LR = live_reads()
    edge_rl = {}      # label line -> mask reloaded on its fall-through edge

    def valid():
        vin = {i: None for i in order}
        vin[lo] = 0
        changed = True
        while changed:
            changed = False
            for i in order:
                if i == lo:
                    v = 0
                else:
                    v = None
                    for p in preds[i]:
                        o = vout(p, vin)
                        if o is None:
                            continue
                        if p == i - 1 and kinds[i][0] == 'label':
                            o |= edge_rl.get(i, 0)
                        v = o if v is None else (v & o)
                    if i == lo:
                        v = 0
                if v is not None and v != vin[i]:
                    vin[i] = v
                    changed = True
        return vin

    def vout(i, vin):
        v = vin[i]
        if v is None:
            return ALL         # not yet reached: top
        k = kinds[i][0]
        if k in ('barrier', 'exit'):
            return 0
        return v | RD[i] | WR[i]

    vin = valid()
    for _ in range(8):
        grew = False
        for L, li in labels.items():
            if li not in reach or li - 1 not in reach or li - 1 < lo:
                continue
            if li not in [s2 for s2 in succs(li - 1)]:
                continue        # no fall-through edge
            others = [p for p in preds[li] if p != li - 1]
            if not others:
                continue
            ov = ALL
            for p in others:
                ov &= vout(p, vin)
            want = LR[li] & ov & ~vout(li - 1, vin) & ~edge_rl.get(li, 0)
            if want:
                edge_rl[li] = edge_rl.get(li, 0) | want
                grew = True
        if not grew:
            break
        vin = valid()
    if lo in labels.values():
        pass
    RL = {i: RD[i] & ~vin[i] for i in order}

    # backward liveness of the MEMORY value of each register (observed at barriers, exits, conditional
    # exits, falling off the end, and at the lazy reloads); a write whose memory value is dead skips
    # its store (the local stays valid until the overwrite, which comes before any observation).
    min_ = {i: 0 for i in order}
    changed = True
    while changed:
        changed = False
        for i in reversed(order):
            k = kinds[i][0]
            out = 0
            for s2 in succs(i):
                if s2 == 'end':
                    out |= ALL
                else:
                    out |= min_[s2]
                    if s2 == i + 1 and kinds[s2][0] == 'label':
                        out |= edge_rl.get(s2, 0)
            if k in ('barrier', 'exit', 'cexit'):
                v = ALL
            else:
                v = RL[i] | (out & ~WR[i])
            if v != min_[i]:
                min_[i] = v
                changed = True

    def mout(i):
        out = 0
        for s2 in succs(i):
            if s2 == 'end':
                out |= ALL
            else:
                out |= min_[s2]
                if s2 == i + 1 and kinds[s2][0] == 'label':
                    out |= edge_rl.get(s2, 0)
        return out

    # fc: must-analysis of registers holding a "clean" approx float (what spu__ax_out returns: +0 or
    # a normal single in every lane), so spu__ax_in on them is the identity and can be skipped.
    use_fc = 'fc' in passes
    CL = {}
    if use_fc:
        def cl_out(i, v):
            k, info = kinds[i]
            if k in ('barrier', 'exit'):
                return 0
            if k == 'lsr':
                return v & ~(1 << info)
            if k == 'pure':
                rhs = ASSIGN_RE.match(lines[i].strip()).group(2)
                return (v | (1 << info)) if clean_rhs(rhs, v) else (v & ~(1 << info))
            return v
        cin = {i: None for i in order}
        cin[lo] = 0
        changed = True
        while changed:
            changed = False
            for i in order:
                if i == lo:
                    continue
                v = None
                for p in preds[i]:
                    if cin[p] is None:
                        continue
                    o = cl_out(p, cin[p])
                    v = o if v is None else (v & o)
                if v is not None and v != cin[i]:
                    cin[i] = v
                    changed = True
        CL = cin

    R = 0
    for i in order:
        R |= RD[i] | WR[i]
    regs = [r for r in bits(R) if r != LSREG]
    use_ls = bool(R >> LSREG & 1)

    def sub(t):
        t = GPR_RE.sub(lambda m: 'g' + m.group(1), t)
        if use_ls:
            t = t.replace('spu_ls_read128_lean(ctx, ', 'SPUOPT_LSR(ctx, ls_, ').replace('spu_ls_write128_lean(ctx, ', 'SPUOPT_LSW(ctx, ls_, ')
        return t.replace('spu_selb(', 'SPUOPT_SELB(')

    def reload(mask):
        return ' '.join(('ls_ = ctx->ls;' if r == LSREG else 'g%d = ctx->gpr[%d];' % (r, r)) for r in bits(mask))

    decl = []
    if regs:
        decl.append('u128 ' + ', '.join('g%d' % r for r in regs) + ';')
    if use_ls:
        decl.append('uint8_t* ls_;')
    adds.setdefault(lo - 1, ([], []))[1].append(IND + ' '.join(decl))
    st['functions'] += 1
    for li, m in edge_rl.items():
        adds.setdefault(li, ([], []))[0].append(IND + reload(m))
        st['edge_reloads'] += len(bits(m))
    for i in order:
        k, info = kinds[i]
        ind = lines[i][:len(lines[i]) - len(lines[i].lstrip())]
        t = lines[i].strip()
        if RL[i]:
            adds.setdefault(i, ([], []))[0].append(ind + reload(RL[i]))
            st['reloads'] += len(bits(RL[i]))
        if k in ('pure', 'lsr'):
            keep = mout(i) >> info & 1
            body_t = sub(t)
            if use_fc and k == 'pure':
                body_t, nfc = fc_rewrite(body_t, CL[i] or 0)
                st['fc_operands'] += nfc
            edits[i] = ind + body_t + ((' ctx->gpr[%d] = g%d;' % (info, info)) if keep else '')
            st[k] += 1
            if not keep:
                st['dead_stores'] += 1
        elif k in ('lsw', 'cgoto', 'cexit'):
            edits[i] = ind + sub(t)
            st[k] += 1
        elif k in ('barrier', 'exit'):
            st[k] += 1


PRELUDE = r'''/* gen_spuopt.py: LS accessors on a cached ctx->ls (rc/ls passes). Same access as spu_ls_*128_lean. */
#if defined(SPU_LS_NO_DIAG) && defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS)
#define SPUOPT_LSR(ctx, ls, a) __extension__ ({ u128 _v; vst1q_u8(_v._u8, vrev32q_u8(vld1q_u8((ls) + ((uint32_t)(a) & (SPU_LS_MASK & ~0xFu))))); _v; })
#define SPUOPT_LSW(ctx, ls, a, val) do { u128 _w = (val); vst1q_u8((ls) + ((uint32_t)(a) & (SPU_LS_MASK & ~0xFu)), vrev32q_u8(vld1q_u8(_w._u8))); } while (0)
#else
#define SPUOPT_LSR(ctx, ls, a) ((void)(ls), spu_ls_read128_lean((ctx), (a)))
#define SPUOPT_LSW(ctx, ls, a, val) ((void)(ls), spu_ls_write128_lean((ctx), (a), (val)))
#endif
/* selb with its mask hidden from constant folding: with the registers in locals, NDK r29 clang
 * (LLVM 21) folds selb(shufb, shufb, fsmbi(K)) into a shuffle it cannot select ("Cannot select:
 * v16i8 = insert_vector_elt", or an ISel crash) for some K (0xFF, 0xFF00, 0x16F2, ...). The
 * empty asm costs no instruction. Same value as spu_selb. */
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline __attribute__((always_inline, unused)) u128 SPUOPT_SELB(u128 a, u128 b, u128 c) {
    uint32x4_t m = vld1q_u32(c._u32); __asm__("" : "+w"(m));
    u128 r; vst1q_u32(r._u32, vbslq_u32(m, vld1q_u32(b._u32), vld1q_u32(a._u32))); return r; }
#else
#define SPUOPT_SELB spu_selb
#endif
/* fc pass: SPUOPT_F*(clean flags..., operands...). Under SPU_APPROX_FLOAT the result of a lean float op
 * (spu__ax_out) is +0 or a normal single in each lane, and spu__ax_in of such a word is the word
 * itself (tests/test_axin_axout.c, every 32-bit pattern), so the operands flagged 1 skip spu__ax_in.
 * Otherwise (exact float build, the old in/out forms, no NEON) the flags are ignored. */
#if defined(SPU_APPROX_FLOAT) && !defined(SPU_APPROX_INOUT_OLD) && defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS)
#define SPUOPT_AXI(c, x) ((c) ? vreinterpretq_f32_u32(vld1q_u32((x)._u32)) : SPU__AX_F(spu__ax_in(x)))
#define SPUOPT_FA(ca, cb, a, b) spu__ax_out(vaddq_f32(SPUOPT_AXI(ca, a), SPUOPT_AXI(cb, b)))
#define SPUOPT_FS(ca, cb, a, b) spu__ax_out(vsubq_f32(SPUOPT_AXI(ca, a), SPUOPT_AXI(cb, b)))
#define SPUOPT_FM(ca, cb, a, b) spu__ax_out(vmulq_f32(SPUOPT_AXI(ca, a), SPUOPT_AXI(cb, b)))
#define SPUOPT_FMA(ca, cb, cc, a, b, c) spu__ax_out(vfmaq_f32(SPUOPT_AXI(cc, c), SPUOPT_AXI(ca, a), SPUOPT_AXI(cb, b)))
#define SPUOPT_FMS(ca, cb, cc, a, b, c) spu__ax_out(vfmaq_f32(vnegq_f32(SPUOPT_AXI(cc, c)), SPUOPT_AXI(ca, a), SPUOPT_AXI(cb, b)))
#define SPUOPT_FNMS(ca, cb, cc, a, b, c) spu__ax_out(vfmsq_f32(SPUOPT_AXI(cc, c), SPUOPT_AXI(ca, a), SPUOPT_AXI(cb, b)))
#else
#define SPUOPT_FA(ca, cb, a, b) spu_fa_lean(a, b)
#define SPUOPT_FS(ca, cb, a, b) spu_fs_lean(a, b)
#define SPUOPT_FM(ca, cb, a, b) spu_fm_lean(a, b)
#define SPUOPT_FMA(ca, cb, cc, a, b, c) spu_fma_lean(a, b, c)
#define SPUOPT_FMS(ca, cb, cc, a, b, c) spu_fms_lean(a, b, c)
#define SPUOPT_FNMS(ca, cb, cc, a, b, c) spu_fnms_lean(a, b, c)
#endif'''
ANCHOR_RE = re.compile(r'^#include "(?:\.\./\.\./runtime/spu/)?spu_helpers\.h"$')


def opt_text(text, passes):
    lines = text.split('\n')
    if any(MARK in l or ADD_MARK in l for l in lines):
        raise Refuse('already applied')
    edits, adds = {}, {}
    st = dict.fromkeys(('functions', 'pure', 'lsr', 'lsw', 'cgoto', 'cexit', 'barrier', 'exit', 'reloads', 'edge_reloads', 'dead_stores', 'fc_operands'), 0)
    for name, lo, hi in functions(lines):
        opt_function(lines, lo, hi, passes, edits, adds, st)
    if not edits and not adds:
        return None, st
    anchor = None
    if any('SPUOPT_' in v for v in edits.values()):
        k = [i for i, l in enumerate(lines) if ANCHOR_RE.match(l)]
        if len(k) != 1:
            raise Refuse('no unique spu_helpers.h include')
        anchor = k[0]
    out = []
    for i, l in enumerate(lines):
        before, after = adds.get(i, ([], []))
        out.extend(a + ADD_MARK for a in before)
        if i in edits and edits[i] != l:
            if '\r' in l:
                raise Refuse('CR in line %d' % (i + 1))
            out.append(edits[i] + MARK + l)
        else:
            out.append(l)
        out.extend(a + ADD_MARK for a in after)
        if i == anchor:
            out.extend(p + ADD_MARK for p in PRELUDE.split('\n'))
    return '\n'.join(out), st


def apply_file(args):
    path, passes, dry = args
    try:
        new, st = opt_text(read(path), passes)
    except Refuse as e:
        raise Refuse('%s: %s' % (path, e))
    if new is not None and not dry:
        write(path + TMP, new)
    return path, st


def revert_text(text):
    out = []
    for l in text.split('\n'):
        if l.endswith(ADD_MARK):
            continue
        k = l.find(MARK)
        out.append(l[k + len(MARK):] if k >= 0 else l)
    return '\n'.join(out)


def revert_file(path):
    text = read(path)
    if MARK not in text and ADD_MARK not in text:
        return path, False
    write(path, revert_text(text))
    return path, True


FC_EXPECT = (
    'SPU__NV_INLINE u128 spu_fa_lean(u128 a, u128 b) { return spu__ax_out(vaddq_f32(SPU__AX_F(spu__ax_in(a)), SPU__AX_F(spu__ax_in(b)))); }',
    'SPU__NV_INLINE u128 spu_fs_lean(u128 a, u128 b) { return spu__ax_out(vsubq_f32(SPU__AX_F(spu__ax_in(a)), SPU__AX_F(spu__ax_in(b)))); }',
    'SPU__NV_INLINE u128 spu_fm_lean(u128 a, u128 b) { return spu__ax_out(vmulq_f32(SPU__AX_F(spu__ax_in(a)), SPU__AX_F(spu__ax_in(b)))); }',
    'return spu__ax_out(vfmaq_f32(SPU__AX_F(spu__ax_in(c)), SPU__AX_F(spu__ax_in(a)), SPU__AX_F(spu__ax_in(b))));',
    'return spu__ax_out(vfmaq_f32(vnegq_f32(SPU__AX_F(spu__ax_in(c))), SPU__AX_F(spu__ax_in(a)), SPU__AX_F(spu__ax_in(b))));',
    'return spu__ax_out(vfmsq_f32(SPU__AX_F(spu__ax_in(c)), SPU__AX_F(spu__ax_in(a)), SPU__AX_F(spu__ax_in(b))));',
    '    return vandq_u32(c, vtstq_u32(x, vdupq_n_u32(0x7F800000u)));',
    '    return spu__nv_u128(vandq_u32(vreinterpretq_u32_f32(c), vcageq_f32(r, vdupq_n_f32(0x1p-126f))));',
)


def fc_header_ok(path):
    """fc assumes the SPU_APPROX_FLOAT lean float ops are exactly spu__ax_out(op(spu__ax_in(..))) with the
    in/out forms tests/test_axin_axout.c checked. Another helpers header (inF1's has a runtime rz switch
    in front of them) must not get the pass."""
    try:
        h = read(path)
    except OSError:
        return 'cannot read %s' % path
    for e in FC_EXPECT:
        if h.count(e) != 1:
            return '%s: expected line not found once: %s' % (path, e.strip())
    return None


def main():
    args = sys.argv[1:]
    passes = set(ALL_PASSES)
    j = os.cpu_count() or 4
    helpers = None
    rest = []
    i = 0
    while i < len(args):
        if args[i] == '--passes':
            passes = set(p for p in args[i + 1].split(',') if p)
            i += 2
        elif args[i] == '--helpers':
            helpers = args[i + 1]
            i += 2
        elif args[i] == '-j':
            j = int(args[i + 1])
            i += 2
        else:
            rest.append(args[i])
            i += 1
    if len(rest) != 2 or rest[0] not in ('apply', 'revert', 'check', 'status', 'stats'):
        sys.exit(__doc__)
    if passes - set(ALL_PASSES):
        sys.exit('gen_spuopt: unknown pass %s' % ','.join(sorted(passes - set(ALL_PASSES))))
    if ('ls' in passes or 'fc' in passes) and 'rc' not in passes:
        sys.exit('gen_spuopt: ls and fc need rc')
    mode, root = rest
    C = tree_files(root)
    if not C:
        sys.exit('gen_spuopt: no lifted SPU sources under %s' % root)
    if mode in ('apply', 'stats') and 'fc' in passes:
        hp = helpers or os.path.join(os.path.dirname(os.path.abspath(root)), 'ps3recomp-fork/runtime/spu/spu_helpers.h')
        why = fc_header_ok(hp)
        if why:
            sys.exit('gen_spuopt: fc refused (%s); run with --passes rc,ls or --helpers PATH' % why)
    if mode == 'check':
        h = hashlib.md5()
        for f in C:
            with open(f, 'rb') as fh:
                h.update(fh.read())
        print(h.hexdigest())
        return
    if mode == 'status':
        for f in C:
            t = read(f)
            print('%6d changed %5d added  %s' % (t.count(MARK), t.count(ADD_MARK), f))
        return
    if mode == 'revert':
        with Pool(j) as p:
            n = sum(1 for _, c in p.imap_unordered(revert_file, C) if c)
        print('reverted %d sources' % n)
        return
    tot = {}
    dry = mode == 'stats'
    try:
        with Pool(j) as p:
            for path, st in p.imap_unordered(apply_file, [(f, passes, dry) for f in C]):
                for k, v in st.items():
                    tot[k] = tot.get(k, 0) + v
    except Refuse as e:
        for f in C:
            if os.path.exists(f + TMP):
                os.remove(f + TMP)
        sys.exit('gen_spuopt: refused, nothing changed: %s' % e)
    if not dry:
        for f in C:
            if os.path.exists(f + TMP):
                os.replace(f + TMP, f)
    print('%s (%s) %d sources: %s' % ('would apply' if dry else 'applied', ','.join(sorted(passes)), len(C),
                                       ', '.join('%s %d' % kv for kv in sorted(tot.items()))))


if __name__ == '__main__':
    main()
