#!/usr/bin/env python3
"""PPU registers-as-locals for inFAMOUS 2: a source-to-source pass over ppu_lifter.py output.

Port of infamous1-lle/tools/ppu_reg_locals.py (itself from the Resistance /
inFAMOUS 2 tool). The correctness rules are unchanged; see transform_function.

The lifter emits every guest register access as a load or store of the context
(`ctx->gpr[3]`, `ctx->cr`, ...). The compiler cannot keep those in host
registers: inF2's `ctx` is not restrict, and a guest store (`vm_base + ea`, a
byte store under -fno-strict-aliasing) may alias the context as far as it
knows, so registers are reloaded after each guest store and stored at once.
The pass keeps the registers a function touches in C locals between SYNC lines.

Rules (the whole correctness argument):
  * Invariant: every local always holds the current value of its register;
    the context copy may be stale only for registers in the DIRTY set.
  * SYNC line: any line that names `ctx` other than as a localised register
    or a pass-through field (vr, vscr, fpscr, reserve_*, cia, thread_id,
    tramp_fn), that names a macro which expands to `ctx` (g_trampoline_fn,
    DRAIN_TRAMPOLINE, g_active_ctx), or that returns. Every call out of a
    lifted function passes `ctx` (func_X(ctx), ps3_indirect_call(ctx),
    lv2_syscall(ctx), ps3_hle_call(nid, ctx), ppu_mtfsb(ctx, ...)), so each is
    a SYNC: dirty locals are written back before it, everything is reloaded
    after it. The line itself runs on the context exactly as lifted.
  * Tail calls `{ [[clang::musttail]] return NAME(ctx); }` (gen_musttail.sh),
    or the raw `{ g_trampoline_fn = (void(*)(void*))NAME; return; }`: the dirty
    locals are written back, then the line exactly as it was.
  * Anything not understood (goto on a sync line, an unknown switch arm, code
    that can fall off the end, a register index > 31, a name clash) leaves the
    whole function untouched.

Not localised: vr/vscr/fpscr/reserve_*/vrsave/cia/thread_id/tramp_fn.
Runtime code that reads guest registers through g_active_ctx outside a call
(the watchdog's ppu_report_guest_lrs, crash/diagnostic dumps in vm_read/
vm_write slow paths, spu_raw.c's diagnostic gpr[1]/lr) sees the values of the
last sync point. Functional readers through g_active_ctx (stwcx/stdcx:
reserve_addr; the null sweep: thread_id) only read pass-through fields.

inFAMOUS 2 specifics:
  * no header or preamble change: the generated headers and the generators'
    lines (gen_tramp / gen_memfast / gen_musttail) are copied byte for byte,
    so those scripts' revert/check still find their marked lines. --vm-snap of
    the original is not offered: gen_memfast.sh's const vm_base and friends
    give the compiler the same freedom (one load per function).
  * composition: run it on the tree AFTER gen_tramp, gen_memfast and
    gen_musttail (the build's state). It also accepts the raw lift.

Usage:
    ppu_reg_locals.py IN.cpp [-o OUT.cpp]         one file
    ppu_reg_locals.py --dir IN_DIR --out OUT_DIR  every *_recomp*.c* (never writes into IN_DIR)
    --only func_0013ACE8,...   --skip ...   --stats   --mode dirty|full|none   --mirror   --if-stale
"""
from __future__ import annotations
import re
import sys

REG_RE = re.compile(r'ctx->(?:(gpr|fpr)\[(\d+)\]|(cr|xer|lr|ctr)\b(?!\[))')
PASS_RE = re.compile(r'ctx->(?:vr|vscr|fpscr|reserve_addr|reserve_value|reserve_valid|vrsave|cia|thread_id|tramp_fn)\b')
CTX_RE = re.compile(r'\bctx\b|\bg_trampoline_fn\b|\bDRAIN_TRAMPOLINE\b|\bg_active_ctx\b')
LABEL_RE = re.compile(r'^\s*(loc_[0-9A-Fa-f]+):')
GOTO_RE = re.compile(r'\bgoto\s+(loc_[0-9A-Fa-f]+)\s*;')
# a tail call: the raw trampoline form, or a guaranteed tail call (gen_musttail.sh / inF1 lifter)
_TRAMP = (r'(?:\{ g_trampoline_fn = \(void\(\*\)\(void\*\)\)\w+; return; \}'
          r'|\{ \[\[clang::musttail\]\] return \w+\(ctx\); \}'
          r'|\{ __attribute__\(\(musttail\)\) return \w+\(ctx\); \})')
