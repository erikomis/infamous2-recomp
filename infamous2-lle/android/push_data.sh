#!/bin/zsh
# Copies the owner's own game into the Android app's internal storage over
# adb, streamed as tar (nothing is staged on the Mac's disk). Needs the debug
# APK installed (run-as). From the Resistance and PES 2013 ports.
#
#   android/push_data.sh              game flash saves patches
#   parts: game   the VFS the Mac build runs from (dev_hdd0/game/NPUA80638 with
#                 the decrypted USRDIR/EBOOT.elf, and the PS3_GAME link), ~14 GB
#          flash  dev_flash (the fonts and firmware files the game reads), ~190 MB
#          saves  a COPY of the Mac's saves (launcher gamedata/); skipped when
#                 the device already has saves, unless INFAMOUS2_SAVES_FORCE=1
#          patches  RPCS3's patches/patch.yml (PS3_PATCHES: Skip Intro and the others)
#
# INFAMOUS2_VFS (default ../infamous2/vfs, as run.sh), PS3_DEV_FLASH and
# INFAMOUS2_GAMEDATA override where they are read from. Nothing on the Mac is
# changed. Layout on the device: see infamous2_android.cpp.
export PATH=/opt/homebrew/bin:$PATH
here=${0:A:h}; R=${here:h}
PKG=io.github.erikomis.infamous2recomp
VFS=${INFAMOUS2_VFS:-${R:h}/infamous2/vfs}
FLASH=${PS3_DEV_FLASH:-$HOME/Library/Application Support/rpcs3/dev_flash}
SAVES=${INFAMOUS2_GAMEDATA:-$HOME/Library/Application Support/infamous2-recomp/gamedata}
PATCHES=${PS3_PATCH_YML:-$HOME/Library/Application Support/rpcs3/patches/patch.yml}
parts=($@); (( $# )) || parts=(game flash saves patches)

die() { print -u2 "push: $*"; exit 1; }
adb get-state >/dev/null 2>&1 || die "no device on adb (USB debugging, then Allow)"
adb shell run-as $PKG true 2>/dev/null || die "$PKG is not installed as a debug APK (android/package_apk.sh --install)"

on_dev() { adb shell run-as $PKG sh -c "'$1'"; }
send() {   # tar from a host directory into files/<dest> on the device
    local from=$1 dest=$2; shift 2
    echo "push: $from -> files/$dest ($*)"
    on_dev "mkdir -p files/$dest"
    python3 -I "$here/tar_stream.py" "$from" "$@" \
        | adb exec-in run-as $PKG sh -c "tar -xf - -C files/$dest" || die "copy of $from failed"
}

free_kb=$(adb shell df -k /data | awk 'NR==2{print $4}')
echo "push: device has $((free_kb / 1024 / 1024)) GB free in /data"

for p in $parts; do
    case $p in
    game)
        [ -f "$VFS/dev_hdd0/game/NPUA80638/USRDIR/EBOOT.elf" ] || die "no decrypted EBOOT.elf under $VFS (INFAMOUS2_VFS=...)"
        need=$(du -sk "$VFS/dev_hdd0/game/NPUA80638" | cut -f1)
        [ "$free_kb" -gt $((need + 4*1024*1024)) ] || die "not enough space on the device for the game"
        # This title's folder only (the VFS may hold others, e.g. the disc
        # release's BCUS98125_INSTALL); the hdd0 home/ saves come from gamedata/.
        send "$VFS" vfs dev_hdd0/game/NPUA80638
        on_dev "cd files/vfs && mkdir -p dev_hdd1 && ln -sfn dev_hdd0/game/NPUA80638 PS3_GAME" ;;
    flash)
        [ -d "$FLASH" ] || die "no dev_flash at $FLASH (PS3_DEV_FLASH=...)"
        send "${FLASH:h}" . "${FLASH:t}"
        [ "${FLASH:t}" = dev_flash ] || on_dev "rm -rf files/dev_flash && mv files/${FLASH:t} files/dev_flash" ;;
    saves)
        [ -d "$SAVES/dev_hdd0" ] || { echo "push: no saves at $SAVES, skipped"; continue; }
        have=$(on_dev "ls files/gamedata/dev_hdd0/home/00000001/savedata 2>/dev/null | head -1")
        if [ -n "$have" ] && [ -z "$INFAMOUS2_SAVES_FORCE" ]; then
            echo "push: the device already has saves, kept (INFAMOUS2_SAVES_FORCE=1 replaces them)"
            continue
        fi
        send "$SAVES" gamedata dev_hdd0 ;;
    patches)
        [ -f "$PATCHES" ] || { echo "push: no RPCS3 patch file at $PATCHES, skipped"; continue; }
        echo "push: $PATCHES -> files/patch.yml"
        adb exec-in run-as $PKG sh -c "cat > files/patch.yml" < "$PATCHES" || die "copy of patch.yml failed" ;;
    *) die "unknown part $p (game flash saves patches)" ;;
    esac
done
on_dev "du -sh files/* 2>/dev/null"
