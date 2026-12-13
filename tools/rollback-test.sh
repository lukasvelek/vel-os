#!/bin/sh
# make test-rollback (DESIGN.md, M36e): a kernel that crashes on purpose is on trial; unattended, the machine
# must fall back to the old kernel by itself and reach init.
# usage: rollback-test.sh <disk image> <good kernel> <crashing kernel> <OVMF.fd> <name>
# The image gets the state `vupdate install` leaves (kernel.old = the good one, kernel = the crashing one, a trial
# marker); then QEMU boots it up to 6 times (the kernel restarts after a panic: panic=1 in the command line). Passes
# when the ESP ends with the good kernel and no marker, and the last boot got as far as init.
set -eu
img=$1 good=$2 crash=$3 ovmf=$4 name=$5
work=build/rollback-$name.img
log=build/rollback-$name.log
cp --sparse=always "$img" "$work"
mcopy -o -i "$work"@@1048576 "$good" ::/boot/kernel.old
mcopy -o -i "$work"@@1048576 "$crash" ::/boot/kernel
printf '1\n' > build/rollback-version
mcopy -o -i "$work"@@1048576 build/rollback-version ::/boot/version
printf '0\n' > build/rollback-trying
mcopy -o -i "$work"@@1048576 build/rollback-trying ::/boot/trying
# the entry's command line: panic=1 restarts the machine after a panic
mcopy -n -i "$work"@@1048576 ::/boot/limine/limine.conf build/rollback-limine.conf
echo "    cmdline: panic=1" >> build/rollback-limine.conf
mcopy -o -i "$work"@@1048576 build/rollback-limine.conf ::/boot/limine/limine.conf
: > "$log"
for boot in 1 2 3 4 5 6; do
	timeout 60 qemu-system-x86_64 -M q35 -cpu qemu64,+smep,+smap,+rdrand -m 1G -bios "$ovmf" -display none \
		-serial file:build/rollback-run.log -no-reboot -smp 2 \
		-drive file="$work",if=none,id=boot,format=raw -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0 || true
	echo "=== boot $boot" >> "$log"
	cat build/rollback-run.log >> "$log"
	if grep -q "Welcome to VEL OS" build/rollback-run.log && ! grep -q "KERNEL PANIC" build/rollback-run.log; then
		break
	fi
done
mcopy -n -i "$work"@@1048576 ::/boot/kernel build/rollback-kernel
if cmp -s build/rollback-kernel "$good" && ! mdir -i "$work"@@1048576 ::/boot 2>/dev/null | grep -qi trying; then
	echo "make test-rollback ($name): passed after $boot boots"
else
	echo "make test-rollback ($name): FAILED (see $log)"
	exit 1
fi
