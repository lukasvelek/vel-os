#!/bin/sh
# make test-install (M61a): an ISO with an answer file installs on an empty disk with nobody there; Linux's tools check the
# disk; then the disk boots by itself and passes a few groups of the test suite. usage: install-test.sh <image> <OVMF.fd> <limine>
set -eu
img=$1 ovmf=$2 limine=$3
disk=build/install.img log=build/install.log
fail() { echo "make test-install: FAILED ($1)"; tail -15 "$log" | cut -c1-300; exit 1; }
boot() { # seconds, QEMU's drives
	limit=$1; shift; rm -f "$log"
	timeout "$limit" qemu-system-x86_64 -M q35 -cpu qemu64,+smep,+smap,+rdrand -m 2560M -bios "$ovmf" -display none -serial file:"$log" \
		-no-reboot -smp 4 -drive file="$disk",if=none,id=disk,format=raw -device virtio-blk-pci,drive=disk,disable-legacy=on,bootindex=1 \
		-device isa-debug-exit,iobase=0xf4,iosize=0x04 "$@" || true
}
printf '# make test-install\ndisk=/dev/vda\nuser=anna\nname=Anna Test\npassword=Zq7-anna-Zq7\n' > build/answers
ISO_CMDLINE=text sh tools/iso.sh "$img" "$limine" build/install.iso build/answers
rm -f "$disk"; truncate -s 3G "$disk"
boot 700 -cdrom build/install.iso
grep -aq "VEL OS is installed on /dev/vda" "$log" || fail "the installer did not finish"
grep -a "vinstall\|in memory mounted" "$log" | head -5

sgdisk -v "$disk" | grep -q "No problems found" || fail "sgdisk finds problems in the partition table"
start=$(sgdisk -i 2 "$disk" | sed -n 's/^First sector: \([0-9]*\).*/\1/p')
last=$(sgdisk -i 2 "$disk" | sed -n 's/^Last sector: \([0-9]*\).*/\1/p')
dd if="$disk" of=build/install-root.img bs=512 skip="$start" count=$((last - start + 1)) conv=sparse status=none
e2fsck -f -n build/install-root.img > build/install-fsck.log 2>&1 || fail "e2fsck: $(tail -3 build/install-fsck.log)"
cat() { debugfs -R "cat $1" build/install-root.img 2> /dev/null; }
cat /etc/passwd | grep -q '^anna:x:1000:1000:Anna Test:/home/anna:' || fail "no account in /etc/passwd"
cat /etc/shadow | grep -q '^root:\*:' || fail "root has a password"
debugfs -R "stat /bin/sudo" build/install-root.img 2> /dev/null | grep -q "Mode:  04755" || fail "sudo lost its setuid bit"
debugfs -R "ls /usr/lib" build/install-root.img 2> /dev/null | grep -q vel-boot && fail "the installer's files were copied too"
command -p grep -aq "Zq7-anna-Zq7" build/install-root.img && fail "the password is on the disk in plain text"

mcopy -n -o -i "$disk"@@1048576 ::/boot/limine/limine.conf build/install-limine.conf
echo "    cmdline: testlate testonly=exec,files,links,ptrace" >> build/install-limine.conf
mcopy -o -i "$disk"@@1048576 build/install-limine.conf ::/boot/limine/limine.conf
boot 200
grep -q "make test-late: passed" "$log" || fail "the installed system: $(grep -a 'test: FAIL' "$log" | head -5)"
echo "make test-install: passed"
rm -f build/install-root.img build/install.iso "$disk"
