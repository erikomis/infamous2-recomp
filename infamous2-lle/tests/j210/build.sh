#!/bin/sh
# tests/j210/build.sh <out dir>: the host tests of spu_native_j210.c (arm64 macOS or Linux, clang)
#   <out>/j210_replay [bench <reps> | check] <captures...>   replay of captured culling-tree jobs (exactness, speed,
#                                                            the live check's compare)
#   <out>/j210_fuzz <iterations> <seed> <captures...>        hostile input under ASan + UBSan
# Captures: the entry state, the live run's end state and its channel log of one job each (the format is in
# j210_replay.c; written on the tablet by a diagnostic build, not part of the tree).
set -e
T=$(cd "$(dirname "$0")" && pwd); L=$(cd "$T/../.." && pwd); R=$(cd "$L/.." && pwd); K=$R/ps3recomp-fork
out=$1; mkdir -p "$out"
F="-std=gnu17 -Wall -Wno-unused-parameter -Wno-unused-function -fno-strict-aliasing -ffp-contract=off -frounding-math
   -DSPU_REGIONS_NEON -DSPU_HELPERS_V2 -DSPR_WRCH_CALL -I$K/libs/video -I$K/runtime/spu -I$K/include -I$T"
cc -O2 -DNDEBUG $F -DINF2_J210_HOST_TEST -c "$L/spu_native_j210.c" -o "$out/j210.o"
cc -O2 -DNDEBUG $F -c "$T/j210_replay.c" -o "$out/rp.o"
cc "$out/j210.o" "$out/rp.o" -o "$out/j210_replay"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g"
cc -O1 $F $SAN -DINF2_J210_HOST_TEST -c "$L/spu_native_j210.c" -o "$out/j210s.o"
cc -O1 $F $SAN -c "$T/j210_fuzz.c" -o "$out/fz.o"
cc $SAN "$out/j210s.o" "$out/fz.o" -o "$out/j210_fuzz"
echo "built $out/j210_replay $out/j210_fuzz"
