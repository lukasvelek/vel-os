#!/bin/sh
# make test-fuzz (M46a): machines with the kernel that notes its coverage (kernel/core/kcov.c) run fuzz -c for
# FUZZSECS seconds (60), each from its own seed. A kernel that panics leaves the program that did it in build/fuzz-N.log.
# usage: fuzz-test.sh <image> <kcov kernel> <OVMF.fd>; MACHINES=2, FUZZSEED=the first seed (default: the time)
set -eu
img=$1 kernel=$2 ovmf=$3 secs=${FUZZSECS:-60} seed=${FUZZSEED:-$(date +%s)} machines=${MACHINES:-2} esp=1048576 bad=0
mcopy -n -o -i "$img"@@$esp ::/boot/limine/limine.conf build/fuzz-limine.conf
i=0
while [ $i -lt "$machines" ]; do
	i=$((i + 1))
	copy=build/fuzz-$i.img
	rm -f "$copy" build/fuzz-$i.log
	cp --sparse=always "$img" "$copy"
	{ cat build/fuzz-limine.conf; echo "    cmdline: testlate testonly=guided_fuzz fuzzsecs=$secs fuzzseed=$((seed + i))"; } > build/fuzz-$i.conf
	mcopy -o -i "$copy"@@$esp build/fuzz-$i.conf ::/boot/limine/limine.conf
	mcopy -o -i "$copy"@@$esp "$kernel" ::/boot/kernel
	timeout $((secs * 2 + 300)) qemu-system-x86_64 -M q35 -cpu qemu64,+smep,+smap,+rdrand,+aes,+ssse3 -m 1G -bios "$ovmf" -display none \
		-serial file:build/fuzz-$i.log -no-reboot -smp 2 -drive file="$copy",if=none,id=root,format=raw \
		-device virtio-blk-pci,drive=root,disable-legacy=on -netdev user,id=n,restrict=on -device virtio-net-pci,netdev=n,disable-legacy=on \
		-device isa-debug-exit,iobase=0xf4,iosize=0x04 &
done
wait
while [ $i -gt 0 ]; do
	grep -a "^fuzz:\|PANIC" build/fuzz-$i.log | tail -2 | cut -c1-300
	if ! grep -aq "make test-late: passed" build/fuzz-$i.log; then
		bad=1
		echo "make test-fuzz: FAILED on machine $i, see build/fuzz-$i.log"
		grep -a -A12 "PANIC" build/fuzz-$i.log | cut -c1-400 || tail -5 build/fuzz-$i.log | cut -c1-300
	fi
	rm -f build/fuzz-$i.img build/fuzz-$i.conf
	i=$((i - 1))
done
[ $bad = 0 ] && echo "make test-fuzz: passed"
exit $bad