_CMT = r'(?:\s*/\*.*?\*/)?\s*'
TAIL_RE = re.compile(r'^(\s*)((?:/\*.*?\*/ )?return;|' + _TRAMP + r')' + _CMT + r'$')
CONDRET_RE = re.compile(r'^(\s*)if \((.*)\) (return;|' + _TRAMP + r')(' + _CMT + r')$')
SWITCH_RE = re.compile(r'^(\s*)switch \(\(uint32_t\)ctx->ctr\) \{(.*)\} return;' + _CMT + r'$')
_SW_ARM = re.compile(r'case 0x[0-9A-Fa-f]+u: (?:goto loc_[0-9A-Fa-f]+;|' + _TRAMP + r')'
                     r'|default: ps3_indirect_call\(ctx\); return;')
FUNC_RE = re.compile(r'^void (?:__attribute__\(\(weak\)\) )?(\w+)\(ppu_context\* (?:PPU_CTX_RESTRICT )?ctx\) \{\s*$')
CLASH_RE = re.compile(r'\brl_\w|\bPPU_RL_')
# a write of the register: assignment (not ==), compound assignment, ++/--
_WR_AFTER = re.compile(r'\s*(?:=(?!=)|\+=|-=|\*=|/=|%=|\|=|&=|\^=|<<=|>>=|\+\+|--)')

GPR, FPR, CR, XER, LR, CTR = 0, 32, 64, 65, 66, 67
NREG = 68

def _idx(m) -> int:
    if m.group(1) == 'gpr':
        return GPR + int(m.group(2))
    if m.group(1) == 'fpr':
        return FPR + int(m.group(2))
    return {'cr': CR, 'xer': XER, 'lr': LR, 'ctr': CTR}[m.group(3)]


def _local(i: int) -> str:
    if i < 32:
        return f'rl_g{i}'
    if i < 64:
        return f'rl_f{i - 32}'
    return ('rl_cr', 'rl_xer', 'rl_lr', 'rl_ctr')[i - 64]


def _field(i: int) -> str:
    if i < 32:
        return f'ctx->gpr[{i}]'
    if i < 64:
        return f'ctx->fpr[{i - 32}]'
    return ('ctx->cr', 'ctx->xer', 'ctx->lr', 'ctx->ctr')[i - 64]


def _ctype(i: int) -> str:
    if i < 32:
        return 'uint64_t'
    if i < 64:
        return 'double'
    return ('uint32_t', 'uint32_t', 'uint64_t', 'uint64_t')[i - 64]


def _regs_in(text: str):
    """(index, is_write) for every localisable register occurrence."""
    out = []
    for m in REG_RE.finditer(text):
        if m.group(1) in ('gpr', 'fpr') and int(m.group(2)) > 31:
            raise ValueError('register index out of range')
        s, e = m.start(), m.end()
        wr = bool(_WR_AFTER.match(text, e))
        j = s - 1
        while j >= 0 and text[j] in ' (':      # `&(ctx->x)`, `-- ctx->x`
            j -= 1
        if j >= 0 and text[j] == '&' and not (j >= 1 and text[j - 1] == '&' and text[j + 1] == ' '):
            wr = True                           # address taken (`&&` + space = logical and)
        if j >= 1 and text[j - 1:j + 1] in ('++', '--'):
            wr = True
        out.append((_idx(m), wr))
    return out


def _subst(text: str) -> str:
    return REG_RE.sub(lambda m: _local(_idx(m)), text)


def _has_foreign_ctx(text: str) -> bool:
    """True if `ctx` is used other than as a localised register / pass-through field."""
    t = REG_RE.sub('', text)
    t = PASS_RE.sub('', t)
    return bool(CTX_RE.search(t))


def _strip_comments(text: str) -> str:
    return re.sub(r'/\*.*?\*/', '', text)


