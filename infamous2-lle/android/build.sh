#!/bin/zsh
# The Android native build (arm64-v8a, EXPERIMENTAL): libSDL2.so plus the
# recompiled EBOOT as libmain.so. From the Resistance port's android/build.sh
# (itself from the PES 2013 port), with its guards: one build at a time, stop
# on low memory, refuse low disk. Host: macOS (memory_pressure, df -g).
#
#   android/build.sh               build build/android/port/libmain.so
#   android/build.sh --configure   configure only
#   BUILD_TARGET=ps3recomp_runtime ...   build just that target
#   BUILD_JOBS=n                   parallel compiles (default 4)
#
# It needs the Mac build's lift first (recompiled/, spu/, lle/, lle_spu/).
# The lifted C is the same on every platform; this build runs its own passes
# over it for the compile (android/liftopt.sh: trampoline in the context,
# cheaper guest memory accesses, direct tail calls, SPU registers in locals)
# and takes them out again when it ends, so the Mac build's sources are
# untouched. A tree something else already transformed is built as it is.
#
#   PS3RECOMP_DIR      the patched toolkit (default ../ps3recomp-fork)
#   ANDROID_NDK        the NDK (default: $ANDROID_NDK_HOME, else the newest
#                      $ANDROID_HOME/ndk/*); tested with r29
#   INFAMOUS2_ANDROID_FLAGS  compiler flags of the whole build (default
#                      -march=armv8.2-a -mtune=cortex-x4 -DPPU_TRAMP_CTX
#                      -DPPU_DSO_LOCAL; the two defines go with liftopt.sh)
#   INFAMOUS2_ANDROID_SRC  SDL2 2.32 and glslang 15 source trees, SPIRV-Tools
#                      and SPIRV-Headers in glslang's External/ (default
#                      ~/Library/Application Support/infamous2-recomp/deps/android/src)
#
# Exit codes: 0 built, 1 failed, 2 refused (nothing started), 99 memory guard.
export PATH=/opt/homebrew/bin:$PATH
here=${0:A:h}
R=${here:h}                           # infamous2-lle/
TK=${PS3RECOMP_DIR:-${R:h}/ps3recomp-fork}
ABUILD=${INFAMOUS2_ANDROID_BUILD:-$R/build/android}
LOCK=$R/build/android.lock
MIN_DISK_GB=${MIN_DISK_GB:-6} MIN_MEM_PCT=${MIN_MEM_PCT:-12}
JOBS=${BUILD_JOBS:-4}
TARGET=${BUILD_TARGET:-Infamous2Recomp}
SRC=${INFAMOUS2_ANDROID_SRC:-$HOME/Library/Application Support/infamous2-recomp/deps/android/src}
PY=${PY:-$(command -v python3.12 || command -v python3)}
FLAGS=${INFAMOUS2_ANDROID_FLAGS:--march=armv8.4-a+fp16+dotprod -mtune=cortex-x4 -DPPU_TRAMP_CTX -DPPU_DSO_LOCAL -DPPU_SLOW_PRESERVE=2 -DPPU_MG_KNOBS_DIAG}
SDK=${ANDROID_HOME:-${ANDROID_SDK_ROOT:-/opt/homebrew/share/android-commandlinetools}}

refuse() { print -u2 "android build: REFUSED: $*"; exit 2; }

