#!/bin/sh
# make test-late: boots build/vel-os.img with "testlate" on the kernel command line, which runs only the slow groups
# of /bin/test (--late), and prints what they say. TESTS picks groups by name, commas between them; each word gets a
# virtual machine of its own, all at the same time (2 GB each): TESTS="ptrace,sandbox build_tools".
# TWICE=1 runs them twice and says how many pages the second run did not give back.
# SOAK=SECONDS is for the group soak (make test-desktop): how long to use the desktop.
# usage: test-late.sh <disk image> <OVMF.fd>
set -eu
img=$1 ovmf=$2

linux_check() # the disk after the machine powered off, and what test_xattr left on it
{
	tail -c +$((65 * 1048576 + 1)) "$1" | cp --sparse=always /dev/stdin "$1.root"
	e2fsck -fn "$1.root" && { ! debugfs -R "stat /root/from-velos-xattr" "$1.root" 2>&1 | grep -q "^Inode" \
		|| [ "$(debugfs -R "ea_get -V /root/from-velos-xattr user.zone" "$1.root" 2>/dev/null)" = "written by VEL OS" ]; } || { rm -f "$1.root"; return 1; }
	rm -f "$1.root"
}

boot() # number, groups
{
	work=build/test-late$1.img log=build/test-late$1.log
	rm -f "$log"
	cp --sparse=always "$img" "$work"
	mcopy -n -i "$work"@@1048576 ::/boot/limine/limine.conf "build/test-late$1.conf"
	echo "    cmdline: testlate fwport=$((7700 + $1))${2:+ testonly=$2}${TWICE:+ testtwice}${SOAK:+ soak=$SOAK}" >> "build/test-late$1.conf" # the last entry is the default one
	mcopy -o -i "$work"@@1048576 "build/test-late$1.conf" ::/boot/limine/limine.conf
	rm -f "build/test-late$1-blank.img" && truncate -s 320M "build/test-late$1-blank.img" # M59a: a disk to partition
	rm -f "build/test-late$1.qmp"; python3 tools/test-host.py "$log" "build/test-late$1.qmp" > "build/test-late$1-host.log" 2>&1 &
	timeout $((1200 + ${SOAK:-0} * 2)) qemu-system-x86_64 -M q35 -cpu qemu64,+smep,+smap,+rdrand,+svm,+npt -m 2G -bios "$ovmf" -display none -vga none -device virtio-vga \
		-serial file:"$log" -no-reboot -smp 4 -netdev "user,id=n0,hostfwd=tcp:127.0.0.1:$((7700 + $1))-:7000,hostfwd=tcp:127.0.0.1:$((7800 + $1))-:22,hostfwd=udp:127.0.0.1:$((7700 + $1))-:7000" -device virtio-net-pci,netdev=n0,disable-legacy=on \
		-drive file="$work",if=none,id=boot,format=raw -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0 \
		-drive file="build/test-late$1-blank.img",if=none,id=blank,format=raw,discard=unmap -device virtio-blk-pci,drive=blank,disable-legacy=on \
		-device qemu-xhci,id=xhci,p2=8 -qmp "unix:build/test-late$1.qmp,server=on,wait=off" \
		-audiodev none,id=a0 -device virtio-sound-pci,audiodev=a0 \
		-device isa-debug-exit,iobase=0xf4,iosize=0x04 || true
	! grep -q "vda2 unmounted" "$log" || linux_check "$work" >> "$log" 2>&1 || echo "test: FAIL Linux finds the disk in order" >> "$log"
	rm -f "$work" "build/test-late$1-blank.img"
}

n=0
if [ -z "${TESTS:-}" ]; then
	n=1; boot 1 "" &
else
	for groups in $TESTS; do n=$((n + 1)); boot $n "$groups" & done
fi
wait
failed=0
for i in $(seq $n); do
	grep -a "test: \|make test-late\|panic" "build/test-late$i.log" | grep -v "test: PASS" || true
	echo "($(grep -ac 'test: PASS' "build/test-late$i.log" || true) checks passed)"
	{ grep -q "make test-late: passed" "build/test-late$i.log" && ! grep -aq "test: FAIL" "build/test-late$i.log"; } || failed=1
done
exit $failed
