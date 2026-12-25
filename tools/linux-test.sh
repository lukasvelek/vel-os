#!/bin/sh
# make test-linux (M50a): unmodified Linux programs of this machine (glibc, python3, bash, coreutils) run in VEL OS, on a
# disk mounted at /compat/linux (test_linux in user/test.c). usage: linux-test.sh <image> <OVMF.fd>
set -eu
img=$1 ovmf=$2
root=build/linux-root disk=build/linux.img part=build/linux.part copy=build/linux-boot.img log=build/linux-test.log esp=1048576
rm -rf "$root" "$disk" "$part" "$copy" "$log"
mkdir -p "$root/test"
cc=$(command -v clang || command -v gcc)
"$cc" -O1 -o "$root/test/check" tools/linux-test/check.c -pthread
"$cc" -O1 -static -o "$root/test/check-static" tools/linux-test/check.c -pthread
# 32-bit programs too (M50b), if the compiler can make them (Debian's and Ubuntu's package gcc-multilib); the static one with
# 64-bit times and file sizes
cc32=${CC32:-$cc -m32} runs=5
if $cc32 -O1 -o "$root/test/check32" tools/linux-test/check.c -pthread 2> /dev/null; then
	$cc32 -O1 -static -D_TIME_BITS=64 -D_FILE_OFFSET_BITS=64 -o "$root/test/check32-static" tools/linux-test/check.c -pthread
	mkdir -p "$root/usr/lib32" "$root/usr/lib"
	ln -sfn usr/lib32 "$root/lib32"
	for lib in libc.so.6 libgcc_s.so.1 ld-linux.so.2; do cp -L "$($cc32 -print-file-name=$lib)" "$root/usr/lib32/"; done
	ln -s ../lib32/ld-linux.so.2 "$root/usr/lib/ld-linux.so.2"
	runs=7
else
	echo "linux-test: no 32-bit C compiler ($cc32): 32-bit programs are not tested"
fi
cp tools/linux-test/check.py tools/linux-test/check.sh tools/linux-test/display.py "$root/test/"
sh tools/linux-root.sh "$root" python3 bash sh ls sort head tail tr uname echo cat cp rm mkdir mktemp wc find grep tar gzip diff sed git
for lib in $(ldd "$root/test/check" | grep -o '/[^ ]*'); do [ -e "$root/usr$lib" ] || [ -e "$root$lib" ] || { mkdir -p "$root$(dirname "$lib")"; cp -L "$lib" "$root$lib"; }; done
# pthread_cancel loads it when it is needed
gcc_s=$(ldconfig -p | sed -n 's/.*libgcc_s.so.1 .*x86-64.* => //p' | head -1)
[ -z "$gcc_s" ] || cp -L "$gcc_s" "$root/usr/lib/x86_64-linux-gnu/"
# a Go program, if there is one: GO_PROGRAM=, a static one that knows --version (docker, kubectl, gh)
if [ -n "${GO_PROGRAM:-}" ]; then
	cp -L "$GO_PROGRAM" "$root/test/go"
	runs=$((runs + 1))
fi
truncate -s 254M "$part"
mkfs.ext2 -q -F -b 4096 -E root_owner=0:0 -d "$root" "$part"
truncate -s 256M "$disk"
sgdisk -n 1:2048:+254M "$disk" > /dev/null
dd if="$part" of="$disk" bs=1M seek=1 conv=notrunc,sparse status=none
rm "$part"
cp --sparse=always "$img" "$copy"
mcopy -n -o -i "$copy"@@$esp ::/boot/limine/limine.conf build/linux-limine.conf
echo "    cmdline: testlate testonly=linux" >> build/linux-limine.conf
mcopy -o -i "$copy"@@$esp build/linux-limine.conf ::/boot/limine/limine.conf
timeout 400 qemu-system-x86_64 -M q35 -cpu qemu64,+smep,+smap,+rdrand -m 1G -bios "$ovmf" -display none -serial file:"$log" \
	-no-reboot -smp 4 -drive file="$copy",if=none,id=root,format=raw -device virtio-blk-pci,drive=root,disable-legacy=on,bootindex=0 \
	-drive file="$disk",if=none,id=linux,format=raw -device virtio-blk-pci,drive=linux,disable-legacy=on \
	-device isa-debug-exit,iobase=0xf4,iosize=0x04 || true
grep -a "linux\|test: [PF]" "$log" | cut -c1-300
grep -q "make test-late: passed" "$log" && [ "$(grep -c "PASS a Linux program" "$log")" = $runs ] || { echo "make test-linux: FAILED"; tail -25 "$log" | cut -c1-300; exit 1; }
echo "make test-linux: passed"
rm -f "$disk" "$copy"