# ---------------------------------------------------------------------------
# Opt-in header blocks (each inert unless its macro is on the compile line),
# from the inFAMOUS 1 port, re-anchored on inFAMOUS 2's header as gen_memfast.sh
# leaves it. Every added line carries HB_MARK, so strip_header_blocks() undoes them.
# ---------------------------------------------------------------------------
HB_MARK = '/* PPU_RL_HDR (ppu_reg_locals.py) */'
HB_COLD_OLD = '#  define PPU_ACC_COLD static __attribute__((noinline, cold, unused))\n'
HB_COLD_NEW = """#  if defined(PPU_SLOW_PRESERVE) && defined(__clang__) && defined(__aarch64__) @M
/* -DPPU_SLOW_PRESERVE=1|2: the out-of-line guest accessors keep the caller's */ @M
/* registers (1: preserve_most, 2: preserve_all): values live across a guest */ @M
/* access need not sit in callee-saved registers for a path almost never taken. */ @M
#    if PPU_SLOW_PRESERVE == 2 @M
#      define PPU_ACC_COLD static __attribute__((noinline, cold, unused, preserve_all)) @M
#    else @M
#      define PPU_ACC_COLD static __attribute__((noinline, cold, unused, preserve_most)) @M
#    endif @M
#  else @M
#  define PPU_ACC_COLD static __attribute__((noinline, cold, unused))
#  endif @M
"""
HB_COH_ANCHOR = 'PPU_ACC_COLD void ppu_st8_slow (uint64_t a, uint8_t  v) { vm_write8(a, v); }\n'
HB_COH_NEW = """#if defined(PPU_SLOW_PRESERVE) && defined(__clang__) && defined(__aarch64__) @M
PPU_ACC_COLD void ppu_coh_locked_cold(uint32_t ea, const void* src, uint32_t n) { vm_store_coh_locked(ea, src, n); } @M
PPU_ACC_COLD void ppu_coh_after_cold(uint32_t ea, uint32_t n) { vm_store_coh_after(ea, n); } @M
#define vm_store_coh_locked(ea, src, n) ppu_coh_locked_cold((ea), (src), (n)) @M
#define vm_store_coh_after(ea, n) ppu_coh_after_cold((ea), (n)) @M
#endif @M
"""
HB_VIS_ANCHOR = 'extern uint8_t* PPU_MEMC vm_base; /* PPU_MEMFAST (gen_memfast.sh) */\n'
HB_VIS_NEW = """#ifdef PPU_DSO_LOCAL @M
/* -DPPU_DSO_LOCAL: the runtime globals the inline accessors read are linked */ @M
/* into the same shared object (libmain.so links ps3recomp_runtime statically), */ @M
/* so they are addressed directly instead of through the GOT. */ @M
#ifndef PPU_MEMC @M
#define PPU_MEMC @M
#endif @M
#pragma GCC visibility push(hidden) @M
extern uint8_t* PPU_MEMC vm_base; @M
extern PPU_MEMC int vm_inline_ok; @M
extern PPU_MEMC uint32_t ppu_vm_size; @M
extern PPU_MEMC uint32_t ppu_hle_inject_base; @M
extern uint32_t      g_barrier_sync_watch; @M
extern uint32_t      g_null_sweep_hi; @M
extern int           s_coh_armed; @M
extern unsigned char s_coh_bitmap[]; @M
#pragma GCC visibility pop @M
#endif @M
"""


def patch_header_inf2(text: str) -> str:
    """Add the opt-in blocks where their anchors are (each at most once)."""
    if HB_MARK in text:
        return text
    def m(b):
        return b.replace('@M', HB_MARK).replace('cold, unused))\n#  endif', 'cold, unused)) ' + HB_MARK + '\n#  endif')
    if text.count(HB_COLD_OLD) == 1 and text.count(HB_COH_ANCHOR) == 1:
        text = text.replace(HB_COLD_OLD, m(HB_COLD_NEW), 1)
        text = text.replace(HB_COH_ANCHOR, m(HB_COH_NEW) + HB_COH_ANCHOR, 1)
    if text.count(HB_VIS_ANCHOR) == 1:
        text = text.replace(HB_VIS_ANCHOR, m(HB_VIS_NEW) + HB_VIS_ANCHOR, 1)
    return text


