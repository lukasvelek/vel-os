#!/bin/sh
# make test-mirror (M51c): a server keeps its files on two mirrored disks, one of which is pulled while it writes; then the
# power goes, the machine starts with the other disk alone, and the pulled one comes back old and gets a new copy.
# usage: mirror-test.sh <disk image> <OVMF.fd>
set -eu
img=$1 ovmf=$2 port=7948
work=build/mirror.img log=build/mirror.log dir=build/mirror.d
rm -rf "$dir"; mkdir -p "$dir"
qemu= ; trap '[ -z "$qemu" ] || kill $qemu 2> /dev/null; rm -f "$work" "$dir"/*.img' EXIT
fail() { echo "make test-mirror: FAILED ($1)"; grep -a 'md0\|mirror\|block:' "$log" | tail -15 | cut -c1-200; exit 1; }
cp --sparse=always "$img" "$work"
truncate -s 200M "$dir/one.img"; truncate -s 210M "$dir/two.img"
ssh-keygen -q -t ed25519 -N '' -f "$dir/key"
start=$(sgdisk -i 2 "$work" | sed -n 's/^First sector: \([0-9]*\).*/\1/p')
debugfs -w "$work?offset=$((start * 512))" > /dev/null 2> "$dir/debugfs.log" << END
rm /etc/vsvc/ssh.off
write root/etc/vsvc/ssh.off /etc/vsvc/ssh
mkdir /home/user/.ssh
write $dir/key.pub /home/user/.ssh/authorized_keys
sif /home/user/.ssh uid 1000
sif /home/user/.ssh mode 040700
sif /home/user/.ssh/authorized_keys uid 1000
sif /home/user/.ssh/authorized_keys mode 0100600
END
boot() {
	rm -f "$dir/monitor"
	timeout 200 qemu-system-x86_64 -M q35 -cpu qemu64,+smep,+smap,+rdrand -m 1G -smp 2 -bios "$ovmf" -nodefaults -vga none -display none \
		-serial file:"$log" -monitor unix:"$dir/monitor",server=on,wait=off \
		-netdev user,id=n0,hostfwd=tcp:127.0.0.1:$port-:22 -device virtio-net-pci,netdev=n0,disable-legacy=on \
		-drive file="$work",if=none,id=boot,format=raw -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0 "$@" &
	qemu=$!
	i=0; until on true 2> /dev/null; do i=$((i + 1)); [ $i -lt 40 ] || fail "no SSH login"; sleep 1; done
}
one="-drive file=$dir/one.img,if=none,id=one,format=raw -device virtio-blk-pci,drive=one,disable-legacy=on"
two="-drive file=$dir/two.img,if=none,id=two,format=raw -device nvme,drive=two,serial=two"
opts="-F none -i $dir/key -o StrictHostKeyChecking=no -o UserKnownHostsFile=$dir/known -o IdentitiesOnly=yes -o ConnectTimeout=5 -o LogLevel=ERROR -o BatchMode=yes"
on() { timeout 120 ssh $opts -p $port user@127.0.0.1 "$@"; }
root() { printf 'cat > /tmp/s << "END"\n%s\nEND\necho user | sudo dash /tmp/s 2>&1\n' "$1" | on dash; } # with the test account's password
power_cut() { kill -9 $(pgrep -P $qemu) 2> /dev/null || true; wait $qemu 2> /dev/null || true; }

boot $one $two
root 'set -e; mirror create vdb nvme0n1 --yes; mkfs.ext4 -q /dev/md0; mkdir /tmp/m; mount /dev/md0 /tmp/m; i=0; while mirror | grep copying; do sleep 1; done; mirror' > "$dir/create" || fail "create: $(cat "$dir/create")"
grep -q 'vdb: good, nvme0n1: good' "$dir/create" || fail "$(cat "$dir/create")"
echo "PASS two disks are one"
root 'cd /tmp/m; i=0; while test $i -lt 12; do cp /bin/vsvc f$i; echo $i >> list; sync; i=$((i+1)); sleep 0.1; done; sha256sum f* | sort > sums; sync; mirror; echo written' > "$dir/writing" &
writer=$!
sleep 8
python3 -c 'import socket, sys, time
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall(b"drive_del two\n"); time.sleep(1)' "$dir/monitor"
wait $writer || true
grep -q written "$dir/writing" && grep -q 'vdb: good, nvme0n1: failed' "$dir/writing" || fail "writing: $(cat "$dir/writing")"
echo "PASS one is pulled while it writes, and it goes on"
power_cut
boot $one
root 'set -e; mirror || true; mkdir /tmp/m; mount /dev/md0 /tmp/m; cd /tmp/m; sha256sum -c sums > /dev/null; wc -l < list; echo alone > alone; sync' > "$dir/alone" || fail "alone: $(cat "$dir/alone")"
grep -q 'missing' "$dir/alone" && grep -q '^12' "$dir/alone" || fail "$(cat "$dir/alone")"
echo "PASS after a power cut the other one has everything, alone"
power_cut
boot $one $two
root 'set -e; while mirror | grep copying; do sleep 1; done; mirror; mirror remove md0 vdb; mkdir /tmp/m; mount /dev/md0 /tmp/m; cd /tmp/m; sha256sum -c sums > /dev/null; cat alone' > "$dir/back" || fail "back: $(cat "$dir/back")"
grep -q 'vdb: good, nvme0n1: good\|nvme0n1: good, vdb: good' "$dir/back" && grep -q '^alone' "$dir/back" || fail "$(cat "$dir/back")"
grep -aq 'copying from one to the other' "$log" || fail "the old disk was believed"
echo "PASS the pulled one is back, gets a copy, and has everything too"
grep -aq 'KERNEL PANIC' "$log" && fail "a panic"
echo "make test-mirror: passed"
