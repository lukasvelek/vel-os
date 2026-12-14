#!/bin/sh
# make test-late: boots build/vel-os.img with "testlate" on the kernel command line, which runs only the slow groups
# at the end of /bin/test (--late), and prints what they say. usage: test-late.sh <disk image> <OVMF.fd>
set -eu
img=$1 ovmf=$2
work=build/test-late.img
log=build/test-late.log
cp --sparse=always "$img" "$work"
mcopy -n -i "$work"@@1048576 ::/boot/limine/limine.conf build/test-late-limine.conf
echo "    cmdline: testlate" >> build/test-late-limine.conf # the last entry is the default one
mcopy -o -i "$work"@@1048576 build/test-late-limine.conf ::/boot/limine/limine.conf
timeout 1200 qemu-system-x86_64 -M q35 -cpu qemu64,+smep,+smap,+rdrand -m 2G -bios "$ovmf" -display none \
	-serial file:"$log" -no-reboot -smp 4 -netdev user,id=n0 -device virtio-net-pci,netdev=n0 \
	-drive file="$work",if=none,id=boot,format=raw -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0 \
	-device isa-debug-exit,iobase=0xf4,iosize=0x04 || true
grep -a "test: \|make test-late" "$log" | grep -v "test: PASS" || true
grep -q "make test-late: passed" "$log"
