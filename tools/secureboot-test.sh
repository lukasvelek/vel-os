#!/bin/sh
# make test-secureboot (DESIGN.md, M36f): UEFI Secure Boot in OVMF with a key made here. The ESP gets signed sets
# (tools/bootset.sh), as an installed machine has them. A set must boot; one with a changed kernel byte or a changed config
# and an unsigned BOOTX64.EFI must not; and a set that crashes on trial must give way to the one before.
# usage: secureboot-test.sh <disk image> <vboot.efi> <limine dir> <kernel> <tools dir (sbsign, virt-fw-vars)> <OVMF dir> <crashing kernel>
set -eu
img=$1 vboot=$2 limine=$3 kernel=$4 tools=$5 ovmf=$6 crash=$7
export LD_LIBRARY_PATH=$tools/usr/lib/x86_64-linux-gnu PYTHONPATH=$tools/usr/lib/python3/dist-packages
dir=build/secureboot
mkdir -p $dir
guid=11111111-2222-3333-4444-555555555555

# the key is the platform key, the key-exchange key and the db key at once: enough for a test
openssl req -x509 -newkey rsa:2048 -nodes -sha256 -days 30 -subj /CN=velos-secureboot-test \
	-keyout $dir/key.pem -out $dir/cert.pem 2> /dev/null
python3 $tools/usr/bin/virt-fw-vars -i $ovmf/OVMF_VARS_4M.fd -o $dir/vars.fd \
	--set-pk $guid $dir/cert.pem --add-kek $guid $dir/cert.pem --add-db $guid $dir/cert.pem --secure-boot > /dev/null

export SBSIGN=$tools/usr/bin/sbsign KEY=$dir/key.pem CERT=$dir/cert.pem CMDLINE=panic=1
sh tools/bootset.sh $dir/v1 1 "$kernel" "$vboot" "$limine"
sh tools/bootset.sh $dir/v2 2 "$crash" "$vboot" "$limine"
printf v1 > $dir/one; printf v2 > $dir/two; echo 0 > $dir/trying

# one boot of a copy of the image; $1: name; the others: the ESP files to put in (as SRC:DEST)
boot() {
	name=$1; shift
	work=$dir/$name.img
	cp --sparse=always "$img" $work
	mmd -i $work@@1048576 ::/EFI/vel/v1 ::/EFI/vel/v2
	for pair in "$@"; do
		mcopy -o -i $work@@1048576 "${pair%%:*}" "::${pair#*:}"
	done
	cp $dir/vars.fd $dir/$name.vars
	run $name
}
run() {
	name=$1 work=$dir/$1.img
	timeout 60 qemu-system-x86_64 -machine q35,smm=on -global driver=cfi.pflash01,property=secure,value=on \
		-cpu qemu64,+smep,+smap,+rdrand -m 1G -display none -serial file:$dir/$name.log -no-reboot -smp 2 \
		-drive if=pflash,format=raw,unit=0,file=$ovmf/OVMF_CODE_4M.secboot.fd,readonly=on \
		-drive if=pflash,format=raw,unit=1,file=$dir/$name.vars \
		-drive file=$work,if=none,id=boot,format=raw -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0 || true
}
ok() { grep -aq "velOS booting" $dir/$1.log; } # the kernel's first line: it was started
fail() { echo "make test-secureboot: FAILED ($1, see $dir/$2.log)"; exit 1; }

signed="$dir/v1/vboot.efi:/EFI/BOOT/BOOTX64.EFI $dir/one:/EFI/vel/current $dir/one:/EFI/vel/previous"
for v in 1 2; do for f in limine.efi limine.conf kernel; do signed="$signed $dir/v$v/$f:/EFI/vel/v$v/$f"; done; done
# shellcheck disable=SC2086
boot good $signed
ok good || fail "the signed set did not boot" good

# a kernel with one byte changed: Limine's hash check refuses it
cp "$kernel" $dir/kernel.bad
printf '\177' | dd of=$dir/kernel.bad bs=1 seek=4096 conv=notrunc status=none
# shellcheck disable=SC2086
boot badkernel $signed $dir/kernel.bad:/EFI/vel/v1/kernel
ok badkernel && fail "a changed kernel booted" badkernel

# a changed config (another command line): the checksum in Limine no longer matches
{ cat $dir/v1/limine.conf; echo "    cmdline: text"; } > $dir/limine.bad.conf
# shellcheck disable=SC2086
boot badconf $signed $dir/limine.bad.conf:/EFI/vel/v1/limine.conf
ok badconf && fail "a changed config booted" badconf

# the unsigned vboot.efi: the firmware refuses it
# shellcheck disable=SC2086
boot unsigned $signed "$vboot:/EFI/BOOT/BOOTX64.EFI"
ok unsigned && fail "an unsigned BOOTX64.EFI booted" unsigned

# an update that crashes: the third start is the set before again, and it still has a valid signature
# shellcheck disable=SC2086
boot trial $signed $dir/two:/EFI/vel/current $dir/trying:/boot/trying
for n in 2 3; do run trial; done
ok trial || fail "nothing started after the trial" trial
mtype -i $dir/trial.img@@1048576 ::/EFI/vel/current | grep -q v1 || fail "the crashing set is still the current one" trial

echo "make test-secureboot: passed"