def strip_header_blocks(text: str) -> str:
    """Exact inverse of patch_header_inf2."""
    out = []
    for l in text.split('\n'):
        if l.endswith(' ' + HB_MARK):
            if l == '#  define PPU_ACC_COLD static __attribute__((noinline, cold, unused)) ' + HB_MARK:
                out.append(HB_COLD_OLD.rstrip('\n'))
            continue
        out.append(l)
    return '\n'.join(out)


# --vm-snap of the original tool is not used for inFAMOUS 2 (see the docstring)
VM_RE = re.compile(r'\bvm_(read|write)(8|16|32|64)\(')
VMRAW_RE = re.compile(r'\bvm_raw_(ld|st)16\(')


def _vm(text: str) -> str:
    raise AssertionError('vm_snap is not supported in the inFAMOUS 2 port')


NORMAL, SYNC, TAIL, CONDRET, SWITCH, LABEL = range(6)


class Skip(Exception):
    pass


GOTO_LINE_RE = re.compile(r'^\s*(?:if \((.*)\) )?goto (loc_[0-9A-Fa-f]+);' + _CMT + r'$')
UNCOND_GOTO_RE = re.compile(r'^\s*goto loc_[0-9A-Fa-f]+;')


def _kill_reg(code: str):
    """The register a line assigns as its first, unconditional statement
    (`ctx->gpr[3] = ...;`), or None."""
    m = REG_RE.match(code.lstrip())
    if m and re.match(r' = (?!=)', code.lstrip()[m.end():m.end() + 3]):
        return _idx(m)
    return None

