#!/bin/sh
# make test-ps2: the PS/2 mouse and keyboard of a machine without USB, with keys and movements from the moment it starts
# (tools/ps2-test.py). usage: ps2-test.sh <disk image> <OVMF.fd>
set -eu
img=$1 ovmf=$2 port=7950
work=build/ps2.img log=build/ps2.log dir=build/ps2.d qmp=/tmp/velos-ps2-$(id -u).sock
rm -rf "$dir"; mkdir -p "$dir"
qemu= ; trap '[ -z "$qemu" ] || kill $qemu 2> /dev/null; rm -f "$work" "$qmp"' EXIT
fail() { echo "make test-ps2: FAILED ($1)"; tail -15 "$log" | cut -c1-200; exit 1; }
cp --sparse=always "$img" "$work"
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
# no screen, so that no wm reads /dev/input; two cpus, so that the two interrupts go to different ones
timeout 300 qemu-system-x86_64 -M q35 -cpu qemu64,+smep,+smap,+rdrand -m 1G -smp 2 -bios "$ovmf" -nodefaults -vga none -display none \
	-serial file:"$log" -qmp unix:"$qmp",server=on,wait=off \
	-netdev user,id=n0,hostfwd=tcp:127.0.0.1:$port-:22 -device virtio-net-pci,netdev=n0,disable-legacy=on \
	-drive file="$work",if=none,id=boot,format=raw -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0 &
qemu=$!
opts="-F none -i $dir/key -o StrictHostKeyChecking=no -o UserKnownHostsFile=$dir/known -o IdentitiesOnly=yes -o ConnectTimeout=5 -o LogLevel=ERROR -o BatchMode=yes"
python3 tools/ps2-test.py "$qmp" "$log" ssh $opts -p $port user@127.0.0.1 || fail "see above"
grep -q "KERNEL PANIC" "$log" && fail "a panic"
echo "make test-ps2: passed"
