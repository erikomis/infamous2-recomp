#!/usr/bin/env python3
"""gen_liftopt.py apply|revert|check|status|exposure <infamous2-lle dir> [--passes cr,cs,vbyte] [--cr-model strict|ret|abi]
                [--cs-strict-slot] [--exposure-from DIR] [-j N]      (run with python3 -I)

Post-lift codegen passes for inFAMOUS 2's GENERATED lifted sources (untracked, so not a git patch), ported from
demons-souls-recomp/tools/lift_opt.py and re-derived against inF2's own lifter output. Edits the tree IN PLACE,
like gen_tramp.sh / gen_memfast.sh / gen_musttail.sh, and must run AFTER those three (apply refuses otherwise):

    gen_tramp.sh apply; gen_memfast.sh apply; gen_musttail.sh apply; python3 -I gen_liftopt.py apply DIR
    python3 -I gen_liftopt.py revert DIR; gen_musttail.sh revert; gen_memfast.sh revert; gen_tramp.sh revert

Passes (default: cr,cs,vbyte):
  cr     A compare (`{ int64_t a = ..; int64_t b = ..; uint32_t cr_val = ..; ctx->cr = ..; }`) whose CR field reaches
         a conditional branch as its only definition, with both operand GPRs unwritten on every path, is tested
         directly in the branch (never the SO bit: libsre has o-form ops that set XER[SO]). Its ctx->cr store is
         dropped when the field is dead. --cr-model (default strict):
           strict  every field is live at every call, tail, return, syscall, HLE call and unrecognised line, so a
                   store goes only when a later compare / full-field write overwrites it first on every path:
                   ctx->cr is exactly the original at every function boundary (no ABI assumption).
           ret     also CR0/1/5-7 dead at returns (PowerPC ABI; the tree has no read of a volatile field a callee
                   left on any path inside a function, but entry reads through tails/indirect targets are not
                   proven -- opt-in, needs an in-game A/B).
           abi     also dead at calls unless the callee reads them first; refuses while the tree-wide scan finds
                   unresolved reads (it does today: mfcr save sites and fragment entries).
  cs     `vm_write64(r1 + off, rN)` saves of callee-saved r14-r31 in the straight-line prologue are dropped when
         the lifter already restores rN from its `_cs_N` snapshot, `off` is rN's ABI slot (FPR save area below the
         back chain allowed for), nothing else in the function names those 8 bytes, r1 is never copied, there is
         no tail, indirect call/branch, switch or g_trampoline_fn, and no direct callee is a tail-entry fragment
         that snapshots a callee-saved register from the stack (`_cs_N = vm_read64(ctx->gpr[1] + ..)`).
  vbyte  vperm / lvlx / lvrx / lvsl / vadduwm / vsubuwm byte loops become NEON helpers on arm64 (tbl / add /
         sub; the same loops elsewhere), bit-identical (tbl gives 0 for an index >= 16 like the zero fill; lvrx at
         an aligned address loads nothing, as the loop; lvlx/lvrx read only the same aligned 16-byte block).

Not ported, see the report: so (libsre sets XER[SO]), noalias (ppu_stwcx32/64 read and other threads write
ctx->reserve_addr through g_active_ctx / g_resv_ctxs, which __restrict would let the compiler ignore), vscr (NJ=1
is real in inF2), nan (already in the lifter's helpers), mem (memfast covers it), drain/tail (musttail).

Every changed line carries the original after MARK (byte-exact revert); every added line ends with ADD_MARK.
`check` prints the md5 over all the files the four generators touch (same command as the siblings).
"""
import glob
import hashlib
import os
import re
import sys
from multiprocessing import Pool

MARK = ' // PPU_LIFTOPT (gen_liftopt.py) was: '
ADD_MARK = ' // PPU_LIFTOPT+ (gen_liftopt.py)'
ALL_PASSES = ('cr', 'cs', 'vbyte')
TMP = '.liftopt.tmp'
SIBLING_MARKS = ('PPU_MUSTTAIL (gen_musttail.sh)', 'PPU_MEMFAST (gen_memfast.sh)', 'PPU_TRAMP_CTX (gen_tramp.sh)')

FN = r'(?:lib[a-z0-9]+_)?func_[0-9A-Fa-f]+'


class Refuse(Exception):
    pass
FDEF_RE = re.compile(r'^void (' + FN + r')\(ppu_context\* ctx\) \{$')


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


def functions(lines):
    """Yield (name, first body line index, closing brace index) for every lifted function."""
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


# =============================================================================================
# cr
# =============================================================================================
CMP_RE = re.compile(
    r'^\{ (u?int(?:32|64)_t) a = (.+?); \1 b = (.+?); uint32_t cr_val = '
    r'\(\(a < b\) \? 8 : \(a > b\) \? 4 : 2\)(?: \| \(\(ctx->xer >> 31\) & 1u\))?; '
    r'ctx->cr = \(ctx->cr & ~\(0xFu << (\d+)\)\) \| \(cr_val << \4\); \}$')
OPERAND_RE = re.compile(r'^\((?:u?int(?:8|16|32|64)_t)\)(?:\((?:u?int(?:8|16|32|64)_t)\))?'
                        r'(?:ctx->gpr\[(\d+)\]|-?0x[0-9A-Fa-f]+|-?\d+)$')
FCMP_RE = re.compile(r'^\{ double a = .*cr_val = .*ctx->cr = \(ctx->cr & ~\(0xFu << (\d+)\)\) \| \(cr_val << \1\); \}$')
BR_RE = re.compile(r'^if \(\((!)?\(\(ctx->cr >> (\d+)\) & 1\)\)\) (?:goto (loc_[0-9A-Fa-f]+);|return;)$')
BR_RE2 = re.compile(r'^if \(\(\(ctx->cr >> (\d+)\) & 1\)\) (?:goto (loc_[0-9A-Fa-f]+);|return;)$')
BR_COND_RE = re.compile(r'\(\(ctx->cr >> \d+\) & 1\)')
GOTO_RE = re.compile(r'^goto (loc_[0-9A-Fa-f]+);$')
CALL_RE = re.compile(r'\(ctx\)|\(ctx,|, ctx\)')
GPR_WRITE_RE = re.compile(r'ctx->gpr\[(\d+)\]\s*(?:=|\+=|-=|\|=|&=|\^=|<<=|>>=|\*=|/=|%=)(?!=)')
MFCR_RE = re.compile(r'^ctx->gpr\[\d+\] = ctx->cr(?: & (0x[0-9A-Fa-f]+)u?)?;$')
CR_WHDR_RE = re.compile(r'ctx->cr = \(ctx->cr & (~\(0xFu << (\d+)\)|~?0x[0-9A-Fa-f]+u?)\) \|')
CR_RD_RE = re.compile(r'ctx->cr >> (?:\((\d+) - (\d+)\)|(\d+))')
LABEL_RE = re.compile(r'^(loc_[0-9A-Fa-f]+):\s*(.*)$')
CALL_EXACT_RE = re.compile(r'^(?:ctx->lr = (?:0x[0-9A-Fa-f]+|\d+); )?(?:(' + FN + r')|ps3_indirect_call)\(ctx\); DRAIN_TRAMPOLINE\(ctx\);$')
SYSCALL_RE = re.compile(r'^lv2_syscall\(ctx\);$')
PTAIL_RE = re.compile(r'^\{ \[\[clang::musttail\]\] return (' + FN + r')\(ctx\); \}$')
TAIL_ANY_RE = re.compile(r'\[\[clang::musttail\]\] return (' + FN + r')\(ctx\);')
COND_GOTO_RE = re.compile(r'^if \(([^{};]*)\) goto (loc_[0-9A-Fa-f]+);$')
COND_RET_RE = re.compile(r'^if \(([^{};]*)\) return;$')
GOTO_TARGETS_RE = re.compile(r'goto (loc_[0-9A-Fa-f]+)')
OPAQUE_GPR_RE = re.compile(r'&ctx->gpr|ctx->gpr\[(?!\d+\])|ctx->gpr(?!\[)')
ALLF = 0xFF
# field f = (28 - shift) / 4: CR0 = 0 ... CR7 = 7 (inF2's lifter: shift = (7 - bf) * 4). Volatile: CR0, CR1, CR5-7.
VOLATILE = 0b11100011
NONVOL = 0b00011100
CR6 = 1 << 6


