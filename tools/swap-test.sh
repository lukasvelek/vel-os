#!/bin/sh
# make test-swap (M65): a machine with 512 MiB of memory and a swap partition runs test_swap (user/test.c), which needs
# 600 MiB; afterwards the partition must show nothing of what was in memory. usage: swap-test.sh <image> <OVMF.fd>
# NOZSWAP=1: without compression in memory, to compare (then the test of memory alone fails, as it should)
set -eu
img=$1 ovmf=$2
t=build/swap${NOZSWAP:+-plain} disk=$t.img copy=$t-boot.img log=$t-test.log esp=1048576
rm -f "$disk" "$copy" "$log"
truncate -s 1100M "$disk"
sgdisk -n 1:2048:0 -t 1:8200 "$disk" > /dev/null
cp --sparse=always "$img" "$copy"
mcopy -n -o -i "$copy"@@$esp ::/boot/limine/limine.conf $t-limine.conf
echo "    cmdline: testlate testonly=swap${NOZSWAP:+ nozswap}" >> $t-limine.conf
mcopy -o -i "$copy"@@$esp $t-limine.conf ::/boot/limine/limine.conf
timeout 600 qemu-system-x86_64 -M q35 -cpu qemu64,+smep,+smap,+rdrand,+aes,+ssse3 -m 512M -bios "$ovmf" -display none -serial file:"$log" \
	-no-reboot -smp 4 -drive file="$copy",if=none,id=root,format=raw -device virtio-blk-pci,drive=root,disable-legacy=on,bootindex=0 \
	-drive file="$disk",if=none,id=swap,format=raw -device virtio-blk-pci,drive=swap,disable-legacy=on \
	-device isa-debug-exit,iobase=0xf4,iosize=0x04 || true
grep -a "swap" "$log" | cut -c1-300
grep -q "make test-late: passed" "$log" || { echo "make test-swap: FAILED"; tail -15 "$log" | cut -c1-300; exit 1; }
[ "$(du -m "$disk" | cut -f1)" -gt 60 ] || { echo "make test-swap: FAILED (almost nothing was written)"; exit 1; }
if grep -aq "VEL-SWAP-SECRET" "$disk"; then echo "make test-swap: FAILED (plain text on the disk)"; exit 1; fi
echo "make test-swap: passed"
rm -f "$disk" "$copy"
