#!/bin/sh
# make test-cluster (M57a): five virtual machines on one network. The first gives 100 jobs to four of them, one of which is
# then switched off in the middle of more; the fifth never let it in. /bin/test's group test_cluster is the other half.
# usage: cluster-test.sh <image> <OVMF.fd>
set -eu
img=$1 ovmf=$2 t=build/cluster esp=1048576
mcopy -n -o -i "$img"@@$esp ::/boot/limine/limine.conf $t.conf
port=$((20000 + $$ % 20000)) pids=
trap 'kill $pids 2>/dev/null || true' EXIT
trap "exit 1" INT TERM
for i in 1 2 3 4 5; do
	cp --sparse=always "$img" $t$i.img
	{ cat $t.conf; echo "    cmdline: testlate testonly=cluster cluster=$i"; } > $t$i.conf
	mcopy -o -i $t$i.img@@$esp $t$i.conf ::/boot/limine/limine.conf
	rm -f $t$i.log
	timeout 900 qemu-system-x86_64 -M q35 -cpu qemu64,+smep,+smap,+rdrand,+ssse3 -m 1G -smp 2 -bios "$ovmf" -display none -serial file:$t$i.log -no-reboot \
		-netdev socket,id=n0,mcast=230.0.0.1:$port,localaddr=127.0.0.1 -device virtio-net-pci,netdev=n0,disable-legacy=on,mac=52:54:00:07:00:0$i \
		-drive file=$t$i.img,if=none,id=root,format=raw -device virtio-blk-pci,drive=root,disable-legacy=on,bootindex=0 \
		-device isa-debug-exit,iobase=0xf4,iosize=0x04 &
	pids="$pids $!"
	eval "p$i=$!"
done
while kill -0 "$p1" 2>/dev/null && ! grep -aq "cluster: pull node3" ${t}1.log; do sleep 1; done
sleep 6
kill "$p3" 2>/dev/null || true
for p in $p1 $p2 $p4 $p5; do wait "$p" || true; done
grep -a "test: cluster\|test: FAIL\|node[1-5] " ${t}1.log | cut -c1-200
bad=0
for i in 1 2 4 5; do grep -aq "make test-late: passed" $t$i.log || { echo "machine $i: $(tail -3 $t$i.log | cut -c1-200)"; bad=1; }; done
rm -f $t?.img $t?.conf $t.conf
[ $bad = 0 ] || { echo "make test-cluster: FAILED"; exit 1; }
echo "make test-cluster: passed"