def _fields_of_mask(m):
    ks = 0
    for f in range(8):
        if ((m >> (28 - 4 * f)) & 0xF) == 0:
            ks |= 1 << f
    return ks


def _fields_read(mask):
    r = 0
    for f in range(8):
        if (mask >> (28 - 4 * f)) & 0xF:
            r |= 1 << f
    return r


CR_RMW_RE = re.compile(r'ctx->cr = \(ctx->cr & (?:~\((?:0xF|1)u << (?:\(\d+ - \d+\)|\d+)\)|~?0x[0-9A-Fa-f]+u?)\)')


def _cr_reads(s):
    """Fields a line reads through `ctx->cr >> k`, ALLF if it names ctx->cr any other way. The read half of a
    read-modify-write of ctx->cr only passes the other bits through and is not counted."""
    uses = 0
    rest = CR_RMW_RE.sub('', s)
    for mm in CR_RD_RE.finditer(rest):
        k = int(mm.group(3)) if mm.group(3) is not None else int(mm.group(1)) - int(mm.group(2))
        uses |= 1 << ((31 - k) // 4)
    rest2 = CR_RD_RE.sub('', rest)
    rest2 = re.sub(r'ctx->cr\s*(?:=|\|=|&=|\^=)(?!=)', '', rest2)
    if 'ctx->cr' in rest2:
        return ALLF
    return uses


def _cr_other(s):
    """A line that touches ctx->cr and is not a recognised compare or branch:
    (fields it fully overwrites, fields it reads, whether it writes ctx->cr in a way not modelled)."""
    kills, uses = 0, 0
    rest = s
    m = CR_WHDR_RE.search(rest)
    if m:
        t = m.group(1)
        if t.startswith('~(0xFu <<'):
            mask = ~(0xF << int(m.group(2))) & 0xFFFFFFFF
        elif t.startswith('~'):
            mask = ~int(t[1:].rstrip('u'), 16) & 0xFFFFFFFF
        else:
            mask = int(t.rstrip('u'), 16) & 0xFFFFFFFF
        kills = _fields_of_mask(mask)
        for f in range(8):
            if ((mask >> (28 - 4 * f)) & 0xF) not in (0, 0xF):
                return 0, ALLF, True
        rest = rest[:m.start()] + rest[m.end():]
    elif re.search(r'ctx->cr\s*(?:=|\|=|&=|\^=|<<=|>>=)(?!=)', rest):
        return 0, ALLF, True
    for mm in CR_RD_RE.finditer(rest):
        k = int(mm.group(3)) if mm.group(3) is not None else int(mm.group(1)) - int(mm.group(2))
        uses |= 1 << ((31 - k) // 4)
    rest2 = CR_RD_RE.sub('', rest)
    if 'ctx->cr' in rest2:
        weird = bool(re.search(r'ctx->cr\s*(?:=|\|=|&=|\^=|<<=|>>=)(?!=)', rest2))
        return kills, ALLF, weird
    return kills, uses, False


class Node:
    __slots__ = ('kind', 'line', 'f', 'T', 'A', 'B', 'regs', 'neg', 'bit', 'target', 'kills', 'uses',
                 'writes', 'weird', 'succ', 'callee', 'rd', 'tails')

    def __init__(self, kind, line):
        self.kind = kind
        self.line = line
        self.f = self.T = self.A = self.B = None
        self.regs = ()
        self.neg = False
        self.bit = 0
        self.target = None
        self.kills = 0
        self.uses = 0
        self.writes = ()
        self.weird = False
        self.succ = None
        self.callee = None      # call: name, or '' for ps3_indirect_call
        self.rd = 0             # fields this line itself reads (exposure scan)
        self.tails = None       # list of tail targets (name, or '' = unknown) leaving from this line


def strip_comments(lines, lo, hi):
    """Yield (index, text) with comments removed; lines that are only comment are skipped."""
    in_cmt = False
    for idx in range(lo, hi):
        t = lines[idx]
        out = ''
        while t:
            if in_cmt:
                k = t.find('*/')
                if k < 0:
                    t = ''
                    break
                t = t[k + 2:]
                in_cmt = False
                continue
            k = t.find('/*')
            k2 = t.find('//')
            if k2 >= 0 and (k < 0 or k2 < k):
                out += t[:k2]
                break
            if k < 0:
                out += t
                break
            out += t[:k]
            t = t[k + 2:]
            in_cmt = True
        out = out.strip()
        if out:
            yield idx, out


def _tails_of(s):
    t = TAIL_ANY_RE.findall(s)
    if 'ps3_indirect_call(ctx); return;' in s or 'ps3_indirect_call_to(' in s and 'return' in s:
        t.append('')
    if 'g_trampoline_fn' in s:
        t.append('')
    return t


NONVOL_BITS = 0x00FFF000        # CR2-CR4 (shift 20, 16, 12)


def mfcr_idiom(lines, lo, hi, R):
    """True when every read of gpr[R] in the function is a CR move-to with a mask inside CR2-CR4, or a store to a
    stack slot whose every reload goes to registers that are only read that way: the save/restore of the
    non-volatile fields, so the volatile bits an mfcr copies into R are never consumed."""
    def reads_ok(reg, slots):
        pat = 'ctx->gpr[%d]' % reg
        mt = re.compile(r'^ctx->cr = \(ctx->cr & 0x[0-9A-Fa-f]+u\) \| \(\(uint32_t\)ctx->gpr\[%d\] & (0x[0-9A-Fa-f]+)u\);$' % reg)
        st = re.compile(r'^vm_write(?:32|64)\(ctx->gpr\[1\] \+ (-?0x[0-9A-Fa-f]+|-?\d+), ctx->gpr\[%d\]\);$' % reg)
        wr = re.compile(r'^ctx->gpr\[%d\] = ' % reg)
        for i in range(lo, hi):
            l = lines[i]
            if pat not in l:
                continue
            t = l.strip()
            if t == pat + ' = ctx->cr;':
                continue
            m = mt.match(t)
            if m:
                if int(m.group(1), 16) & ~NONVOL_BITS:
                    return False
                continue
            m = st.match(t)
            if m:
                slots.add(int(m.group(1), 0))
                continue
            if wr.match(t) and t.count(pat) == 1:
                continue             # a pure write (its value is checked where it is read)
            return False
        return True
    slots = set()
    if not reads_ok(R, slots):
        return False
    if not slots:
        return True
    # every mention of a slot must be a store of R or a reload into a register read only as above
    rl = re.compile(r'^ctx->gpr\[(\d+)\] = vm_read(?:32|64)\(ctx->gpr\[1\] \+ (-?0x[0-9A-Fa-f]+|-?\d+)\);$')
    regs = set()
    for i in range(lo, hi):
        l = lines[i]
        if 'ctx->gpr[1]' not in l:
            continue
        for m in re.finditer(r'ctx->gpr\[1\] \+ (?:\(int64_t\)\()?(-?0x[0-9A-Fa-f]+|-?\d+)', l):
            if any(abs(int(m.group(1), 0) - k) < 8 for k in slots):
                t = l.strip()
                mm = rl.match(t)
                if mm and int(mm.group(2), 0) in slots:
                    regs.add(int(mm.group(1)))
                elif re.match(r'^vm_write(?:32|64)\(ctx->gpr\[1\] \+ (-?0x[0-9A-Fa-f]+|-?\d+), ctx->gpr\[%d\]\);$' % R, t):
                    pass
                else:
                    return False
    for r in regs:
        s2 = set()
        if r != R and (not reads_ok(r, s2) or s2):
            return False
    return True


def classify(lines, lo, hi):
    nodes, label_at = [], {}
    for idx, s in strip_comments(lines, lo, hi):
        m = LABEL_RE.match(s)
        if m:
            nd = Node('label', idx)
            nd.target = m.group(1)
            label_at[m.group(1)] = len(nodes)
            nodes.append(nd)
            s = m.group(2).strip()
            if not s:
                continue
        m = CMP_RE.match(s)
        if m:
            T, X, Y, sh = m.group(1), m.group(2), m.group(3), int(m.group(4))
            mx, my = OPERAND_RE.match(X), OPERAND_RE.match(Y)
            nd = Node('cmp', idx)
            nd.f = (28 - sh) // 4
            nd.kills = 1 << nd.f
            if mx and my and sh % 4 == 0:
                nd.T, nd.A, nd.B = T, X, Y
                nd.regs = tuple(int(g) for g in (mx.group(1), my.group(1)) if g is not None)
            nodes.append(nd)
            continue
        m = FCMP_RE.match(s)
        if m:
            nd = Node('cmp', idx)
            nd.f = (28 - int(m.group(1))) // 4
            nd.kills = 1 << nd.f
            nodes.append(nd)
            continue
        m = BR_RE.match(s)
        neg = False
        if m:
            neg, k, tgt = m.group(1) is not None, int(m.group(2)), m.group(3)
        else:
            m = BR_RE2.match(s)
            if m:
                k, tgt = int(m.group(1)), m.group(2)
        if m:
            nd = Node('br', idx)
            nd.neg = neg
            nd.bit = k % 4                      # 3 LT, 2 GT, 1 EQ, 0 SO
            nd.f = (31 - k) // 4
            nd.uses = nd.rd = 1 << nd.f
            nd.target = tgt
            nodes.append(nd)
            continue
        writes = tuple(int(x) for x in GPR_WRITE_RE.findall(s))
        if 'ctx->cr' in s:
            mm = MFCR_RE.match(s)
            if mm:
                nd = Node('mfcr', idx)
                nd.uses = nd.rd = _fields_read(int(mm.group(1), 16)) if mm.group(1) else ALLF
                if nd.rd & VOLATILE and mfcr_idiom(lines, lo, hi, int(re.match(r'ctx->gpr\[(\d+)\]', s).group(1))):
                    nd.rd &= NONVOL      # exposure scan only: the volatile bits are never consumed
            elif 'goto' in s or 'return' in s or CALL_RE.search(s) or '{' in s and ('if' in s or 'else' in s):
                nd = Node('complex', idx)
                nd.uses = ALLF
                nd.rd = _cr_reads(s)
                nd.target = GOTO_TARGETS_RE.findall(s)
                nd.tails = _tails_of(s)
                nd.weird = bool(re.search(r'ctx->cr\s*(?:=|\|=|&=|\^=|<<=|>>=)(?!=)', s))
            else:
                nd = Node('crother', idx)
                nd.kills, nd.uses, nd.weird = _cr_other(s)
                nd.rd = _cr_reads(s)
            nd.writes = writes
            nodes.append(nd)
            continue
        if s.startswith('switch ('):
            nd = Node('switch', idx)
            nd.uses = ALLF
            nd.target = GOTO_TARGETS_RE.findall(s)
            nd.tails = _tails_of(s)
            nodes.append(nd)
            continue
        m = GOTO_RE.match(s)
        if m:
            nd = Node('goto', idx)
            nd.target = m.group(1)
            nodes.append(nd)
            continue
        if s == 'return;':
            nd = Node('ret', idx)
            nd.uses = NONVOL
            nodes.append(nd)
            continue
        m = PTAIL_RE.match(s)
        if m:
            nd = Node('ptail', idx)
            nd.uses = ALLF
            nd.tails = [m.group(1)]
            nodes.append(nd)
            continue
        m = CALL_EXACT_RE.match(s)
        if m:
            nd = Node('call', idx)
            nd.callee = m.group(1) or ''
            nd.kills = VOLATILE
            nd.writes = writes
            nodes.append(nd)
            continue
        m = COND_GOTO_RE.match(s)
        if m and not CALL_RE.search(m.group(1)) and '*ctx' not in s and not OPAQUE_GPR_RE.search(s):
            nd = Node('cgoto', idx)
            nd.target = [m.group(2)]
            nd.writes = writes
            nodes.append(nd)
            continue
        m = COND_RET_RE.match(s)
        if m and not CALL_RE.search(m.group(1)) and '*ctx' not in s and not OPAQUE_GPR_RE.search(s):
            nd = Node('cret', idx)
            nd.uses = NONVOL
            nd.writes = writes
            nodes.append(nd)
            continue
        if ('goto ' in s or 'return' in s or CALL_RE.search(s) or '*ctx' in s or OPAQUE_GPR_RE.search(s)
                or 'g_trampoline_fn' in s or SYSCALL_RE.match(s)):
            # anything else that can transfer control, call out (syscalls and HLE calls included), or write
            # registers in a way not modelled: every CR field is live here and no compare operand survives it
            nd = Node('complex', idx)
            nd.uses = ALLF
            nd.target = GOTO_TARGETS_RE.findall(s)
            nd.tails = _tails_of(s)
            nodes.append(nd)
            continue
        if writes:
            nd = Node('plain', idx)
            nd.writes = writes
            nodes.append(nd)
    n = len(nodes)
    for i, nd in enumerate(nodes):
        k = nd.kind
        nx = [i + 1] if i + 1 < n else []
        tg = label_at.get
        if k == 'goto':
            t = tg(nd.target)
            nx = [t] if t is not None else []
            if t is None:
                nd.uses = ALLF
        elif k in ('cgoto', 'complex'):
            tl = []
            for x in (nd.target or []):
                t = tg(x)
                if t is None:
                    nd.uses = ALLF
                else:
                    tl.append(t)
            nx = nx + tl
        elif k == 'br':
            if nd.target:
                t = tg(nd.target)
                if t is None:
                    nd.uses = ALLF
                else:
                    nx = nx + [t]
        elif k == 'switch':
            tl = []
            for x in nd.target:
                t = tg(x)
                if t is None:
                    nd.uses = ALLF
                else:
                    tl.append(t)
            nx = tl
        elif k in ('ret', 'ptail'):
            nx = []
        nd.succ = nx
    return nodes, label_at


# --- exposure scan (whole tree) -------------------------------------------------------------
ORIG_ENTRY, ORIG_CALL = 1, 2


def _calls_in(line, tails):
    """Non-tail calls on a line: lifted names, '' for an indirect call."""
    t = list(tails or [])
    out = []
    for c in re.findall(r'\b(' + FN + r')\(ctx\)', line):
        if c in t:
            t.remove(c)
        else:
            out.append(c)
    n_ind = line.count('ps3_indirect_call(ctx)') + line.count('ps3_indirect_call_to(')
    out += [''] * max(0, n_ind - t.count(''))
    return out


def scan_function(lines, lo, hi):
    """Forward scan of where each CR field's value can come from (entry / a callee / this function).
    Returns (entry_reads, [(target, mask of fields still from entry)] for tails and calls, post-call reads)."""
    nodes, _ = classify(lines, lo, hi)
    n = len(nodes)
    if not n:
        return 0, [], []
    state = [None] * n
    state[0] = tuple([ORIG_ENTRY] * 8)
    work = [0]
    while work:
        i = work.pop()
        st = state[i]
        nd = nodes[i]
        k = nd.kind
        if k == 'cmp':
            l = list(st); l[nd.f] = 0; out = tuple(l)
        elif k == 'crother':
            l = list(st)
            for f in range(8):
                if (nd.kills >> f) & 1:
                    l[f] = 0
            out = tuple(l)
        elif k == 'call':
            out = tuple(ORIG_CALL if (VOLATILE >> f) & 1 else st[f] for f in range(8))
        elif k == 'complex' and _calls_in(lines[nd.line], nd.tails):
            out = tuple(st[f] | ORIG_CALL if (VOLATILE >> f) & 1 else st[f] for f in range(8))
        else:
            out = st
        for s_ in nd.succ:
            if state[s_] is None:
                state[s_] = out
                work.append(s_)
            else:
                new = tuple(a | b for a, b in zip(state[s_], out))
                if new != state[s_]:
                    state[s_] = new
                    work.append(s_)
    entry_reads = 0
    edges = []
    post = []
    for i, nd in enumerate(nodes):
        st = state[i]
        if st is None:
            continue
        ent = 0
        cal = 0
        for f in range(8):
            if st[f] & ORIG_ENTRY:
                ent |= 1 << f
            if st[f] & ORIG_CALL:
                cal |= 1 << f
        rd = nd.rd
        if rd:
            entry_reads |= rd & ent & VOLATILE
            if rd & cal & VOLATILE:
                post.append((lines[nd.line].strip()[:160], rd & cal & VOLATILE))
        if nd.kind == 'call':
            edges.append((nd.callee, ent & VOLATILE, 'call'))
        elif nd.kind == 'complex':
            for c in _calls_in(lines[nd.line], nd.tails):
                edges.append((c, ent & VOLATILE, 'call'))
        for t in (nd.tails or []):
            edges.append((t, ent & VOLATILE, 'tail'))
            if cal & VOLATILE:
                # a tail passes on what a callee left: the target reading it is a post-call read here
                edges.append((t, cal & VOLATILE, 'tailpost'))
    return entry_reads, edges, post


def scan_file(path):
    lines = read(path).split('\n')
    res = {}
    for name, lo, hi in functions(lines):
        res[name] = scan_function(lines, lo, hi)
    return res


def exposure(C, j):
    """Fields each function may read from its caller (directly, or through a callee/tail target that reads them
    before writing), and the post-call reads in the tree."""
    info = {}
    with Pool(j) as p:
        for r in p.imap_unordered(scan_file, C):
            info.update(r)
    exp = {f: v[0] for f, v in info.items()}
    changed = True
    while changed:
        changed = False
        glob_any = 0
        for v in exp.values():
            glob_any |= v
        for f, (er, edges, post) in info.items():
            m = exp[f]
            for t, ent, kind in edges:
                if kind == 'tailpost':
                    continue
                if not ent:
                    continue
                m |= ent & (exp.get(t, glob_any) if t else glob_any)
            if m != exp[f]:
                exp[f] = m
                changed = True
    glob_any = 0
    for v in exp.values():
        glob_any |= v
    posts = []
    for f, (er, edges, post) in info.items():
        for line, m in post:
            posts.append((f, m, line))
        for t, cal, kind in edges:
            if kind == 'tailpost' and cal & (exp.get(t, glob_any) if t else glob_any):
                posts.append((f, cal & (exp.get(t, glob_any) if t else glob_any), 'tail to %s' % (t or 'indirect')))
    return {f: m for f, m in exp.items() if m}, glob_any, posts


# --- the per-function rewrite ---------------------------------------------------------------
def opt_cr(lines, lo, hi, exposed, glob_exp, edits, model='strict'):
    """edits: dict line index -> new text ('' = drop). model: strict = every CR field is live at every call, tail
    and return (no ABI assumption: ctx->cr is exactly the original at every function boundary); ret = volatile
    fields dead at returns; abi = also dead at calls, unless the callee reads them first."""
    if not any('cr_val' in lines[i] for i in range(lo, hi)):
        return 0, 0
    nodes, label_at = classify(lines, lo, hi)
    n = len(nodes)
    cmp_ids = {}
    for i, nd in enumerate(nodes):
        if nd.kind == 'cmp':
            cmp_ids[i] = len(cmp_ids) + 1
        if nd.kind == 'call':
            if model == 'abi':
                nd.uses = CR6 | (exposed.get(nd.callee, 0) if nd.callee else glob_exp)
            else:
                nd.uses = ALLF
                nd.kills = 0
        elif model == 'strict' and nd.kind in ('ret', 'cret'):
            nd.uses = ALLF
    if not cmp_ids:
        return 0, 0
    reg_mask = {}
    for i, nd in enumerate(nodes):
        if nd.kind == 'cmp' and nd.A is not None:
            for r in nd.regs:
                reg_mask[r] = reg_mask.get(r, 0) | (1 << cmp_ids[i])
    all_op_mask = 0
    for v in reg_mask.values():
        all_op_mask |= v

    def kill_ops(st, mask):
        if not mask:
            return st
        out = None
        for f in range(8):
            if st[f] & mask:
                if out is None:
                    out = list(st)
                out[f] = (st[f] & ~mask) | 1
        return tuple(out) if out is not None else st

    def wmask(nd):
        m = 0
        for r in nd.writes:
            m |= reg_mask.get(r, 0)
        return m

    def transfer(i, st):
        nd = nodes[i]
        k = nd.kind
        if k == 'cmp':
            l = list(st)
            l[nd.f] = (1 << cmp_ids[i]) if nd.A is not None else 1
            return tuple(l)
        if k == 'crother':
            if nd.weird:
                return tuple([1] * 8)
            st = kill_ops(st, wmask(nd))
            if nd.kills:
                l = list(st)
                for f in range(8):
                    if (nd.kills >> f) & 1:
                        l[f] = 1
                return tuple(l)
            return st
        if k == 'call':
            st = kill_ops(st, all_op_mask)
            l = list(st)
            for f in range(8):
                if (VOLATILE >> f) & 1:
                    l[f] = 1                 # whatever the callee left
            return tuple(l)
        if k == 'complex':
            st = kill_ops(st, all_op_mask)
            return tuple([1] * 8) if nd.weird else st
        if k in ('plain', 'cgoto', 'cret', 'mfcr'):
            return kill_ops(st, wmask(nd))
        return st
    state = [None] * n
    state[0] = tuple([1] * 8)
    work = [0]
    inq = {0}
    while work:
        i = work.pop()
        inq.discard(i)
        out = transfer(i, state[i])
        for s_ in nodes[i].succ:
            if state[s_] is None:
                state[s_] = out
            else:
                new = tuple(a | b for a, b in zip(state[s_], out))
                if new == state[s_]:
                    continue
                state[s_] = new
            if s_ not in inq:
                inq.add(s_)
                work.append(s_)
    id2node = {c: j for j, c in cmp_ids.items()}
    fused = {}
    for i, nd in enumerate(nodes):
        if nd.kind != 'br' or state[i] is None or nd.bit == 0:
            continue
        s_ = state[i][nd.f]
        if s_ & 1 or s_ == 0 or (s_ & (s_ - 1)) != 0:
            continue
        ci = id2node.get(s_.bit_length() - 1)
        if ci is None or nodes[ci].A is None:
            continue
        fused[i] = ci
    use = [0] * n
    kill = [0] * n
    for i, nd in enumerate(nodes):
        u = nd.uses
        if nd.kind == 'br':
            u = 0 if i in fused else (1 << nd.f)
            if not nd.target:
                u |= ALLF if model == 'strict' else NONVOL
            elif nd.target not in label_at:
                u |= ALLF
        if i == n - 1 and nd.kind not in ('ret', 'ptail', 'goto', 'switch'):
            u |= ALLF                    # falls off the end (never in this lifter's output): assume anything
        use[i] = u
        kill[i] = nd.kills if nd.kind in ('cmp', 'crother', 'call') else 0
    live_in = [0] * n
    changed = True
    while changed:
        changed = False
        for i in range(n - 1, -1, -1):
            out = 0
            for s_ in nodes[i].succ:
                out |= live_in[s_]
            v = use[i] | (out & ~kill[i])
            if v != live_in[i]:
                live_in[i] = v
                changed = True
    n_fused = n_drop = 0
    for bi, ci in fused.items():
        b, c = nodes[bi], nodes[ci]
        op = {3: '<', 2: '>', 1: '=='}[b.bit]
        cond = '((%s)(%s) %s (%s)(%s))' % (c.T, c.A, op, c.T, c.B)
        l = lines[b.line]
        m = BR_COND_RE.search(l)
        edits[b.line] = l[:m.start()] + cond + l[m.end():]
        n_fused += 1
    for ci, c in ((i, nd) for i, nd in enumerate(nodes) if nd.kind == 'cmp'):
        if c.A is None:
            continue
        lo_ = 0
        for s_ in c.succ:
            lo_ |= live_in[s_]
        if not (lo_ >> c.f) & 1:
            edits[c.line] = ''
            n_drop += 1
    return n_fused, n_drop


# =============================================================================================
# cs
# =============================================================================================
CS_DECL_RE = re.compile(r'^\s+uint64_t _cs_(\d+) = ctx->gpr\[\1\];$')
CS_MEMSNAP_RE = re.compile(r'^\s+uint64_t _cs_(\d+) = vm_read64\(ctx->gpr\[1\] \+ ')
CS_REST_RE = re.compile(r'^\s+ctx->gpr\[(\d+)\] = _cs_\1;$')
CS_SAVE_RE = re.compile(r'^(\s+)vm_write64\(ctx->gpr\[1\] \+ (-?0x[0-9A-Fa-f]+|-?\d+), ctx->gpr\[(\d+)\]\);$')
FS_SAVE_RE = re.compile(r'^\s+\{ uint64_t tmp; memcpy\(&tmp, &ctx->fpr\[(\d+)\], 8\); vm_write64\(ctx->gpr\[1\] \+ (0x[0-9A-Fa-f]+|\d+), tmp\); \}$')
R1_OFF_RE = re.compile(r'ctx->gpr\[1\] \+ (?:\(int64_t\)\()?(-?0x[0-9A-Fa-f]+|-?\d+)\)?')
STDU_RE = re.compile(r'vm_write64\(ctx->gpr\[1\] \+ (-0x[0-9A-Fa-f]+), ctx->gpr\[1\]\); ctx->gpr\[1\] \+= \1;')
R1_WRITE_RE = re.compile(r'ctx->gpr\[1\] (?:=|\+=|-=)(?!=)')
EPI_RE = re.compile(r'^\s*ctx->gpr\[1\] = ctx->gpr\[1\] \+ \(int64_t\)\((0x[0-9A-Fa-f]+|\d+)\);$')
ENDS_PROLOGUE_RE = re.compile(r'^loc_|goto |return|g_trampoline_fn|\(ctx\)|\(ctx,|, ctx\)|switch |if ')
CALLEE_RE = re.compile(r'\b(' + FN + r')\(ctx\)')
WIDTH_RE = re.compile(r'vm_(?:read|write)(8|16|32|64)\($')
# r1 named any way other than `ctx->gpr[1] + <const>` / the stdu / the epilogue / a plain address use
R1_COPY_RE = re.compile(r'ctx->gpr\[1\](?!\s*\+\s*(?:\(int64_t\)\()?-?(?:0x[0-9A-Fa-f]+|\d+))(?!\s*(?:=|\+=)(?!=))')


BACKCHAIN_RE = re.compile(r'vm_read(?:32|64)\(ctx->gpr\[1\] \+ (?:0x0|0)\)')
DER_ADDR_RE = re.compile(r'^ctx->gpr\[(\d+)\] = ctx->gpr\[1\] \+ \(int64_t\)\((-?0x[0-9A-Fa-f]+|-?\d+)\);$')
DER_COPY_RE = re.compile(r'^ctx->gpr\[(\d+)\] = (?:ppc_rldicl\(ctx->gpr\[(\d+)\], 0, 32\)|ctx->gpr\[(\d+)\] \| ctx->gpr\[\3\]);$')
DER_ADD_RE = re.compile(r'^ctx->gpr\[(\d+)\] = ctx->gpr\[(\d+)\] \+ \(int64_t\)\((-?0x[0-9A-Fa-f]+|-?\d+)\);$')
BASE_RE = re.compile(r'(vm_(?:read|write)(8|16|32|64)\()?ctx->gpr\[(\d+)\]( \+ (?:\(int64_t\)\()?(-?0x[0-9A-Fa-f]+|-?\d+)\)?)?')


def derived_mentions(lines, lo, hi):
    """(offset from r1, width) of every access the function makes through a register holding an r1-based address
    (`addi rN, r1, K`, then copies / zero-extensions of it), or None when that cannot be told: a back-chain load
    (dynamic frames restore through it), such a register also set some other way, or used with an index."""
    der = {}
    for i in range(lo, hi):
        t = lines[i].strip()
        if BACKCHAIN_RE.search(t):
            return None
        m = DER_ADDR_RE.match(t)
        if m and m.group(1) != '1':              # r1 = r1 + frame is the epilogue
            r, k = int(m.group(1)), int(m.group(2), 0)
            if der.get(r, k) != k:
                return None
            der[r] = k
    changed = True
    while changed:
        changed = False
        for i in range(lo, hi):
            t = lines[i].strip()
            m = DER_COPY_RE.match(t)
            if m:
                src, d, k = int(m.group(2) or m.group(3)), int(m.group(1)), 0
            else:
                m = DER_ADD_RE.match(t)
                if not m:
                    continue
                d, src, k = int(m.group(1)), int(m.group(2)), int(m.group(3), 0)
            if src in der and d != 1:
                if d not in der:
                    der[d] = der[src] + k
                    changed = True
                elif der[d] != der[src] + k:
                    return None
    if not der:
        return []
    out = []
    for i in range(lo, hi):
        l = lines[i]
        t = l.strip()
        for r in der:
            pat = 'ctx->gpr[%d]' % r
            if pat not in l:
                continue
            m = re.match(r'^ctx->gpr\[%d\] = ' % r, t)
            if m and not (DER_ADDR_RE.match(t) or DER_COPY_RE.match(t) or DER_ADD_RE.match(t)):
                return None                      # the register is also set to something else
            m = re.match(r'^ctx->gpr\[(\d+)\] = (.*)$', t)
            if m and int(m.group(1)) != r and pat in m.group(2) and not (DER_COPY_RE.match(t) or DER_ADD_RE.match(t)):
                rhs = re.sub(r'vm_read(?:8|16|32|64)\(ctx->gpr\[%d\](?: \+ (?:-?0x[0-9A-Fa-f]+|-?\d+))?\)' % r, '', m.group(2))
                if pat in rhs:
                    return None                  # arithmetic on the stack address: where it points is not followed
            for b in BASE_RE.finditer(l):
                if int(b.group(3)) != r:
                    continue
                rest = l[b.end():b.end() + 12]
                if b.group(4):
                    w = int(b.group(2)) // 8 if b.group(1) else 16
                    out.append((der[r] + int(b.group(5), 0), w))
                elif rest.startswith(' + ctx->gpr['):
                    return None                  # indexed through it
                else:
                    out.append((der[r], 16))     # plain use: as an address, or a vector access at offset 0
    return out


def opt_cs(lines, lo, hi, memsnap, edits, use_fpr_area=True):
    body = range(lo, hi)
    decls = set()
    for i in body:
        m = CS_DECL_RE.match(lines[i])
        if m:
            decls.add(int(m.group(1)))
    if not decls:
        return 0
    for i in body:
        l = lines[i]
        if ('g_trampoline_fn' in l or 'ps3_indirect_call' in l or 'musttail' in l or 'switch (' in l
                or CS_MEMSNAP_RE.match(l)):
            return 0
        for c in CALLEE_RE.findall(l):
            if c in memsnap:
                return 0
        if 'ctx->gpr[1]' in l and R1_COPY_RE.search(STDU_RE.sub('', l)):
            return 0
    restored, frame, n_stdu = set(), 0, 0
    for i in body:
        l = lines[i]
        m = CS_REST_RE.match(l)
        if m:
            restored.add(int(m.group(1)))
        m = STDU_RE.search(l)
        if m:
            frame = -int(m.group(1), 0)
            n_stdu += 1
    if n_stdu != 1:
        return 0
    for i in body:
        l = lines[i]
        if STDU_RE.search(l):
            continue
        if R1_WRITE_RE.search(l):
            m = EPI_RE.search(l)
            if not m or int(m.group(1), 0) != frame:
                return 0
    # the prologue: up to the first label, branch, call or return
    pro_end = hi
    fmin = 32
    for i in body:
        s = lines[i].strip()
        if ENDS_PROLOGUE_RE.search(s):
            pro_end = i
            break
        m = FS_SAVE_RE.match(lines[i])
        if m and int(m.group(2), 0) == frame - 8 * (32 - int(m.group(1))):
            fmin = min(fmin, int(m.group(1)))
    fpr_area = 8 * (32 - fmin) if use_fpr_area else 0
    saves = {}
    for i in range(lo, pro_end):
        m = CS_SAVE_RE.match(lines[i])
        if m:
            reg, off = int(m.group(3)), int(m.group(2), 0)
            if (14 <= reg <= 31 and reg in decls and reg in restored
                    and off == frame - fpr_area - 8 * (32 - reg)):
                saves[i] = (off, reg)
    if not saves:
        return 0
    # every other r1-relative mention, in both bases (the offset may be relative to r1 before the stdu or after
    # the epilogue: new-frame offset o + frame), with its access width (16 when not a plain vm_read/vm_write:
    # vector accesses, addresses taken)
    seen = []
    for i in body:
        l = lines[i]
        if 'ctx->gpr[1]' not in l or i in saves or STDU_RE.search(l) or EPI_RE.match(l):
            continue
        for m in R1_OFF_RE.finditer(l):
            o = int(m.group(1), 0)
            w = WIDTH_RE.search(l[:m.start()])
            w = int(w.group(1)) // 8 if w else 16
            seen.append((o, w))
            seen.append((o + frame, w))
    dm = derived_mentions(lines, lo, hi)
    if dm is None:
        return 0
    for o, w in dm:
        seen.append((o, w))
        seen.append((o + frame, w))
    n = 0
    for i, (off, reg) in saves.items():
        if any(o < off + 8 and off < o + w for o, w in seen):
            continue
        edits[i] = ''
        n += 1
    return n


# =============================================================================================
# vbyte
# =============================================================================================
VMX_ANCHOR = '#include "ppu_vmx.h"   /* exact VMX semantics (runtime/ppu/ppu_vmx.h) */'
VBYTE_HELPERS = r"""/* gen_liftopt.py vbyte: the lifter's VMX byte loops as helpers (from demons-souls-recomp lift_opt.py). */
#ifndef LIFT_OPT_VBYTE
#define LIFT_OPT_VBYTE 1
#if defined(__aarch64__) && !defined(PPU_NO_NEON_VBYTE)
#define LO_VB static inline __attribute__((always_inline))
LO_VB uint8x16_t lo_iota16(void) { const uint8x16_t i = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15}; return i; }
LO_VB void ppu_vperm_x(void* d, const void* a, const void* b, const void* c) {
    uint8x16x2_t t; t.val[0] = vld1q_u8((const uint8_t*)a); t.val[1] = vld1q_u8((const uint8_t*)b);
    vst1q_u8((uint8_t*)d, vqtbl2q_u8(t, vandq_u8(vld1q_u8((const uint8_t*)c), vdupq_n_u8(0x1F)))); }
LO_VB void ppu_lvlx_x(void* d, uint64_t ea) {
    const uint8x16_t v = vld1q_u8(vm_base + (uint32_t)(ea & ~0xFULL));
    vst1q_u8((uint8_t*)d, vqtbl1q_u8(v, vaddq_u8(lo_iota16(), vdupq_n_u8((uint8_t)(ea & 0xF))))); }
LO_VB void ppu_lvrx_x(void* d, uint64_t ea) {
    if (!(ea & 0xF)) { vst1q_u8((uint8_t*)d, vdupq_n_u8(0)); return; }
    const uint8x16_t v = vld1q_u8(vm_base + (uint32_t)(ea & ~0xFULL));
    vst1q_u8((uint8_t*)d, vqtbl1q_u8(v, vaddq_u8(lo_iota16(), vdupq_n_u8((uint8_t)((ea & 0xF) - 16))))); }
LO_VB void ppu_lvsl_x(void* d, uint8_t b) { vst1q_u8((uint8_t*)d, vaddq_u8(lo_iota16(), vdupq_n_u8(b))); }
LO_VB void ppu_vadduwm_x(void* d, const void* a, const void* b) {
    const uint32x4_t x = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8((const uint8_t*)a)));
    const uint32x4_t y = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8((const uint8_t*)b)));
    vst1q_u8((uint8_t*)d, vrev32q_u8(vreinterpretq_u8_u32(vaddq_u32(x, y)))); }
LO_VB void ppu_vsubuwm_x(void* d, const void* a, const void* b) {
    const uint32x4_t x = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8((const uint8_t*)a)));
    const uint32x4_t y = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8((const uint8_t*)b)));
    vst1q_u8((uint8_t*)d, vrev32q_u8(vreinterpretq_u8_u32(vsubq_u32(x, y)))); }
#else
#define LO_VB static inline
LO_VB void ppu_vperm_x(void* d_, const void* a_, const void* b_, const void* c_) {
    const uint8_t* a = (const uint8_t*)a_; const uint8_t* b = (const uint8_t*)b_; const uint8_t* c = (const uint8_t*)c_;
    uint8_t tmp[16]; for (int i = 0; i < 16; i++) { uint8_t sel = c[i] & 0x1F; tmp[i] = (sel < 16) ? a[sel] : b[sel - 16]; }
    memcpy(d_, tmp, 16); }
LO_VB void ppu_lvlx_x(void* d_, uint64_t ea) {
    uint32_t sh = (uint32_t)(ea & 0xF); uint8_t* m = vm_base + (uint32_t)(ea & ~0xFULL); uint8_t* d = (uint8_t*)d_;
    for (int i = 0; i < 16; i++) d[i] = (sh + (uint32_t)i < 16) ? m[sh + i] : 0; }
LO_VB void ppu_lvrx_x(void* d_, uint64_t ea) {
    uint32_t sh = (uint32_t)(ea & 0xF); uint8_t* m = vm_base + (uint32_t)(ea & ~0xFULL); uint8_t* d = (uint8_t*)d_;
    for (int i = 0; i < 16; i++) d[i] = ((uint32_t)i >= 16u - sh) ? m[i - (int)(16u - sh)] : 0; }
LO_VB void ppu_lvsl_x(void* d, uint8_t b) { for (int i = 0; i < 16; i++) ((uint8_t*)d)[i] = (uint8_t)(b + i); }
LO_VB void ppu_vadduwm_x(void* d_, const void* a_, const void* b_) {
    const uint8_t* a = (const uint8_t*)a_; const uint8_t* b = (const uint8_t*)b_; uint8_t d[16];
    for (int i = 0; i < 4; i++) { uint32_t x = 0, y = 0; for (int k = 0; k < 4; k++) { x = (x << 8) | a[i*4+k]; y = (y << 8) | b[i*4+k]; }
        uint32_t r = x + y; for (int k = 0; k < 4; k++) d[i*4+k] = (uint8_t)(r >> (8 * (3 - k))); }
    memcpy(d_, d, 16); }
LO_VB void ppu_vsubuwm_x(void* d_, const void* a_, const void* b_) {
    const uint8_t* a = (const uint8_t*)a_; const uint8_t* b = (const uint8_t*)b_; uint8_t d[16];
    for (int i = 0; i < 4; i++) { uint32_t x = 0, y = 0; for (int k = 0; k < 4; k++) { x = (x << 8) | a[i*4+k]; y = (y << 8) | b[i*4+k]; }
        uint32_t r = x - y; for (int k = 0; k < 4; k++) d[i*4+k] = (uint8_t)(r >> (8 * (3 - k))); }
    memcpy(d_, d, 16); }
#endif
#undef LO_VB
#endif"""

_VR = r'&ctx->vr\[(\d+)\]'
_ADDSUB = (r'\{ const uint8_t\* a=\(const uint8_t\*\)' + _VR + r'; const uint8_t\* b=\(const uint8_t\*\)' + _VR + r'; uint8_t d\[16\]; '
           r'for\(int i=0;i<4;i\+\+\)\{ uint32_t x=0,y=0; for\(int k=0;k<4;k\+\+\)\{ x=\(uint32_t\)\(\(x<<8\)\|a\[i\*4\+k\]\); '
           r'y=\(uint32_t\)\(\(y<<8\)\|b\[i\*4\+k\]\); \} uint32_t r=\(uint32_t\)\(x%sy\); for\(int k=0;k<4;k\+\+\) '
           r'd\[i\*4\+k\]=\(uint8_t\)\(r>>\(8\*\(4-1-k\)\)\); \} memcpy\(' + _VR + r', d, 16\); \}')
VBYTE_RES = [
    (re.compile(r'\{ uint8_t\* a = \(uint8_t\*\)' + _VR + r'; uint8_t\* b = \(uint8_t\*\)' + _VR + r'; uint8_t\* c = \(uint8_t\*\)' + _VR
                + r'; uint8_t\* d = \(uint8_t\*\)' + _VR + r'; uint8_t tmp\[16\]; for \(int i = 0; i < 16; i\+\+\) \{ uint8_t sel = c\[i\] & 0x1F; '
                r'tmp\[i\] = \(sel < 16\) \? a\[sel\] : b\[sel - 16\]; \} memcpy\(d, tmp, 16\); \}'),
     r'ppu_vperm_x(&ctx->vr[\4], &ctx->vr[\1], &ctx->vr[\2], &ctx->vr[\3]);', 'vperm'),
    (re.compile(r'\{ uint64_t ea = ([^;{}]+); uint32_t sh = \(uint32_t\)\(ea & 0xF\); uint8_t\* m = vm_base \+ \(uint32_t\)\(ea & ~0xFULL\); '
                r'uint8_t\* d = \(uint8_t\*\)' + _VR + r'; for \(int i = 0; i < 16; i\+\+\) d\[i\] = \(sh \+ \(uint32_t\)i < 16\) \? m\[sh \+ i\] : 0; \}'),
     r'ppu_lvlx_x(&ctx->vr[\2], \1);', 'lvlx'),
    (re.compile(r'\{ uint64_t ea = ([^;{}]+); uint32_t sh = \(uint32_t\)\(ea & 0xF\); uint8_t\* m = vm_base \+ \(uint32_t\)\(ea & ~0xFULL\); '
                r'uint8_t\* d = \(uint8_t\*\)' + _VR + r'; for \(int i = 0; i < 16; i\+\+\) d\[i\] = \(\(uint32_t\)i >= 16u - sh\) \? '
                r'm\[i - \(int\)\(16u - sh\)\] : 0; \}'),
     r'ppu_lvrx_x(&ctx->vr[\2], \1);', 'lvrx'),
    (re.compile(r'\{ uint8_t b = (\(uint8_t\)\([^;{}]*\)); for \(int i = 0; i < 16; i\+\+\) \(\(uint8_t\*\)' + _VR + r'\)\[i\] = b \+ i; \}'),
     r'ppu_lvsl_x(&ctx->vr[\2], \1);', 'lvsl/lvsr'),
    (re.compile(_ADDSUB % r'\+'), r'ppu_vadduwm_x(&ctx->vr[\3], &ctx->vr[\1], &ctx->vr[\2]);', 'vadduwm'),
    (re.compile(_ADDSUB % '-'), r'ppu_vsubuwm_x(&ctx->vr[\3], &ctx->vr[\1], &ctx->vr[\2]);', 'vsubuwm'),
]


def opt_vbyte(lines, edits, counts):
    for i, l in enumerate(lines):
        if '&ctx->vr[' not in l or ('for (' not in l and 'for(' not in l):
            continue
        new = edits.get(i, l)
        if new == '':
            continue
        for rx, rep, name in VBYTE_RES:
            new, k = rx.subn(rep, new)
            counts[name] = counts.get(name, 0) + k
        if new != edits.get(i, l):
            edits[i] = new


# =============================================================================================
# driver
# =============================================================================================
def apply_file(args):
    path, passes, exposed, glob_exp, memsnap, use_fpr_area, model = args
    text = read(path)
    if MARK.strip() in text or ADD_MARK.strip() in text:
        raise Refuse('already applied: %s' % path)
    for sm in SIBLING_MARKS:
        if sm not in text:
            raise Refuse('%s not applied to %s (run the siblings first)' % (sm.split()[0], path))
    lines = text.split('\n')
    edits = {}
    st = {'fn': 0, 'fused': 0, 'cr_drop': 0, 'cs_drop': 0}
    for name, lo, hi in functions(lines):
        st['fn'] += 1
        if 'cs' in passes:
            st['cs_drop'] += opt_cs(lines, lo, hi, memsnap, edits, use_fpr_area)
        if 'cr' in passes:
            f, d = opt_cr(lines, lo, hi, exposed, glob_exp, edits, model)
            st['fused'] += f
            st['cr_drop'] += d
    vb = {}
    if 'vbyte' in passes:
        opt_vbyte(lines, edits, vb)
    st.update(vb)
    add_at = None
    if any(vb.values()):
        k = [i for i, l in enumerate(lines) if l == VMX_ANCHOR]
        if len(k) != 1:
            raise Refuse('vbyte: no unique ppu_vmx.h include in %s' % path)
        add_at = k[0]
    if not edits and add_at is None:
        return path, st
    out = []
    for i, l in enumerate(lines):
        if i in edits:
            new = edits[i]
            if new == '':
                new = re.match(r'^\s*', l).group(0)
            if MARK.strip() in l or '\r' in l:
                raise Refuse('unexpected text on line %d of %s' % (i + 1, path))
            out.append(new + MARK + l)
        else:
            out.append(l)
        if i == add_at:
            out.extend(h + ADD_MARK for h in VBYTE_HELPERS.split('\n'))
    write(path + TMP, '\n'.join(out))
    return path, st


def revert_text(text):
    out = []
    m = MARK
    for l in text.split('\n'):
        if l.endswith(ADD_MARK):
            continue
        k = l.find(m)
        if k >= 0:
            out.append(l[k + len(m):])
        else:
            out.append(l)
    return '\n'.join(out)


def revert_file(path):
    text = read(path)
    if MARK not in text and ADD_MARK not in text:
        return path, False
    write(path, revert_text(text))
    return path, True


def memsnap_file(path):
    lines = read(path).split('\n')
    res = set()
    for name, lo, hi in functions(lines):
        if any(CS_MEMSNAP_RE.match(lines[i]) for i in range(lo, min(hi, lo + 40))):
            res.add(name)
    return res


def main():
    args = sys.argv[1:]
    passes = set(ALL_PASSES)
    j = os.cpu_count() or 4
    use_fpr_area = True
    model = 'strict'
    exp_root = None
    rest = []
    i = 0
    while i < len(args):
        if args[i] == '--passes':
            passes = set(p for p in args[i + 1].split(',') if p)
            i += 2
        elif args[i] == '-j':
            j = int(args[i + 1])
            i += 2
        elif args[i] == '--exposure-from':
            exp_root = args[i + 1]
            i += 2
        elif args[i] == '--cr-model':
            model = args[i + 1]
            i += 2
        elif args[i] == '--cs-strict-slot':
            use_fpr_area = False
            i += 1
        else:
            rest.append(args[i])
            i += 1
    if len(rest) != 2 or rest[0] not in ('apply', 'revert', 'check', 'status', 'exposure'):
        sys.exit(__doc__)
    if passes - set(ALL_PASSES):
        sys.exit('gen_liftopt: unknown pass %s' % ','.join(sorted(passes - set(ALL_PASSES))))
    mode, root = rest
    H, C = tree_files(root)
    if not C:
        sys.exit('gen_liftopt: no lifted sources under %s' % root)
    if mode == 'check':
        h = hashlib.md5()
        for f in H + C:
            with open(f, 'rb') as fh:
                h.update(fh.read())
        print(h.hexdigest())
        return
    if mode == 'status':
        for f in C:
            t = read(f)
            print('%6d changed %4d added  %s' % (t.count(MARK), t.count(ADD_MARK), f))
        return
    if mode == 'revert':
        with Pool(j) as p:
            n = sum(1 for _, c in p.imap_unordered(revert_file, C) if c)
        print('reverted %d sources' % n)
        return
    exposed, glob_exp = {}, 0
    if model not in ('strict', 'ret', 'abi'):
        sys.exit('gen_liftopt: --cr-model strict|ret|abi')
    if ('cr' in passes and model == 'abi') or mode == 'exposure':
        exposed, glob_exp, posts = exposure(tree_files(exp_root)[1] if exp_root else C, j)
        print('cr: %d functions read a volatile CR field their caller left (fields %s); %d post-call reads'
              % (len(exposed), bin(glob_exp), len(posts)))
        if mode == 'exposure':
            for f, m in sorted(exposed.items()):
                print('  exposed %s %s' % (f, bin(m)))
            for f, m, l in posts:
                print('  post-call %s %s %s' % (f, bin(m), l))
            return
        if posts:
            for f, m, l in posts[:20]:
                print('  post-call %s %s %s' % (f, bin(m), l))
            sys.exit('gen_liftopt: cr: a function reads a CR field a callee left; the ABI model does not hold, refusing')
    memsnap = set()
    if 'cs' in passes:
        with Pool(j) as p:
            for r in p.imap_unordered(memsnap_file, C):
                memsnap |= r
        print('cs: %d tail-entry fragments snapshot a saved register from the stack' % len(memsnap))
    tot = {}
    try:
        with Pool(j) as p:
            for path, st in p.imap_unordered(apply_file, [(f, passes, exposed, glob_exp, memsnap, use_fpr_area, model) for f in C]):
                for k, v in st.items():
                    tot[k] = tot.get(k, 0) + v
    except Refuse as e:
        for f in C:
            if os.path.exists(f + TMP):
                os.remove(f + TMP)
        sys.exit('gen_liftopt: refused, nothing changed: %s' % e)
    for f in C:                                  # all files passed: only now replace them
        if os.path.exists(f + TMP):
            os.replace(f + TMP, f)
    print('applied (%s) to %d sources: %s' % (','.join(sorted(passes)), len(C),
                                             ', '.join('%s %d' % kv for kv in sorted(tot.items()))))


if __name__ == '__main__':
    main()
