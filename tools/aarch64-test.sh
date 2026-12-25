#!/bin/sh
# make test-aarch64 (M44): boots the aarch64 image on QEMU's `virt` machine and runs groups of /bin/test there, each word
# of TESTS in a machine of its own (2 GB each), all at the same time.
# usage: aarch64-test.sh <disk image> <QEMU_EFI.fd> <qemu-system-aarch64>
set -eu
img=$1 efi=$2 qemu=$3
# shortcut: not the groups that need ports this image lacks (clang, Perl...) or make test's network
TESTS=${TESTS:-"exec,fork,pipes,files,users,signals,signal_handlers,jobs,fault_handlers,memory,mprotect,time,threads,links,pty,unix,limits,sigchld,xattr
	browser,qt,python ptrace,nofollow,partitions,firewall,nat,posix_gaps,shared_memory,memory_pressure,sandbox,fuzz,png,trash,settings,disk_apps,session_items"}
work=$(dirname "$img")/test
mkdir -p "$work"

boot() # number, groups
{
	disk=$work/$1.img
	rm -f "$work/$1.log" "$work/$1.qmp"
	cp --sparse=always "$img" "$disk"
	mcopy -n -i "$disk"@@1048576 ::/boot/limine/limine.conf "$work/$1.conf"
	echo "    cmdline: testlate fwport=$((7950 + $1)) testonly=$2" >> "$work/$1.conf" # the last entry is the default one
	mcopy -o -i "$disk"@@1048576 "$work/$1.conf" ::/boot/limine/limine.conf
	rm -f "$work/$1-blank.img" && truncate -s 320M "$work/$1-blank.img"
	python3 tools/test-host.py "$work/$1.log" "$work/$1.qmp" > "$work/$1-host.log" 2>&1 &
	timeout 900 $qemu -M virt,gic-version=3 -cpu cortex-a72 -smp 4 -m 2G -bios "$efi" -nodefaults -display none \
		-serial file:"$work/$1.log" -no-reboot \
		-drive if=none,format=raw,file="$disk",id=boot -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0 \
		-drive if=none,format=raw,file="$work/$1-blank.img",id=blank,discard=unmap -device virtio-blk-pci,drive=blank,disable-legacy=on \
		-device virtio-gpu-pci -device qemu-xhci,id=xhci,p2=8 -audiodev none,id=a0 -device virtio-sound-pci,audiodev=a0 \
		-netdev "user,id=n0,hostfwd=tcp:127.0.0.1:$((7950 + $1))-:7000,hostfwd=udp:127.0.0.1:$((7950 + $1))-:7000" \
		-device virtio-net-pci,netdev=n0,disable-legacy=on -qmp "unix:$work/$1.qmp,server=on,wait=off" 2> /dev/null || true
	rm -f "$disk" "$work/$1-blank.img"
}

n=0
for groups in $TESTS; do n=$((n + 1)); boot $n "$groups" & done
wait
failed=0
for i in $(seq $n); do
	grep -a "test: FAIL\|make test-late: \|PANIC" "$work/$i.log" || true
	echo "($(grep -ac 'test: PASS' "$work/$i.log" || true) checks passed)"
	grep -aq "make test-late: passed" "$work/$i.log" || failed=1
done
[ $failed = 0 ] && echo "test-aarch64: PASS" || { echo "test-aarch64: FAIL (see $work/*.log)"; exit 1; }
