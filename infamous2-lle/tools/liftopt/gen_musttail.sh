#!/bin/zsh
# gen_musttail.sh apply|revert|check [infamous2-lle dir]
# Direct tail calls in the GENERATED lifted sources (untracked, so not a git patch), the way K2XPC's PPU recompiler does them:
#  - every `g_trampoline_fn = (void(*)(void*))NAME; return; }` (a guest tail call, 193k sites) becomes
#    `[[clang::musttail]] return NAME(ctx); }`: one branch, instead of a TLS store, a return, and the caller's
#    drain loop doing a TLS load and an indirect call;
#  - with no lifted code setting the trampoline any more (the runtime only ever clears it), each TU's
#    DRAIN_TRAMPOLINE after every call becomes empty (#undef + empty #define right after its definition).
# The runtime's own drain loops (thread entry, ps3_indirect_call) stay and find nothing to do.
# Exact inverse on revert. `check` prints an md5 over all touched files.
set -e
mode=$1; R=${2:?usage: gen_musttail.sh apply|revert|check <infamous2-lle dir>}
cd $R
C=( recompiled/ppu_recomp_*.cpp lle/*/*_recomp_*.cpp )
M='/* PPU_MUSTTAIL (gen_musttail.sh) */'
export M
case $mode in
check) cat recompiled/ppu_recomp.h lle/*/*_recomp.h $C | md5 -q ;;
apply)
  for c in $C; do
    [ "$(grep -cF 'clang::musttail' $c)" = 0 ] || { echo "already has musttail: $c"; exit 1; }
    [ "$(grep -cxF '#define DRAIN_TRAMPOLINE(ctx) do { \' $c)" = 1 ] || { echo "no unique DRAIN_TRAMPOLINE: $c"; exit 1; }
  done
  for c in $C; do
    perl -pi -e '
      if ($_ eq "#define DRAIN_TRAMPOLINE(ctx) do { \\\n") { $in = 1; }
      elsif ($in && $_ eq "} while(0)\n") { $in = 0; $_ .= "#undef DRAIN_TRAMPOLINE $ENV{M}\n#define DRAIN_TRAMPOLINE(ctx) do { } while (0) $ENV{M}\n"; }
      s/g_trampoline_fn = \(void\(\*\)\(void\*\)\)(\w+); return; \}/[[clang::musttail]] return $1(ctx); }/g;
    ' $c
    [ "$(grep -cF "$M" $c)" = 2 ] || { echo "drain redefinition not placed: $c"; exit 1; }
  done
  echo "applied to ${#C} sources; tail calls: $(cat $C | grep -o 'clang::musttail' | wc -l | tr -d ' ')" ;;
revert)
  for c in $C; do
    perl -ni -e '
      next if index($_, $ENV{M}) >= 0;
      s/\[\[clang::musttail\]\] return (\w+)\(ctx\); \}/g_trampoline_fn = (void(*)(void*))$1; return; }/g;
      print;
    ' $c
  done
  echo "reverted" ;;
esac