def transform_function(name: str, body: list[str], stats: dict | None = None, vm_snap: bool = False,
                       dirty_only: bool = False, suffix: list[str] | None = None):
    """body: the lines between `void f(ppu_context* ctx) {` and the closing `}`.
    Returns (pre_lines, new_body, post_lines) or None to leave the function alone.

    Per register and program point the pass tracks two facts:
      V  the local holds the register's value on every path to here
      D  the local may be newer than the context (D is a subset of V)
    A read of a register that is not V is preceded by a load from the context;
    a sync point writes back D and leaves nothing V. Where paths meet (a label)
    a register is V if it is D on any incoming edge, or V on any incoming edge
    and possibly read later; the edges on which it is not V get the load.

    dirty_only (inFAMOUS 1, whose lifter already declares `ctx` restrict): a
    local is kept only while it is newer than the context (V == D between
    lines). A register the function has not written since the last sync is
    read from the context each time, as the lifter's own code does, so the
    pass never asks the compiler to hold more values than the original did --
    only the written ones, which no longer have to be stored at once and read
    back after the next guest access. Where paths meet, a register dirty on
    some edge stays in its local if it may still be read before the next sync
    (the other edges load it); otherwise the dirty edges write it back."""
    n = len(body)
    kind = [NORMAL] * n
    use = [0] * n       # locals the line reads (must be V before it)
    wr = [0] * n        # locals the line may write
    kill = [0] * n      # locals the line assigns outright before reading them
    targets: list[list[str]] = [[] for _ in range(n)]
    term = [False] * n  # control never falls through to the next line
    used = 0
    labels: dict[str, int] = {}

    def skipped(why: str):
        if stats is not None:
            stats['skipped'] = stats.get('skipped', 0) + 1
            stats.setdefault('skip_reasons', {}).setdefault(why, []).append(name)
        return None

    def scan(i: int, text: str, allow_kill: bool):
        nonlocal used
        k = _kill_reg(text) if allow_kill else None
        first = True
        for r, w in _regs_in(text):
            used |= 1 << r
            if w:
                wr[i] |= 1 << r
            if first and r == k:
                first = False
                continue        # the assignment target itself
            first = False
            use[i] |= 1 << r
        if k is not None and not (use[i] >> k & 1):
            kill[i] |= 1 << k

    try:
        for i, raw in enumerate(body):
            code = _strip_comments(raw)
            lm = LABEL_RE.match(code)
            if lm:
                if lm.group(1) in labels:
                    raise Skip('duplicate label')
                labels[lm.group(1)] = i
                if code[lm.end():].strip() not in ('', ';'):
                    raise Skip('code on a label line')
                kind[i] = LABEL
                continue
            if CLASH_RE.search(code):
                raise Skip('name clash')
            has_ret = re.search(r'\breturn\b', code) is not None
            has_goto = 'goto' in code
            if TAIL_RE.match(raw):
                kind[i] = TAIL
                term[i] = True
                continue
            cm = CONDRET_RE.match(raw)
            if cm and not _has_foreign_ctx(cm.group(2)) and 'goto' not in cm.group(2) \
                    and 'return' not in cm.group(2) \
                    and cm.group(2).count('(') == cm.group(2).count(')'):
                kind[i] = CONDRET
                scan(i, cm.group(2), False)
                continue
            sm = SWITCH_RE.match(raw)
            if sm:
                if _SW_ARM.sub('', sm.group(2)).strip():
                    raise Skip('unknown switch arm')
                kind[i] = SWITCH
                term[i] = True
                targets[i] = [g.group(1) for g in GOTO_RE.finditer(code)]
                continue
            if _has_foreign_ctx(code) or has_ret:
                if has_goto:
                    raise Skip('goto on a sync line')
                kind[i] = SYNC
                continue
            if has_goto:
                gm = GOTO_LINE_RE.match(raw)
                if not gm or (gm.group(1) is not None and 'goto' in gm.group(1)):
                    raise Skip('unknown goto line')
                targets[i] = [gm.group(2)]
                term[i] = gm.group(1) is None
                scan(i, gm.group(1) or '', False)
                continue
            scan(i, code, True)
        for i in range(n):
            for t in targets[i]:
                if t not in labels:
                    raise Skip('goto to unknown label')
    except (Skip, ValueError) as e:
        return skipped(str(e))
    last = n - 1
    while last >= 0 and not _strip_comments(body[last]).strip(' ;'):
        last -= 1
    if last >= 0 and not term[last] and not (kind[last] == SYNC and re.search(r'\breturn\b', _strip_comments(body[last]))):
        return skipped('control can fall off the end')
    has_vm_src = vm_snap and any(VM_RE.search(l) or VMRAW_RE.search(l) for l in body)
    if not used and not has_vm_src:
        if stats is not None:
            stats['noreg'] = stats.get('noreg', 0) + 1
        return None

    # edges into each label: (source line, is_fallthrough)
    preds: list[list[int]] = [[] for _ in range(n)]
    for i in range(n):
        for t in targets[i]:
            preds[labels[t]].append(i)

    # ---- liveness (backward, may): locals possibly read before the next sync.
    # Only steers where loads are placed; it cannot make the output wrong.
    live_in = [0] * n
    changed = True
    while changed:
        changed = False
        for i in range(n - 1, -1, -1):
            k = kind[i]
            if k in (SYNC, TAIL):
                v = 0
            else:
                out_ = 0
                if not term[i] and i + 1 < n:
                    out_ |= live_in[i + 1]
                for t in targets[i]:
                    out_ |= live_in[labels[t]]
                v = out_ if k in (SWITCH, LABEL) else ((out_ & ~kill[i]) | use[i])
            if v != live_in[i]:
                live_in[i] = v
                changed = True

    # ---- need (backward, may): registers whose value may still be observed -- read,
    # or written back at a sync/return -- before the function assigns them outright.
    # A register dirty on an edge into a label where it is not needed is simply
    # dropped there (dirty_only): no path from the label can see the stale context copy.
    ALL = (1 << NREG) - 1
    need_in = [0] * n
    changed = dirty_only
    while changed:
        changed = False
        for i in range(n - 1, -1, -1):
            k = kind[i]
            if k in (SYNC, TAIL, SWITCH, CONDRET):
                v = ALL
            else:
                out_ = 0
                if not term[i] and i + 1 < n:
                    out_ |= need_in[i + 1]
                for t in targets[i]:
                    out_ |= need_in[labels[t]]
                v = out_ if k == LABEL else ((out_ & ~kill[i]) | use[i])
            if v != need_in[i]:
                need_in[i] = v
                changed = True

    # ---- V / D (forward). in_v/in_d: before the line; out_*: after it.
    in_v = [0] * n
    in_d = [0] * n
    out_v = [0] * n
    out_d = [0] * n
    seen = [False] * n          # line reached by the analysis so far

    def transfer(i: int):
        k = kind[i]
        v, d = in_v[i], in_d[i]
        if k in (NORMAL, CONDRET):
            d |= wr[i] | kill[i]
            v = d if dirty_only else (v | use[i] | wr[i] | kill[i])
        elif k == SYNC:
            v, d = 0, 0
        elif k == SWITCH:
            d = 0                # written back before the switch; locals stay valid
        return v, d

    changed = True
    rounds = 0
    while changed:
        changed = False
        rounds += 1
        for i in range(n):
            if kind[i] == LABEL:
                ev = ed = 0
                any_edge = False
                srcs = list(preds[i])
                if i > 0 and not term[i - 1]:
                    srcs.append(i - 1)
                for sidx in srcs:
                    if not seen[sidx]:
                        continue
                    any_edge = True
                    ev |= out_v[sidx]
                    ed |= out_d[sidx]
                if i == 0:
                    any_edge = True      # the function entry
                if not any_edge:
                    continue
                if dirty_only:
                    v = d = ed & live_in[i]
                else:
                    v = ed | (ev & live_in[i])
                    d = ed
            elif i == 0:
                v = d = 0
            else:
                if term[i - 1] or not seen[i - 1]:
                    if term[i - 1]:
                        v = d = 0          # unreachable (no label): analyse from scratch
                    else:
                        continue
                else:
                    v, d = out_v[i - 1], out_d[i - 1]
            if not seen[i] or v != in_v[i] or d != in_d[i]:
                seen[i] = True
                in_v[i] |= v
                in_d[i] |= d
                ov, od = transfer(i)
                if ov != out_v[i] or od != out_d[i] or True:
                    out_v[i], out_d[i] = ov, od
                changed = True

    regs = [r for r in range(NREG) if used >> r & 1]

    def flush(mask: int) -> str:
        return ''.join(f'{_field(r)} = {_local(r)}; ' for r in regs if mask >> r & 1)

    def load(mask: int) -> str:
        return ''.join(f'{_local(r)} = {_field(r)}; ' for r in regs if mask >> r & 1)

    def edge_fix(src: int, lab: int) -> str:
        # what the edge must do so that the label's state holds: write back what is
        # dirty here but not kept there (dirty_only), load what is kept there but not held here
        return flush(out_d[src] & ~in_d[lab] & need_in[lab]) + load(in_v[lab] & ~out_v[src])

    out = []
    nsync = 0
    has_vm = False

    def vm(t: str) -> str:
        nonlocal has_vm
        if not vm_snap:
            return t
        t2 = _vm(t)
        has_vm = has_vm or t2 != t
        return t2

    mm_refresh = ' if (__builtin_expect(!rl_mm.lim, 0)) rl_mm = ppu_mm_take();' if has_vm_src else ''
    for i, raw in enumerate(body):
        if suffix is not None and i > 0 and suffix[i - 1]:
            out[-1] += suffix[i - 1]    # the line comment of the previous source line, back on its last output line
        k = kind[i]
        ind = raw[:len(raw) - len(raw.lstrip())]
        if not seen[i] and k != LABEL:
            # never reached by the analysis (dead code after a return): treat as entry state
            in_v[i] = in_d[i] = 0
        if k == LABEL:
            if i == 0:
                fx = load(in_v[0])       # the function entry is an edge too: nothing valid on it
            elif not term[i - 1] and seen[i - 1]:
                fx = edge_fix(i - 1, i)
            else:
                fx = ''
            if fx:
                out.append('        ' + fx.rstrip())
            out.append(raw)
        elif k == NORMAL:
            pre = load(use[i] & ~in_v[i])
            if targets[i]:
                gm = GOTO_LINE_RE.match(raw)
                fx = edge_fix(i, labels[gm.group(2)])
                go = f'{{ {fx}goto {gm.group(2)}; }}' if fx else f'goto {gm.group(2)};'
                if gm.group(1) is None:
                    out.append(f'{ind}{pre}{go}')
                else:
                    out.append(f'{ind}{pre}if ({vm(_subst(gm.group(1)))}) {go}')
            else:
                out.append(f'{ind}{pre}{vm(_subst(raw.strip()))}')
        elif k == TAIL:
            out.append(f'{ind}{flush(in_d[i])}{raw.strip()}')
        elif k == CONDRET:
            m = CONDRET_RE.match(raw)
            pre = load(use[i] & ~in_v[i])
            f = flush(in_d[i] | wr[i])
            out.append(f'{ind}{pre}if ({vm(_subst(m.group(2)))}) {{ {f}{m.group(3)} }}{m.group(4)}')
        elif k == SWITCH:
            def fix_goto(g, _i=i):
                fx = edge_fix(_i, labels[g.group(1)])
                return f'{{ {fx}goto {g.group(1)}; }}' if fx else g.group(0)
            out.append(f'{ind}{flush(in_d[i])}{GOTO_RE.sub(fix_goto, raw.strip())}')
        else:  # SYNC
            nsync += 1
            out.append(f'{ind}{flush(in_d[i])}{raw.strip()}{mm_refresh}')
    if suffix is not None and body and suffix[-1]:
        out[-1] += suffix[-1]
    decl = '    ' + ' '.join(f'{_ctype(r)} {_local(r)};' for r in regs)
    if has_vm_src:
        decl += ' ppu_mm rl_mm = ppu_mm_take();'
    if stats is not None:
        stats['done'] = stats.get('done', 0) + 1
        stats.setdefault('done_names', []).append(name)
        stats['sync'] = stats.get('sync', 0) + nsync
    return [], [decl] + out, []


