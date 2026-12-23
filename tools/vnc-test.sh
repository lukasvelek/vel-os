#!/bin/sh
# make test-vnc (M55b): the desktop over VNC through an SSH tunnel, on a machine without a display device: the login
# screen, a session that survives its connection, typing, the clipboard, resizing (tools/vnc-test.py). Its pictures of
# the desktop stay in build/vnc.d. usage: vnc-test.sh <disk image> <OVMF.fd>
set -eu
img=$1 ovmf=$2 port=7940 vnc=7941
work=build/vnc.img log=build/vnc.log dir=build/vnc.d
rm -rf "$dir"; mkdir -p "$dir"
qemu= tunnel= ; trap 'kill $tunnel $qemu 2> /dev/null || true; rm -f "$work"' EXIT
fail() { echo "make test-vnc: FAILED ($1)"; tail -15 "$log" | cut -c1-200; exit 1; }
cp --sparse=always "$img" "$work"
ssh-keygen -q -t ed25519 -N '' -f "$dir/key"
start=$(sgdisk -i 2 "$work" | sed -n 's/^First sector: \([0-9]*\).*/\1/p')
debugfs -w "$work?offset=$((start * 512))" > /dev/null 2> "$dir/debugfs.log" << END
rm /etc/vsvc/ssh.off
write root/etc/vsvc/ssh.off /etc/vsvc/ssh
rm /etc/vsvc/vnc.off
write root/etc/vsvc/vnc.off /etc/vsvc/vnc
mkdir /home/user/.ssh
write $dir/key.pub /home/user/.ssh/authorized_keys
sif /home/user/.ssh uid 1000
sif /home/user/.ssh mode 040700
sif /home/user/.ssh/authorized_keys uid 1000
sif /home/user/.ssh/authorized_keys mode 0100600
END
timeout 400 qemu-system-x86_64 -M q35 -cpu qemu64,+smep,+smap,+rdrand -m 1G -smp 4 -bios "$ovmf" -nodefaults -vga none -display none \
	-serial file:"$log" -netdev user,id=n0,hostfwd=tcp:127.0.0.1:$port-:22 -device virtio-net-pci,netdev=n0,disable-legacy=on \
	-drive file="$work",if=none,id=boot,format=raw -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0 &
qemu=$!
opts="-F none -i $dir/key -o StrictHostKeyChecking=no -o UserKnownHostsFile=$dir/known -o IdentitiesOnly=yes -o ConnectTimeout=20 -o LogLevel=ERROR -o BatchMode=yes"
i=0; until timeout 30 ssh $opts -p $port user@127.0.0.1 id > "$dir/id" 2> /dev/null; do i=$((i + 1)); [ $i -lt 40 ] || fail "no SSH login"; sleep 2; done
ssh $opts -N -L 127.0.0.1:$vnc:127.0.0.1:5900 -p $port user@127.0.0.1 & tunnel=$!
sleep 2
python3 tools/vnc-test.py $vnc "$dir" ssh $opts -p $port user@127.0.0.1 || fail "see above"
grep -aE 'KERNEL PANIC|vncd killed|wm killed' "$log" && fail "something died"
echo "make test-vnc: passed"
