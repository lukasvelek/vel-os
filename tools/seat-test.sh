#!/bin/sh
# make test-seat (M55a): fast user switching at the machine's own screen (tools/seat-test.py). Its pictures of the screen
# stay in build/seat.d. usage: seat-test.sh <disk image> <OVMF.fd>
set -eu
img=$1 ovmf=$2 port=7945
work=build/seat.img log=build/seat.log dir=build/seat.d qmp=/tmp/velos-seat-$(id -u).sock
rm -rf "$dir"; mkdir -p "$dir"
qemu= ; trap '[ -z "$qemu" ] || kill $qemu 2> /dev/null; rm -f "$work" "$qmp"' EXIT
fail() { echo "make test-seat: FAILED ($1)"; tail -15 "$log" | cut -c1-200; exit 1; }
cp --sparse=always "$img" "$work"
ssh-keygen -q -t ed25519 -N '' -f "$dir/key"
sed -n 's/^user:\([^:]*\):1000:1000:.*/anna:\1:1001:1001:anna:\/home\/anna:\/bin\/dash/p' root/etc/passwd | cat root/etc/passwd - > "$dir/passwd"
sed -n 's/^user:/anna:/p' root/etc/shadow | cat root/etc/shadow - > "$dir/shadow"
echo 'anna:x:1001:' | cat root/etc/group - > "$dir/group"
echo term > "$dir/autostart" # Open at login: the checks type into a terminal
start=$(sgdisk -i 2 "$work" | sed -n 's/^First sector: \([0-9]*\).*/\1/p')
debugfs -w "$work?offset=$((start * 512))" > /dev/null 2> "$dir/debugfs.log" << END
rm /etc/passwd
write $dir/passwd /etc/passwd
sif /etc/passwd mode 0100644
rm /etc/shadow
write $dir/shadow /etc/shadow
sif /etc/shadow mode 0100600
rm /etc/group
write $dir/group /etc/group
sif /etc/group mode 0100644
sif /etc/passwd uid 0
sif /etc/shadow uid 0
sif /etc/group uid 0
rm /etc/vsvc/ssh.off
write root/etc/vsvc/ssh.off /etc/vsvc/ssh
mkdir /home/anna
sif /home/anna uid 1001
sif /home/anna gid 1001
mkdir /home/anna/.config
sif /home/anna/.config uid 1001
sif /home/anna/.config gid 1001
write $dir/autostart /home/anna/.config/autostart
mkdir /home/user/.config
sif /home/user/.config uid 1000
sif /home/user/.config gid 1000
write $dir/autostart /home/user/.config/autostart
mkdir /home/user/.ssh
write $dir/key.pub /home/user/.ssh/authorized_keys
sif /home/user/.ssh uid 1000
sif /home/user/.ssh mode 040700
sif /home/user/.ssh/authorized_keys uid 1000
sif /home/user/.ssh/authorized_keys mode 0100600
END
timeout 400 qemu-system-x86_64 -M q35 -cpu qemu64,+smep,+smap,+rdrand -m 1536M -smp 4 -bios "$ovmf" -nodefaults -vga none \
	-device virtio-vga -display none -serial file:"$log" -qmp unix:"$qmp",server=on,wait=off \
	-netdev user,id=n0,hostfwd=tcp:127.0.0.1:$port-:22 -device virtio-net-pci,netdev=n0,disable-legacy=on \
	-drive file="$work",if=none,id=boot,format=raw -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0 &
qemu=$!
opts="-F none -i $dir/key -o StrictHostKeyChecking=no -o UserKnownHostsFile=$dir/known -o IdentitiesOnly=yes -o ConnectTimeout=20 -o LogLevel=ERROR -o BatchMode=yes"
i=0; until timeout 30 ssh $opts -p $port user@127.0.0.1 id > "$dir/id" 2> /dev/null; do i=$((i + 1)); [ $i -lt 40 ] || fail "no SSH login"; sleep 2; done
python3 tools/seat-test.py "$qmp" "$dir" ssh $opts -p $port user@127.0.0.1 || fail "see above"
grep -aE 'KERNEL PANIC|wm killed|init killed' "$log" && fail "something died"
echo "make test-seat: passed"