[ -z "$ANDROID_NDK" ] && ANDROID_NDK=${ANDROID_NDK_HOME:-$(print -l $SDK/ndk/*(N/) | tail -1)}
[ -f "$ANDROID_NDK/build/cmake/android.toolchain.cmake" ] || refuse "no NDK at '$ANDROID_NDK' (ANDROID_NDK=...)"
[ -f "$TK/CMakeLists.txt" ] || refuse "no toolkit at $TK (PS3RECOMP_DIR=...)"
[ -f "$R/recompiled/ppu_recomp.h" ] || refuse "no lift at $R/recompiled (the Mac build's README steps)"
SDL2=$(print -l "$SRC"/SDL2-2.*(N/) | tail -1)
GLSLANG=$(print -l "$SRC"/glslang-*(N/) | tail -1)
[ -n "$SDL2" ] && [ -n "$GLSLANG" ] || refuse "SDL2/glslang sources missing under $SRC"

free_gb=$(df -g "$R" | awk 'NR==2{print $4}')
[ "$free_gb" -lt $MIN_DISK_GB ] && refuse "only ${free_gb} GB free on disk (minimum $MIN_DISK_GB)"
mkdir -p "$R/build"
if ! mkdir "$LOCK" 2>/dev/null; then
    holder=$(cat "$LOCK/pid" 2>/dev/null)
    if [ -n "$holder" ] && kill -0 "$holder" 2>/dev/null; then
        refuse "another Android build holds $LOCK (pid $holder)"
    fi
    rm -rf "$LOCK"; mkdir "$LOCK" || refuse "cannot take $LOCK"
fi
echo $$ > "$LOCK/pid"
lifted=
cleanup() {
    if [ -n "$lifted" ]; then
        "$here/liftopt.sh" revert "$R" >> "$ABUILD/liftopt.log" 2>&1 \
            || print -u2 "android build: the lifted sources were NOT restored (see $ABUILD/liftopt.log; android/liftopt.sh revert)"
    fi
    rm -rf "$LOCK"
}
trap cleanup EXIT
trap 'exit 130' INT TERM

if [ ! -f "$ABUILD/build.ninja" ] || [ "$1" = "--configure" ]; then
    echo "android build: configuring $ABUILD"
    echo "  NDK      $ANDROID_NDK"
    echo "  toolkit  $TK"
    mkdir -p "$ABUILD"
    cmake -S "$here" -B "$ABUILD" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
        -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-31 \
        -DANDROID_STL=c++_shared \
        -DCMAKE_BUILD_TYPE=Release \
        -DPS3RECOMP_DIR="$TK" \
        "-DCMAKE_C_FLAGS=$FLAGS" "-DCMAKE_CXX_FLAGS=$FLAGS" -DPORT_CV_SKIP_IDLE_SIGNAL=ON \
        -DRECOMP_DIR="$R/recompiled" -DSPU_DIR="$R/spu" -DFIRMWARE_SPU_DIR="$R/lle_spu" \
        -DINFAMOUS2_SDL2_SOURCE="$SDL2" -DINFAMOUS2_GLSLANG_SOURCE="$GLSLANG" \
        -DPython3_EXECUTABLE="$PY" \
        > "$ABUILD/configure.log" 2>&1 \
        || { tail -30 "$ABUILD/configure.log"; exit 1; }
    grep -E "SDL2:|Vulkan:|Shaders:|Lifted|HLE NID|Firmware" "$ABUILD/configure.log"
    [ "$1" = "--configure" ] && exit 0
fi

# Reconfigure when the cached flags do not match the current build flags
# (e.g. after enabling PPU_TRAMP_CTX, PPU_SLOW_PRESERVE, PPU_MG_KNOBS_DIAG or a newer -march).
if ! grep -q '^CMAKE_CXX_FLAGS:.*-DPPU_SLOW_PRESERVE=2' "$ABUILD/CMakeCache.txt" \
   || ! grep -q '^CMAKE_C_FLAGS:.*-DPPU_MG_KNOBS_DIAG' "$ABUILD/CMakeCache.txt"; then
    echo "android build: reconfiguring $ABUILD with $FLAGS"
    cmake -S "$here" -B "$ABUILD" "-DCMAKE_C_FLAGS=$FLAGS" "-DCMAKE_CXX_FLAGS=$FLAGS" -DPORT_CV_SKIP_IDLE_SIGNAL=ON \
        > "$ABUILD/configure.log" 2>&1 || { tail -30 "$ABUILD/configure.log"; exit 1; }
fi

# The lifted sources as this build compiles them (see the header).
case $("$here/liftopt.sh" status "$R") in
"applied (by this script)")
    echo "android build: an earlier build left the lifted sources transformed: restoring them first"
    "$here/liftopt.sh" revert "$R" > "$ABUILD/liftopt.log" 2>&1 || { tail -5 "$ABUILD/liftopt.log"; exit 1; }
    ;&
plain)
    PS3RECOMP_DIR="$TK" PY="$PY" "$here/liftopt.sh" apply "$R" >> "$ABUILD/liftopt.log" 2>&1 \
        || { tail -5 "$ABUILD/liftopt.log"; exit 1; }
    lifted=1
    tail -1 "$ABUILD/liftopt.log" ;;
*)  echo "android build: the lifted sources are already transformed: built as they are" ;;
esac

cd "$ABUILD" || exit 2
log=$ABUILD/build-last.log
echo "android build: target $TARGET, -j$JOBS, ${free_gb} GB free, log $log"
ninja -j$JOBS -k ${BUILD_KEEP_GOING:-1} ${=TARGET} > "$log" 2>&1 &
pid=$!
low=100
while kill -0 $pid 2>/dev/null; do
    f=$(memory_pressure 2>/dev/null | awk -F': ' '/free percentage/{print int($2)}')
    [ -n "$f" ] && [ "$f" -lt "$low" ] && low=$f
    if [ -n "$f" ] && [ "$f" -lt $MIN_MEM_PCT ]; then
        print -u2 "android build: GUARD: ${f}% memory free, stopping this build"
        kill $pid; wait $pid; exit 99
    fi
    d=$(df -g "$R" | awk 'NR==2{print $4}')
    if [ "$d" -lt 3 ]; then
        print -u2 "android build: GUARD: ${d} GB free on disk, stopping this build"
        kill $pid; wait $pid; exit 99
    fi
    sleep 5
done
wait $pid; rc=$?
echo "android build: ninja rc=$rc, lowest free memory ${low}%"
[ $rc -eq 0 ] || { grep -E "error:|FAILED" "$log" | cut -c1-260 | head -${BUILD_ERRORS:-40}; exit 1; }
tail -1 "$log" | cut -c1-160
