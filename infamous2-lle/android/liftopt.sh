#!/bin/zsh
# The Android build's passes over the GENERATED lifted sources (recompiled/,
# lle/, spu/, lle_spu/: untracked, so not a patch), applied in place before
# the compile and taken out again after it. android/build.sh runs this; the
# Mac build compiles the sources as the lifters wrote them.
#
#   android/liftopt.sh apply|revert|status|check [infamous2-lle dir]
#
# apply, in this order (each tool's header says what it does and why it is
# exact; tools/liftopt/):
#   gen_tramp.sh      the pending trampoline in ppu_context.tramp_fn, not a
#                     thread-local (needs -DPPU_TRAMP_CTX in the whole build)
#   gen_memfast.sh    vm_base and the memory gates read once per function
#   gen_musttail.sh   guest tail calls as direct [[clang::musttail]] calls
#   gen_liftopt.py    cr (strict), cs, vbyte: compares tested in the branch,
#                     dead callee-saved spills, NEON for the vector byte loops
#   gen_liftopt2.py   mg: the guest-memory guard as one table byte
#   gen_reglocals.sh  mode none: only the headers' PPU_DSO_LOCAL block (hidden
#                     visibility for the accessor globals; -DPPU_DSO_LOCAL)
#   gen_spuopt.py     rc, ls, fc on the lifted SPU sources: registers and the
#                     local-store pointer in locals, no float re-canonicalise
#   gen_spinwait.py   job_spin_wait.c's calls in the main thread's two busy-waits
#                     on SPU jobs (they can nap: INFAMOUS2_JOB_NAP_US); last,
#                     since it reads the other passes' output
# revert is the exact inverse, in the opposite order; every tool checks its
# own work, and `check` (an md5 over everything touched) is the same before
# apply and after revert. .liftopt_applied in the port directory marks a tree
# this script transformed; the Mac configure refuses to run while it is there.
#
# mtimes (tools/liftopt/mtime_keep.py): apply and revert rewrite every file,
# which used to make ninja recompile all ~120 lifted TUs on every build. A
# transformed file whose text equals the last apply's gets that apply's mtime
# back, and revert gives the plain files the mtimes they had before apply, so
# only what really changed is recompiled. LIFTOPT_KEEP_MTIME=0 turns it off.
#
#   PS3RECOMP_DIR   the toolkit (gen_spuopt.py reads its spu_helpers.h)
#   PY              python3 (3.10+)
export PATH=/opt/homebrew/bin:$PATH
here=${0:A:h}
mode=$1
R=${2:-${here:h}}; R=${R:A}
T=$R/tools/liftopt
TK=${PS3RECOMP_DIR:-${R:h}/ps3recomp-fork}
PY=${PY:-$(command -v python3.12 || command -v python3)}
MARK=$R/.liftopt_applied

[ -f "$R/recompiled/ppu_recomp.h" ] || { print -u2 "liftopt: no lift at $R/recompiled"; exit 2; }

# the passes in apply order; reverted last to first
steps=(tramp memfast musttail liftopt liftopt2 reglocals spuopt spinwait)
run() {   # $1 pass, $2 apply|revert
  case $1 in
    tramp)     "$T/gen_tramp.sh" $2 "$R" ;;
    memfast)   "$T/gen_memfast.sh" $2 "$R" ;;
    musttail)  "$T/gen_musttail.sh" $2 "$R" ;;
    liftopt)   "$PY" -I "$T/gen_liftopt.py" $2 "$R" ;;
    liftopt2)  "$PY" -I "$T/gen_liftopt2.py" $2 "$R" ;;
    reglocals) "$T/gen_reglocals.sh" $2 "$R" full --skip func_0032E030,func_0029A8EC ;;
    spuopt)    if [ $2 = apply ]; then "$PY" -I "$T/gen_spuopt.py" apply "$R" --helpers "$TK/runtime/spu/spu_helpers.h"
               else "$PY" -I "$T/gen_spuopt.py" revert "$R"; fi ;;
    spinwait)  "$PY" -I "$T/gen_spinwait.py" $2 "$R" ;;
  esac
}

sum() { { "$T/gen_tramp.sh" check "$R"; "$PY" -I "$T/gen_spuopt.py" check "$R" | tail -1; } | md5 -q; }
transformed() { grep -q 'PPU_TRAMP_CTX (gen_tramp.sh)' "$R/recompiled/ppu_recomp.h"; }

undo() {   # $1: how many passes to take out, last first
  local i rc=0
  for ((i = $1; i >= 1; i--)); do
    run $steps[i] revert || { print -u2 "liftopt: REVERT FAILED at $steps[i]"; rc=1; }
  done
  return $rc
}

case $mode in
status)
  if [ -f $MARK ]; then echo "applied (by this script)"; elif transformed; then echo "applied (by something else)"; else echo "plain"; fi ;;
check) sum ;;
apply)
  transformed && { print -u2 "liftopt: $R is already transformed"; exit 1; }
  before=$(sum)
  keep=${LIFTOPT_KEEP_MTIME:-1}
  [ "$keep" = 1 ] && { "$PY" -I "$T/mtime_keep.py" save-plain "$R" || keep=0; }
  for ((i = 1; i <= ${#steps}; i++)); do
    if ! run $steps[i] apply; then
      print -u2 "liftopt: $steps[i] failed: taking the earlier passes out again"
      undo $((i - 1)); exit 1
    fi
  done
  echo $before > $MARK
  [ "$keep" = 1 ] && { "$PY" -I "$T/mtime_keep.py" keep-applied "$R" || print -u2 "liftopt: mtime_keep failed (mtimes are new: a full recompile)"; }
  echo "liftopt: applied" ;;
revert)
  transformed || [ -f $MARK ] || { echo "liftopt: nothing to revert"; exit 0; }
  undo ${#steps} || exit 1
  if [ -f $MARK ]; then
    [ "$(cat $MARK)" = "$(sum)" ] || { print -u2 "liftopt: the sources are NOT what they were before apply (md5 differs): lift again"; exit 1; }
    rm -f $MARK
    [ "${LIFTOPT_KEEP_MTIME:-1}" = 1 ] && { "$PY" -I "$T/mtime_keep.py" restore-plain "$R" || print -u2 "liftopt: mtime_keep restore failed (plain mtimes are new)"; }
  fi
  echo "liftopt: reverted" ;;
*) print -u2 "usage: liftopt.sh apply|revert|status|check [infamous2-lle dir]"; exit 2 ;;
esac