# gen_liftopt.py (inf2_work/liftopt) ends every line it changed with ` // PPU_LIFTOPT (gen_liftopt.py) was: <original>`
# and every line it added with ` // PPU_LIFTOPT+ (gen_liftopt.py)`. The pass analyses and rewrites the code before the
# comment and puts the comment back unchanged (so the original text after `was:` is never rewritten). Any other `//`
# in a function leaves that function alone. Revert order: this pass first, then gen_liftopt.py, then the others.
LIFTOPT_CMT_RE = re.compile(r'\s*// PPU_LIFTOPT\+? \(gen_liftopt\.py\).*$')


def split_line_comments(body: list[str]):
    code, suffix = [], []
    for l in body:
        m = LIFTOPT_CMT_RE.search(l)
        c = l[:m.start()] if m else l
        if '//' in c:
            return None, None
        code.append(c)
        suffix.append(l[m.start():] if m else '')
    return code, suffix


def transform_text(lines: list[str], only=None, skip=None, stats=None, vm_snap=False, dirty_only=False) -> list[str]:
    """Rewrite every lifted function in a generated source file (list of lines, no newlines)."""
    out = []
    i, n = 0, len(lines)
    while i < n:
        m = FUNC_RE.match(lines[i])
        if not m:
            out.append(lines[i])
            i += 1
            continue
        j = i + 1
        while j < n and lines[j] != '}':
            j += 1
        if j >= n:
            out.extend(lines[i:])
            break
        name = m.group(1)
        res = None
        if (only is None or name in only) and not (skip and name in skip):
            body, suffix = split_line_comments(lines[i + 1:j])
            if body is None:
                if stats is not None:
                    stats['skipped'] = stats.get('skipped', 0) + 1
                    stats.setdefault('skip_reasons', {}).setdefault('unknown // comment', []).append(name)
            else:
                res = transform_function(name, body, stats, vm_snap, dirty_only, suffix)
        if res is None:
            out.extend(lines[i:j + 1])
        else:
            pre, body, post = res
            out.extend(pre)
            out.append(lines[i])
            out.extend(body)
            out.append('}')
            out.extend(post)
        i = j + 1
    return out

