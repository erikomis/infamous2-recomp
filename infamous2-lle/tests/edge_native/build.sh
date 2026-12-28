#!/bin/sh
# tests/edge_native/build.sh <out dir>: the host tests of spu_native_edge.c (arm64 macOS or Linux, clang).
#   <out>/edge_test   native against the region, the live compare, replay of dumped states (-O2)
#   <out>/edge_asan   the same under ASan + UBSan (edge_asan <bin> hostile <cases> [seed])
# Needs the lift: a copy of spu/jobmod_d0d15ec83992_ea2a0/spu_regions.c (EDGE_REGIONS=<file> for another one) gets
# the NATIVE entries of tools/apply_spu_regions.py; nothing in the tree is written (EDGE_IMAGE=<job image .bin> when the
# tree has no spu/jobmods). Run with the job image:
#   <out>/edge_test ../../spu/jobmods/jobmod_d0d15ec83992_ea2a0.bin cmp dec 100000 1
set -e
T=$(cd "$(dirname "$0")" && pwd); L=$(cd "$T/../.." && pwd); R=$(cd "$L/.." && pwd); K=${PS3RECOMP_DIR:-$R/ps3recomp-fork}
out=$1; mkdir -p "$out"
cp "${EDGE_REGIONS:-$L/spu/jobmod_d0d15ec83992_ea2a0/spu_regions.c}" "$out/spu_regions.c"
python3 -I -c "
import sys; sys.path.insert(0, '$L/tools')
from pathlib import Path
import apply_spu_regions as a
n = a.native(Path('$out/spu_regions.c'), 'jobmod_d0d15ec83992_ea2a0', Path('${EDGE_IMAGE:-$L/spu/jobmods/jobmod_d0d15ec83992_ea2a0.bin}').read_bytes())
sys.exit(0 if n == 3 else 1)"
F="-std=gnu17 -w -fno-strict-aliasing -ffp-contract=off -frounding-math -DSPU_REGIONS_NEON -I$K/runtime/spu -I$K/include -I$K/libs/video"
cc -O2 -DNDEBUG $F -c "$out/spu_regions.c" -o "$out/regions.o"
cc -O2 -DNDEBUG $F -DINF2_EDGE_HOST_TEST -c "$L/spu_native_edge.c" -o "$out/edge.o"
cc -O2 -DNDEBUG $F -c "$T/edge_test.c" -o "$out/test.o"
cc "$out/regions.o" "$out/edge.o" "$out/test.o" -o "$out/edge_test"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g"
cc -O1 $F $SAN -DINF2_EDGE_HOST_TEST -c "$L/spu_native_edge.c" -o "$out/edges.o"
cc -O1 $F $SAN -c "$T/edge_test.c" -o "$out/tests.o"
cc $SAN "$out/regions.o" "$out/edges.o" "$out/tests.o" -o "$out/edge_asan"
echo "built $out/edge_test $out/edge_asan"
