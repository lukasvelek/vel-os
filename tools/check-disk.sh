#!/bin/sh
# make test, after VEL OS powered off: Linux's own tools check the boot disk's filesystems
# and read the files /bin/test wrote (test_disk_files in user/test.c).
# usage: check-disk.sh <image> <esp MiB> <root MiB>   (layout as in the Makefile's build_img)
set -e
img=$1 esp_mb=$2 root_mb=$3
tmp=$(mktemp -d)
trap 'rm -r "$tmp"' EXIT

dd if="$img" of="$tmp/esp" bs=1M skip=1 count="$esp_mb" status=none
dd if="$img" of="$tmp/root" bs=1M skip=$((1 + esp_mb)) count="$root_mb" status=none

expected="written by VEL OS"
fail() { echo "check-disk: $*"; exit 1; }

e2fsck -fn "$tmp/root" > "$tmp/e2fsck.log" 2>&1 || { cat "$tmp/e2fsck.log"; fail "e2fsck found errors in the ext2 root"; }
[ "$(debugfs -R 'cat /root/from-velos.txt' "$tmp/root" 2>/dev/null)" = "$expected" ] \
    || fail "Linux (debugfs) cannot read /root/from-velos.txt"
fsck.fat -n "$tmp/esp" > "$tmp/fsck.log" 2>&1 || { cat "$tmp/fsck.log"; fail "fsck.fat found errors in the ESP"; }
[ "$(mtype -i "$tmp/esp" '::/A long file name from VEL OS.txt')" = "$expected" ] \
    || fail "Linux (mtools) cannot read /boot/A long file name from VEL OS.txt"
echo "check-disk: e2fsck and fsck.fat are happy; Linux reads the files VEL OS wrote"
