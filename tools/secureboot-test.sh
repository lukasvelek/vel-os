#!/bin/sh
# make test-secureboot (DESIGN.md, M36f): UEFI Secure Boot in OVMF with a key made here. The ESP gets the signed set:
# vboot.efi and Limine signed with the key, Limine with the checksum of limine.conf enrolled (limine enroll-config),
# and the config naming the kernel by its BLAKE2B hash. The set must boot; a changed kernel byte, a changed config
# and an unsigned BOOTX64.EFI must not.
# usage: secureboot-test.sh <disk image> <vboot.efi> <limine dir> <kernel> <tools dir (sbsign, virt-fw-vars)> <OVMF dir>
set -eu
img=$1 vboot=$2 limine=$3 kernel=$4 tools=$5 ovmf=$6
export LD_LIBRARY_PATH=$tools/usr/lib/x86_64-linux-gnu PYTHONPATH=$tools/usr/lib/python3/dist-packages
dir=build/secureboot
mkdir -p $dir
guid=11111111-2222-3333-4444-555555555555

# the key is the platform key, the key-exchange key and the db key at once: enough for a test
openssl req -x509 -newkey rsa:2048 -nodes -sha256 -days 30 -subj /CN=velos-secureboot-test \
	-keyout $dir/key.pem -out $dir/cert.pem 2> /dev/null
python3 $tools/usr/bin/virt-fw-vars -i $ovmf/OVMF_VARS_4M.fd -o $dir/vars.fd \
	--set-pk $guid $dir/cert.pem --add-kek $guid $dir/cert.pem --add-db $guid $dir/cert.pem --secure-boot > /dev/null

sign() { $tools/usr/bin/sbsign --key $dir/key.pem --cert $dir/cert.pem --output "$2" "$1" > /dev/null; }

# the set: config with the kernel's hash, Limine with the config's hash, both signed
khash=$(b2sum "$kernel" | cut -d' ' -f1)
sed "s|path: boot():/boot/kernel$|path: boot():/boot/kernel#$khash|" boot/limine.conf > $dir/limine.conf
chash=$(b2sum $dir/limine.conf | cut -d' ' -f1)
cp $limine/BOOTX64.EFI $dir/limine.efi
$limine/limine enroll-config $dir/limine.efi "$chash" > /dev/null
sign $dir/limine.efi $dir/limine.signed.efi
sign "$vboot" $dir/vboot.signed.efi

# one boot of a copy of the image; $1: name; the others: the ESP files to put in (as SRC:DEST)
boot() {
	name=$1; shift
	work=$dir/$name.img
	cp --sparse=always "$img" $work
	for pair in "$@"; do
		mcopy -o -i $work@@1048576 "${pair%%:*}" "::${pair#*:}"
	done
	cp $dir/vars.fd $dir/$name.vars
	timeout 60 qemu-system-x86_64 -machine q35,smm=on -global driver=cfi.pflash01,property=secure,value=on \
		-cpu qemu64,+smep,+smap,+rdrand -m 1G -display none -serial file:$dir/$name.log -no-reboot -smp 2 \
		-drive if=pflash,format=raw,unit=0,file=$ovmf/OVMF_CODE_4M.secboot.fd,readonly=on \
		-drive if=pflash,format=raw,unit=1,file=$dir/$name.vars \
		-drive file=$work,if=none,id=boot,format=raw -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0 || true
}
ok() { grep -aq "velOS booting" $dir/$1.log; } # the kernel's first line: it was started
fail() { echo "make test-secureboot: FAILED ($1, see $dir/$2.log)"; exit 1; }

signed="$dir/vboot.signed.efi:/EFI/BOOT/BOOTX64.EFI $dir/limine.signed.efi:/EFI/vel/limine.efi $dir/limine.conf:/boot/limine/limine.conf $kernel:/boot/kernel"
# shellcheck disable=SC2086
boot good $signed
ok good || fail "the signed set did not boot" good

# a kernel with one byte changed: Limine's hash check refuses it
cp "$kernel" $dir/kernel.bad
printf '\177' | dd of=$dir/kernel.bad bs=1 seek=4096 conv=notrunc status=none
# shellcheck disable=SC2086
boot badkernel $signed $dir/kernel.bad:/boot/kernel
ok badkernel && fail "a changed kernel booted" badkernel

# a changed config (another command line): the checksum in Limine no longer matches
{ cat $dir/limine.conf; echo "    cmdline: panic=1"; } > $dir/limine.bad.conf
# shellcheck disable=SC2086
boot badconf $signed $dir/limine.bad.conf:/boot/limine/limine.conf
ok badconf && fail "a changed config booted" badconf

# the unsigned vboot.efi: the firmware refuses it
# shellcheck disable=SC2086
boot unsigned $signed "$vboot:/EFI/BOOT/BOOTX64.EFI"
ok unsigned && fail "an unsigned BOOTX64.EFI booted" unsigned

echo "make test-secureboot: passed"