def main() -> None:
    import argparse
    import glob
    import os
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('input', nargs='?')
    ap.add_argument('-o', '--output')
    ap.add_argument('--dir')
    ap.add_argument('--out')
    ap.add_argument('--glob', default='*_recomp*.*')
    ap.add_argument('--only')
    ap.add_argument('--skip')
    ap.add_argument('--stats', action='store_true')
    ap.add_argument('--mirror', action='store_true',
                    help='with --dir: also copy the files the glob does not match, so OUT_DIR can stand in for IN_DIR')
    ap.add_argument('--if-stale', action='store_true',
                    help='with --dir: do nothing when OUT_DIR was made from these inputs by this tool and mode')
    ap.add_argument('--mode', choices=('dirty', 'full', 'none'), default='full',
                    help='full (default for inF2): every register the function touches lives in a local; '
                         'dirty: locals hold only registers written since the last sync (the inF1 form); '
                         'none: sources copied unchanged')
    ap.add_argument('--no-header-blocks', action='store_true',
                    help='copy the headers byte for byte (default: add the inert PPU_SLOW_PRESERVE / PPU_DSO_LOCAL blocks)')
    ap.add_argument('--names-out', help='write the names of the rewritten functions here (for the fuzz harness)')
    a = ap.parse_args()

    def names(v):
        if not v:
            return None
        if os.path.exists(v):
            return set(open(v).read().split())
        return set(v.split(','))
    only, skip = names(a.only), names(a.skip)
    jobs = []
    stamp = stamp_path = None
    if a.dir:
        if not a.out or os.path.realpath(a.out) == os.path.realpath(a.dir):
            ap.error('--dir needs a different --out (the lifter output is never rewritten in place)')
        os.makedirs(a.out, exist_ok=True)
        matched = sorted(glob.glob(os.path.join(a.dir, a.glob)))
        others = sorted(f for f in glob.glob(os.path.join(a.dir, '*'))
                        if os.path.isfile(f) and f not in matched) if a.mirror else []
        import hashlib
        h = hashlib.sha256()
        with open(os.path.abspath(__file__), 'rb') as fh:
            h.update(fh.read())
        h.update(repr((a.mode, a.no_header_blocks, a.glob, a.mirror, sorted(only or ()), sorted(skip or ()))).encode())
        for f in matched + others:
            st = os.stat(f)
            h.update(repr((os.path.basename(f), st.st_size, st.st_mtime_ns)).encode())
        stamp = h.hexdigest()
        stamp_path = os.path.join(a.out, '.reglocals.stamp')
        if a.if_stale and os.path.exists(stamp_path) and open(stamp_path).read().strip() == stamp \
                and all(os.path.exists(os.path.join(a.out, os.path.basename(f))) for f in matched + others):
            sys.stderr.write(f'[reg-locals] {a.out} is up to date\n')
            return
        if os.path.exists(stamp_path):
            os.remove(stamp_path)       # a half-written tree must not look finished
        import shutil
        for f in others:
            shutil.copyfile(f, os.path.join(a.out, os.path.basename(f)))
        for f in matched:
            jobs.append((f, os.path.join(a.out, os.path.basename(f))))
    else:
        jobs.append((a.input, a.output))
    stats: dict = {}
    for src, dst in jobs:
        with open(src, encoding='utf-8', errors='surrogateescape') as fh:
            text = fh.read()
        if src.endswith('.h'):
            if not a.no_header_blocks:
                text = patch_header_inf2(text)
        elif a.mode != 'none':
            text = '\n'.join(transform_text(text.split('\n'), only, skip, stats, False, a.mode == 'dirty'))
        if dst:
            with open(dst, 'w', encoding='utf-8', errors='surrogateescape') as fh:
                fh.write(text)
        else:
            sys.stdout.write(text)
    if stamp_path:
        with open(stamp_path, 'w') as fh:
            fh.write(stamp + '\n')
    if a.names_out:
        with open(a.names_out, 'w') as fh:
            fh.write('\n'.join(stats.get('done_names', [])) + '\n')
    if a.stats:
        sys.stderr.write(f"[reg-locals] functions rewritten {stats.get('done', 0)}, "
                         f"left alone {stats.get('skipped', 0)}, no register use {stats.get('noreg', 0)}, "
                         f"sync points {stats.get('sync', 0)}\n")
        for why, fl in sorted(stats.get('skip_reasons', {}).items()):
            sys.stderr.write(f"[reg-locals]   {why}: {len(fl)} ({', '.join(fl[:6])}{'...' if len(fl) > 6 else ''})\n")


if __name__ == '__main__':
    main()
