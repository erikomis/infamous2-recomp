#!/bin/zsh
# gen_memfast.sh apply|revert|check [infamous2-lle dir]
# Cheaper guest memory accesses in the GENERATED lifted sources (untracked, so not a git patch):
#  1. vm_base, vm_inline_ok, ppu_vm_size and ppu_hle_inject_base are read as const in the lifted TUs
#     (PPU_MEMC): all four are set before guest code runs (vm_inline_ok: 01-memfast-diag-early.toolkit.patch),
#     so the compiler may load them once per function instead of again after every guest store
#     (a byte store may alias anything under -fno-strict-aliasing). Other includers (main.cpp,
#     guest_waits.cpp) see them non-const as before.
#  2. vm_coh_reserved drops the acquire load of s_coh_armed: the bitmap starts zeroed and s_coh_armed
#     never returns to 0, so the bitmap alone gives the same answer (one ldar fewer per check, two per store).
#  3. The store-then-recheck compiler barrier orders only the guest location and the bitmap byte
#     (asm with two memory operands) instead of all memory (__atomic_signal_fence).
# Exact inverse on revert (every changed line carries the marker). `check` prints an md5 over all touched files.
set -e
mode=$1; R=${2:?usage: gen_memfast.sh apply|revert|check <infamous2-lle dir>}
cd $R
H=( recompiled/ppu_recomp.h lle/*/*_recomp.h )
C=( recompiled/ppu_recomp_*.cpp lle/*/*_recomp_*.cpp )
M='/* PPU_MEMFAST (gen_memfast.sh) */'
export M
case $mode in
check) cat $H $C | md5 -q ;;
apply)
  for f in $H $C; do [ "$(grep -cF 'PPU_MEMFAST (gen_memfast.sh)' $f)" = 0 ] || { echo "already applied: $f"; exit 1; }; done
  for h in $H; do
    for l in 'extern uint8_t* vm_base;' 'extern int      vm_inline_ok;' 'extern uint32_t ppu_vm_size;' 'extern uint32_t ppu_hle_inject_base;'; do
      [ "$(grep -cxF "$l" $h)" = 1 ] || { echo "no unique '$l': $h"; exit 1; }; done
    perl -pi -e '
      if ($_ eq "extern uint8_t* vm_base;\n") { $_ = "#ifndef PPU_MEMC $ENV{M}\n#define PPU_MEMC $ENV{M}\n#endif $ENV{M}\nextern uint8_t* PPU_MEMC vm_base; $ENV{M}\n"; }
      elsif ($_ eq "extern int      vm_inline_ok;\n") { $_ = "extern PPU_MEMC int vm_inline_ok; $ENV{M}\n"; }
      elsif ($_ eq "extern uint32_t ppu_vm_size;\n") { $_ = "extern PPU_MEMC uint32_t ppu_vm_size; $ENV{M}\n"; }
      elsif ($_ eq "extern uint32_t ppu_hle_inject_base;\n") { $_ = "extern PPU_MEMC uint32_t ppu_hle_inject_base; $ENV{M}\n"; }
      elsif ($_ eq "    if (!__atomic_load_n(&s_coh_armed, __ATOMIC_ACQUIRE)) return 0;\n") { $_ = "    /* s_coh_armed: never back to 0 and the bitmap starts zeroed */ $ENV{M}\n"; }
      elsif ($_ eq "    __atomic_signal_fence(__ATOMIC_SEQ_CST);   /* store, then re-check */ \\\n") { $_ = "    __asm__ volatile(\"\" : \"+m\"(*(T*)(vm_base + (uint32_t)(ea))), \"+m\"(s_coh_bitmap[(uint32_t)(ea) >> 10])); $ENV{M} \\\n"; }
    ' $h
  done
  for c in $C; do
    inc=$(grep -m1 -nE '^#include "[a-z0-9_]+_recomp\.h"$' $c | cut -d: -f1)
    [ "$inc" -le 5 ] 2>/dev/null || { echo "no recomp include near the top: $c"; exit 1; }
    [ "$(grep -cxF 'extern "C" uint8_t* vm_base;' $c)" -le 1 ] || { echo "two vm_base decls: $c"; exit 1; }
    INC=$inc perl -pi -e '
      if ($. == $ENV{INC}) { $_ = "#define PPU_MEMC const $ENV{M}\n" . $_; }
      if ($_ eq "extern \"C\" uint8_t* vm_base;\n") { $_ = "extern \"C\" uint8_t* PPU_MEMC vm_base; $ENV{M}\n"; }
    ' $c
  done
  echo "applied to ${#H} headers, ${#C} sources" ;;
revert)
  for f in $H $C; do
    perl -ni -e '
      my $m = $ENV{M};
      if (index($_, $m) < 0) { print; next; }
      next if $_ eq "#ifndef PPU_MEMC $m\n" || $_ eq "#define PPU_MEMC $m\n" || $_ eq "#endif $m\n" || $_ eq "#define PPU_MEMC const $m\n";
      if    ($_ eq "extern uint8_t* PPU_MEMC vm_base; $m\n") { print "extern uint8_t* vm_base;\n"; }
      elsif ($_ eq "extern PPU_MEMC int vm_inline_ok; $m\n") { print "extern int      vm_inline_ok;\n"; }
      elsif ($_ eq "extern PPU_MEMC uint32_t ppu_vm_size; $m\n") { print "extern uint32_t ppu_vm_size;\n"; }
      elsif ($_ eq "extern PPU_MEMC uint32_t ppu_hle_inject_base; $m\n") { print "extern uint32_t ppu_hle_inject_base;\n"; }
      elsif ($_ eq "    /* s_coh_armed: never back to 0 and the bitmap starts zeroed */ $m\n") { print "    if (!__atomic_load_n(&s_coh_armed, __ATOMIC_ACQUIRE)) return 0;\n"; }
      elsif ($_ =~ /^    __asm__ volatile\(""/) { print "    __atomic_signal_fence(__ATOMIC_SEQ_CST);   /* store, then re-check */ \\\n"; }
      elsif ($_ eq "extern \"C\" uint8_t* PPU_MEMC vm_base; $m\n") { print "extern \"C\" uint8_t* vm_base;\n"; }
      else { print STDERR "unknown marked line: $_"; print; }
    ' $f
  done
  echo "reverted" ;;
esac
