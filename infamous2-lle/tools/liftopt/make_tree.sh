#!/bin/sh
# make_tree.sh <in infamous2-lle-like dir> <out dir> [mode=dirty] [extra ppu_reg_locals.py flags]
# Writes <out>/recompiled and <out>/lle/<module>/ from <in>/recompiled and <in>/lle/*/ (the *_recomp* files,
# plus every other plain file in recompiled/ with --mirror). <in> is never written.
# Run it on the tree as the build leaves it: AFTER gen_tramp.sh, gen_memfast.sh, gen_musttail.sh apply.
set -e
here=$(cd "$(dirname "$0")" && pwd)
in=$1; out=$2; mode=${3:-dirty}; shift 3 2>/dev/null || shift $#
[ -f "$in/recompiled/ppu_recomp.h" ] || { echo "no $in/recompiled/ppu_recomp.h"; exit 2; }
case $(cd "$out" 2>/dev/null && pwd) in "$(cd "$in" && pwd)"*) echo "out must not be inside in"; exit 2;; esac
python3 "$here/ppu_reg_locals.py" --dir "$in/recompiled" --out "$out/recompiled" --mode $mode --mirror --stats "$@"
for d in "$in"/lle/*/; do
  [ -d "$d" ] || continue
  m=$(basename "$d")
  python3 "$here/ppu_reg_locals.py" --dir "$d" --out "$out/lle/$m" --glob "${m}_recomp*" --mode $mode --stats "$@"
done
