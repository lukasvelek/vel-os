#!/bin/sh
# make test-crypt (DESIGN.md, M36g): the root partition of the image is turned into an encrypted volume (tools/vcrypt);
# the kernel must unlock it with the passphrase, boot to init, and the disk must hold no plain text.
# usage: crypt-test.sh <disk image> <OVMF.fd> <vcrypt binary>
set -eu
img=$1 ovmf=$2 vcrypt=$3
work=build/crypt.img
log=build/crypt-run.log
pass='correct-horse-battery'
cp --sparse=always "$img" "$work"

# the root partition (number 2): copy it out, encrypt, and give the partition the 8 sectors of the header
start=$(sgdisk -i 2 "$work" | sed -n 's/^First sector: \([0-9]*\).*/\1/p')
last=$(sgdisk -i 2 "$work" | sed -n 's/^Last sector: \([0-9]*\).*/\1/p')
sectors=$((last - start + 1))
dd if="$work" of=build/crypt-plain.img bs=512 skip="$start" count="$sectors" status=none
"$vcrypt" format build/crypt-plain.img build/crypt-cipher.img "$pass" 1024
sgdisk -d 2 -n 2:"$start":+$((sectors + 8)) -t 2:8300 -c 2:velos-root "$work" > /dev/null
dd if=build/crypt-cipher.img of="$work" bs=512 seek="$start" conv=notrunc status=none

# nothing readable: /etc/motd is in the root file system
if grep -aq "read from the ext2 root on disk" "$work"; then
	echo "make test-crypt: FAILED (plain text on the disk)"
	exit 1
fi

# the entry's command line: the passphrase (or a wrong one) without asking
boot() {
	mcopy -n -i "$work"@@1048576 ::/boot/limine/limine.conf build/crypt-limine.conf
	echo "    cmdline: panic=1 crypttest crypt.pass=$1" >> build/crypt-limine.conf
	mcopy -o -i "$work"@@1048576 build/crypt-limine.conf ::/boot/limine/limine.conf
	timeout 60 qemu-system-x86_64 -M q35 -cpu qemu64,+smep,+smap,+rdrand -m 1G -bios "$ovmf" -display none \
		-serial file:"$log" -no-reboot -smp 2 \
		-drive file="$work",if=none,id=boot,format=raw -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0 || true
}

# the bootloader's own copy of the config is kept: each boot writes it fresh from the image's original
orig=build/crypt-orig-limine.conf
mcopy -n -i "$work"@@1048576 ::/boot/limine/limine.conf "$orig"
setconf() { mcopy -o -i "$work"@@1048576 "$orig" ::/boot/limine/limine.conf; }

# a wrong passphrase: no root
setconf
boot wrong
grep -aq "wrong passphrase" "$log" && ! grep -aq "Welcome to VEL OS" "$log" || { echo "make test-crypt: FAILED (a wrong passphrase was not refused, see $log)"; exit 1; }

# the right one, twice: what the first boot wrote has to read back
for n in 1 2; do
	setconf
	boot "$pass"
	grep -aq "unlocked as" "$log" && grep -aq "Welcome to VEL OS" "$log" || { echo "make test-crypt: FAILED (boot $n, see $log)"; exit 1; }
done
if grep -aq "read from the ext2 root on disk" "$work"; then
	echo "make test-crypt: FAILED (plain text on the disk after running)"
	exit 1
fi
echo "make test-crypt: passed"
