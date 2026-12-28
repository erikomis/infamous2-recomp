#!/bin/zsh
# gen_reglocals.sh apply|revert|check <infamous2-lle dir> [mode=dirty]     (RL_SCOPE=recompiled: leave lle/ alone)
# Registers-as-locals (ppu_reg_locals.py) over the GENERATED lifted sources, in place, in the style of
# gen_tramp.sh / gen_memfast.sh / gen_musttail.sh. Order: those three (and gen_liftopt.py, if used) apply first,
# this one last (it keeps gen_liftopt's `// PPU_LIFTOPT` line comments verbatim);
# revert this one FIRST (it refuses if any file it wrote has changed since, e.g. a generator was reverted
# underneath it). The source rewrite commutes with the three generators (checked on TU 006 and libsre:
# reg_locals(raw)+gens == gens+reg_locals, and the generators' revert works on its output), but the
# headers' inert PPU_DSO_LOCAL block anchors on gen_memfast's vm_base line.
#  apply : rewrites recompiled/ppu_recomp_*.cpp, lle/*/*_recomp_*.cpp and adds the inert header blocks
#          (PPU_SLOW_PRESERVE / PPU_DSO_LOCAL) to the headers; every original is kept byte for byte in
#          <dir>/.reglocals_orig/ (CMake's globs do not descend into it) with an md5 list of what it wrote.
#  revert: puts the originals back (exact), after checking the files are still what apply wrote.
#  check : md5 over all touched files.
set -e
mode=$1; R=${2:?usage: gen_reglocals.sh apply|revert|check <infamous2-lle dir> [dirty|full] [extra flags...]}; M=${3:-dirty}
shift 3 2>/dev/null || true
here=${0:A:h}
cd $R
H=( recompiled/ppu_recomp.h lle/*/*_recomp.h )
C=( recompiled/ppu_recomp_*.cpp lle/*/*_recomp_*.cpp )
B=.reglocals_orig
if [ "$RL_SCOPE" = recompiled ]; then H=( recompiled/ppu_recomp.h ); C=( recompiled/ppu_recomp_*.cpp ); fi
[ $mode = revert ] && [ -f $B/applied.md5 ] && { H=( $(awk '{print $2}' $B/applied.md5 | grep '\.h$') ); C=( $(awk '{print $2}' $B/applied.md5 | grep '\.cpp$') ); }
case $mode in
check) cat $H $C | md5 -q ;;
apply)
  [ -e $B ] && { echo "already applied ($R/$B exists)"; exit 1; }
  grep -q 'PPU_MUSTTAIL (gen_musttail.sh)' ${C[1]} || echo "note: gen_musttail.sh not applied (fine, but the usual order is tramp, memfast, musttail, then this)"
  grep -q 'PPU_MEMFAST (gen_memfast.sh)' recompiled/ppu_recomp.h || echo "note: gen_memfast.sh not applied: the PPU_DSO_LOCAL header block is left out"
  T=$(mktemp -d ${TMPDIR:-/tmp}/reglocals.XXXXXX)
  mkdir -p $T/in/recompiled; for f in $H $C; do mkdir -p $T/in/${f:h}; ln -s $R/$f $T/in/$f; done
  $here/make_tree.sh $T/in $T/out $M "$@" 2>&1 | grep -E 'rewritten|left alone' | head -4
  mkdir $B
  for f in $H $C; do
    [ -f $T/out/$f ] || { echo "missing output $f -- nothing changed"; rm -rf $B $T; exit 1; }
  done
  for f in $H $C; do mkdir -p $B/${f:h}; cp -p $f $B/$f; done
  for f in $H $C; do cat $T/out/$f > $f; done
  md5 -r $H $C > $B/applied.md5
  rm -rf $T
  echo "applied ($M) to ${#H} headers, ${#C} sources; originals in $R/$B" ;;
revert)
  [ -d $B ] || { echo "not applied (no $R/$B)"; exit 1; }
  md5 -r $H $C | cmp -s - $B/applied.md5 || { echo "REFUSED: files changed since apply (revert those changes first):"; md5 -r $H $C | diff - $B/applied.md5 | head; exit 1; }
  for f in $H $C; do cat $B/$f > $f; touch -r $B/$f $f; done
  rm -rf $B
  echo "reverted" ;;
esac
