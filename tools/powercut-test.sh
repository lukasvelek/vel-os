#!/bin/sh
# make test-powercut (DESIGN.md, M45c): the power goes in the middle of a write loop and the next boot
# must mount the root cleanly by replaying its journal, with no fsck, and Linux's e2fsck must agree.
# usage: powercut-test.sh <disk image> <OVMF.fd> <root offset MiB> <root MiB>
set -eu
img=$1 ovmf=$2 root_off=$3 root_mb=$4
work=build/powercut.img
log=build/powercut.log
cp --sparse=always "$img" "$work"
mcopy -n -i "$work"@@1048576 ::/boot/limine/limine.conf build/powercut-limine.conf
boot() { # $1: the command line word; QEMU runs in the background, its serial output in $log.$1
	cp build/powercut-limine.conf build/powercut-limine-$1.conf
	echo "    cmdline: $1" >> build/powercut-limine-$1.conf # the last entry is the default one, and has none
	mcopy -o -i "$work"@@1048576 build/powercut-limine-$1.conf ::/boot/limine/limine.conf
	qemu-system-x86_64 -M q35 -cpu qemu64,+smep,+smap,+rdrand -m 1G -bios "$ovmf" -display none \
		-serial file:"$log.$1" -no-reboot -smp 2 -device isa-debug-exit,iobase=0xf4,iosize=0x04 \
		-drive file="$work",if=none,id=boot,format=raw -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0 &
	qemu=$!
}
fail() { echo "make test-powercut: FAILED: $*"; exit 1; }

rm -f "$log.powercut" "$log.powercheck" # an old log would satisfy the wait below at once
boot powercut
for i in $(seq 120); do grep -q "powercut: synced" "$log.powercut" 2>/dev/null && break; sleep 1; done
grep -q "powercut: synced" "$log.powercut" || { kill -9 $qemu; fail "the write loop never got to its first fsync (see $log.powercut)"; }
sleep ${CUT:-3}
kill -9 $qemu # the power cut
wait $qemu 2>/dev/null || true

boot powercheck
for i in $(seq 180); do kill -0 $qemu 2>/dev/null || break; sleep 1; done
kill -9 $qemu 2>/dev/null || true
wait $qemu 2>/dev/null || true
cat "$log.powercut" "$log.powercheck" > "$log"
grep -q "journalled" "$log.powercheck" || fail "the root was not mounted with its journal (see $log)"
! grep -q "read-only\|not unmounted cleanly\|KERNEL PANIC" "$log.powercheck" || fail "the second boot complained (see $log)"
synced=$(tr -d '\r' < "$log.powercut" | sed -n 's/.*powercut: synced \([0-9]\{1,\}\)$/\1/p' | tail -1)
mark=$(tr -d '\r' < "$log.powercheck" | sed -n 's/.*powercheck: mark \([0-9]*\)$/\1/p')
[ -n "$synced" ] && [ "${mark:-0}" -ge "$synced" ] || fail "fsync said $synced was on the disk, the next boot found ${mark:-nothing}"
grep -q "make test-powercut: check passed" "$log.powercheck" || fail "the files could not be read back (see $log)"
dd if="$work" of=build/powercut-root.img bs=1M skip="$root_off" count="$root_mb" status=none
e2fsck -fn build/powercut-root.img > build/powercut-e2fsck.log 2>&1 || { cat build/powercut-e2fsck.log; fail "e2fsck found errors"; }
grep "journal replayed" "$log.powercheck" || true
echo "make test-powercut: passed"
