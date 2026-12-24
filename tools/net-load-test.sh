#!/bin/sh
# make test-net-load (M51b): how fast VEL OS's network is and how many connections it holds, over a tap in a network
# namespace of its own (no root needed: unshare -r). usage: net-load-test.sh <image> <OVMF.fd>; CONNECTIONS=10000, ACCEL=tcg|kvm
set -eu
if [ "${3:-}" != inside ]; then exec unshare -rn sh "$0" "$1" "$2" inside; fi
img=$1 ovmf=$2 esp=1048576 t=build/net-load${KERNEL:+-other} copy=$t.img log=$t.log # KERNEL=another one to compare
ip link set lo up
ip tuntap add t0 mode tap
ip addr add 10.9.0.1/24 dev t0
ip link set t0 up
rm -f "$log"
cp --sparse=always "$img" "$copy"
mcopy -n -o -i "$copy"@@$esp ::/boot/limine/limine.conf $t.conf
[ -z "${KERNEL:-}" ] || mcopy -o -i "$copy"@@$esp "$KERNEL" ::/boot/kernel
echo "    cmdline: testlate testonly=net_load netload${PROFILE:+=profile}" >> $t.conf
mcopy -o -i "$copy"@@$esp $t.conf ::/boot/limine/limine.conf
touch "$log"
timeout 400 qemu-system-x86_64 -M q35 -accel "${ACCEL:-tcg}" -cpu qemu64,+smep,+smap,+rdrand,+ssse3 -m 2G -bios "$ovmf" -display none -serial file:"$log" \
	-no-reboot -smp 4 -netdev tap,id=n0,ifname=t0,script=no,downscript=no -device virtio-net-pci,netdev=n0,disable-legacy=on \
	-drive file="$copy",if=none,id=root,format=raw -device virtio-blk-pci,drive=root,disable-legacy=on,bootindex=0 \
	-device isa-debug-exit,iobase=0xf4,iosize=0x04 &
qemu=$!
ok=1
python3 -I tools/net-load.py "${CONNECTIONS:-10000}" "$log" || { ok=0; kill $qemu; }
wait $qemu || true
sed -n '/netload: ready/,$p' "$log" | grep -av "test: PASS" | head -60 # PROFILE=1: with where the kernel spent its time
rm -f "$copy"
[ $ok = 1 ] && grep -q "make test-late: passed" "$log" || { echo "make test-net-load: FAILED"; exit 1; }
echo "make test-net-load: passed"
