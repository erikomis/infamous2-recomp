#!/bin/zsh
# gen_tramp.sh apply|revert|check <infamous2-lle dir>
# PPU_TRAMP_CTX for the GENERATED lifted sources (untracked, so not a git patch):
#  - each *_recomp.h / ppu_recomp.h: `void (*tramp_fn)(void*);` added as the last ppu_context member (after vrsave),
#    matching runtime/ppu/ppu_context.h with 01-tramp-ctx.toolkit.patch;
#  - each lifted .cpp: the TLS declaration of g_trampoline_fn becomes a macro naming the context's field.
# Exact inverse on revert (the added lines are unique). `check` prints an md5 over all touched files.
set -e
mode=$1; R=${2:?usage: gen_tramp.sh apply|revert|check <infamous2-lle dir>}
cd $R
H=( recompiled/ppu_recomp.h lle/*/*_recomp.h )
C=( recompiled/ppu_recomp_*.cpp lle/*/*_recomp_*.cpp )
DECL='extern "C" PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);'
MAC='#define g_trampoline_fn (((ppu_context*)(ctx))->tramp_fn) /* PPU_TRAMP_CTX (gen_tramp.sh) */'
FIELD='    void (*tramp_fn)(void*);  /* PPU_TRAMP_CTX (gen_tramp.sh) */'
case $mode in
check) cat $H $C | md5 -q ;;
apply)
  for h in $H; do
    [ "$(grep -c 'PPU_TRAMP_CTX (gen_tramp.sh)' $h)" = 0 ] || { echo "already applied: $h"; exit 1; }
    [ "$(grep -c '^    uint32_t vrsave; ' $h)" = 1 ] || { echo "no unique vrsave line: $h"; exit 1; }
    FIELD="$FIELD" perl -pi -e 'if (/^    uint32_t vrsave; /) { $_ .= "$ENV{FIELD}\n"; }' $h
  done
  for c in $C; do
    [ "$(grep -cxF "$DECL" $c)" = 1 ] || { echo "no unique decl: $c"; exit 1; }
    DECL="$DECL" MAC="$MAC" perl -pi -e 'if ($_ eq "$ENV{DECL}\n") { $_ = "$ENV{MAC}\n"; }' $c
  done
  echo "applied to ${#H} headers, ${#C} sources" ;;
revert)
  for h in $H; do FIELD="$FIELD" perl -ni -e 'print unless $_ eq "$ENV{FIELD}\n"' $h; done
  for c in $C; do DECL="$DECL" MAC="$MAC" perl -pi -e 'if ($_ eq "$ENV{MAC}\n") { $_ = "$ENV{DECL}\n"; }' $c; done
  echo "reverted" ;;
esac
