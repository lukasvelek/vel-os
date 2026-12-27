#!/bin/sh
# make test-headless (M51a, M55d): a server with no screen, managed over SSH with OpenSSH's own clients from this machine:
# key login, scp, sftp, no passwords; vsvc restarts a killed service; the serial line has a login; and a kernel that died
# is reset by the watchdog. usage: headless-test.sh <disk image> <OVMF.fd>
set -eu
img=$1 ovmf=$2 port=7930
work=build/headless.img log=build/headless.log dir=build/headless.d
rm -rf "$dir"; mkdir -p "$dir"
qemu= ; trap '[ -z "$qemu" ] || kill $qemu 2> /dev/null; rm -f "$work"' EXIT
fail() { echo "make test-headless: FAILED ($1)"; tail -15 "$log" | cut -c1-200; exit 1; }
cp --sparse=always "$img" "$work"

# remote login on, and this machine's key let in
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
boot() { # extra QEMU arguments; serial on a socket, no display device of any kind
	rm -f "$log" "$dir/serial"
	timeout 300 qemu-system-x86_64 -M q35 -cpu qemu64,+smep,+smap,+rdrand -m 1G -smp 2 -bios "$ovmf" -nodefaults -vga none -display none \
		-chardev socket,id=s,path="$dir/serial",server=on,wait=off,logfile="$log" -serial chardev:s -device i6300esb \
		-netdev user,id=n0,hostfwd=tcp:127.0.0.1:$port-:22 -device virtio-net-pci,netdev=n0,disable-legacy=on \
		-drive file="$work",if=none,id=boot,format=raw -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0 "$@" &
	qemu=$!
}
opts="-F none -i $dir/key -o StrictHostKeyChecking=no -o UserKnownHostsFile=$dir/known -o IdentitiesOnly=yes -o ConnectTimeout=5 -o LogLevel=ERROR"
on() { timeout 30 ssh $opts -o BatchMode=yes -p $port user@127.0.0.1 "$@"; }
admin() { echo user | on sudo "$@" 2> /dev/null; } # the password of the test account, on sudo's stdin

boot
i=0; until on id > "$dir/id" 2> /dev/null; do i=$((i + 1)); [ $i -lt 40 ] || fail "no SSH login"; sleep 2; done
grep -q 'uid=1000' "$dir/id" || fail "logged in as someone else: $(cat "$dir/id")"
grep -q "no screen: the console is on the serial line" "$log" || fail "it found a screen"
echo "PASS ssh with a key"
on cat /etc/os-release | cmp - build/root/usr/lib/os-release || fail "/etc/os-release"
head -c 3000000 /dev/urandom > "$dir/a"
timeout 120 scp $opts -P $port "$dir/a" user@127.0.0.1:b && timeout 120 scp -O $opts -P $port user@127.0.0.1:b "$dir/c" && cmp "$dir/a" "$dir/c" || fail "scp"
echo "PASS scp, both ways and both protocols"
printf 'rename b d\nget d %s/e\nrm d\nls\n' "$dir" | timeout 120 sftp $opts -b - -P $port user@127.0.0.1 > /dev/null && cmp "$dir/a" "$dir/e" || fail "sftp"
echo "PASS sftp"
if timeout 30 ssh $opts -o PreferredAuthentications=password,keyboard-interactive -o BatchMode=yes -p $port user@127.0.0.1 id 2> "$dir/pw"; then fail "a password login got in"; fi
grep -q "Permission denied (publickey)" "$dir/pw" || fail "passwords are offered: $(cat "$dir/pw")"
echo "PASS only keys are offered"
pid=$(admin vsvc status | sed -n 's/^crashd .*pid \([0-9]*\).*/\1/p')
admin kill -9 "$pid" > /dev/null || true
sleep 4
now=$(admin vsvc status | sed -n 's/^crashd *running *pid \([0-9]*\).*/\1/p')
[ -n "$pid" ] && [ -n "$now" ] && [ "$now" != "$pid" ] || fail "crashd was $pid and is now '$now'"
echo "PASS a killed service is running again"
python3 - "$dir/serial" << 'END' || fail "no login on the serial line"
import socket, sys, time
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.settimeout(1); seen = b""
def wait(text, limit):
    global seen
    end = time.time() + limit
    while text not in seen and time.time() < end:
        try: seen += s.recv(4096)
        except TimeoutError: pass
    if text not in seen: sys.exit("no %r in %r" % (text, seen[-300:]))
    seen = b""
s.sendall(b"user\r"); wait(b"assword:", 10); s.sendall(b"user\r"); wait(b"$ ", 15)
s.sendall(b"id\r"); wait(b"uid=1000", 10)
END
echo "PASS a login on the serial line"
kill $qemu; wait $qemu 2> /dev/null || true

mcopy -n -o -i "$work"@@1048576 ::/boot/limine/limine.conf "$dir/limine.conf"
echo "    cmdline: hangtest" >> "$dir/limine.conf"
mcopy -o -i "$work"@@1048576 "$dir/limine.conf" ::/boot/limine/limine.conf
boot -no-reboot # a reset ends QEMU
i=0; while kill -0 $qemu 2> /dev/null; do i=$((i + 1)); [ $i -lt 120 ] || fail "the watchdog did not reset a dead kernel"; sleep 1; done
qemu=
grep -q "the watchdog must reset the machine" "$log" || fail "it ended before the kernel died"
echo "PASS the watchdog resets a dead kernel"
echo "make test-headless: passed"
rm -rf "$dir"
