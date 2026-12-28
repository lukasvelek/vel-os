#!/bin/sh
# make test-swift (M49a): builds the package tools/swift-test here with the Swift SDK of the swift port, and runs it on VEL OS.
# So the Swift calculator (user/swift, M49b), from its port's package, which checks its arithmetic.
# usage: swift-test.sh <disk image> <OVMF.fd> <the swift port's build directory> <the calculator's package directory>
set -eu
img=$1 ovmf=$2 port=7964
swift=$(cd "$3" && pwd) calculator=$4
dir=build/test-swift.d work=build/test-swift.img log=build/test-swift.log
rm -rf "$dir"; mkdir -p "$dir"
qemu= ; trap '[ -z "$qemu" ] || kill $qemu 2> /dev/null; rm -f "$work"' EXIT
fail() { echo "make test-swift: FAILED ($1)"; tail -15 "$log" 2> /dev/null | cut -c1-200; exit 1; }

build() { # PACKAGE SCRATCH
	"$swift/tool/usr/bin/swift" build --package-path "$1" --scratch-path "$dir/$2" --swift-sdks-path "$swift/sdk" \
		--swift-sdk velos -c release > "$dir/$2.log" 2>&1 || { grep -A3 error: "$dir/$2.log" | head -40; fail "swift build $1"; }
}
build tools/swift-test swiftpm

cp --sparse=always "$img" "$work"
start=$(sgdisk -i 2 "$img" | sed -n 's/^First sector: \([0-9]*\).*/\1/p')
ssh-keygen -q -t ed25519 -N '' -f "$dir/key"
echo "rm /etc/vsvc/ssh.off
write root/etc/vsvc/ssh.off /etc/vsvc/ssh
mkdir /home/user/.ssh
write $dir/key.pub /home/user/.ssh/authorized_keys
sif /home/user/.ssh uid 1000
sif /home/user/.ssh mode 040700
sif /home/user/.ssh/authorized_keys uid 1000
sif /home/user/.ssh/authorized_keys mode 0100600
rm /etc/ssl/certs/ca-certificates.crt
write tools/tls-test/ca.pem /etc/ssl/certs/ca-certificates.crt" > "$dir/commands"
# URLSession trusts what the system trusts: here the authority that signed https-test.py's certificate
debugfs -w -f "$dir/commands" "$work?offset=$((start * 512))" > /dev/null 2> "$dir/debugfs.log"

timeout 300 qemu-system-x86_64 -M q35 -cpu qemu64,+smep,+smap,+rdrand -m 2G -smp 4 -bios "$ovmf" -nodefaults -vga none \
	-device virtio-vga -display none -serial file:"$log" \
	-netdev "user,id=n0,hostfwd=tcp:127.0.0.1:$port-:22,guestfwd=tcp:10.0.2.100:443-cmd:python3 tools/https-test.py" \
	-device virtio-net-pci,netdev=n0,disable-legacy=on \
	-drive file="$work",if=none,id=boot,format=raw -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0 &
qemu=$!
opts="-F none -i $dir/key -o StrictHostKeyChecking=no -o UserKnownHostsFile=$dir/known -o IdentitiesOnly=yes -o ConnectTimeout=20 -o LogLevel=ERROR -o BatchMode=yes"
i=0; until timeout 30 ssh $opts -p $port user@127.0.0.1 id > "$dir/id" 2> /dev/null; do i=$((i + 1)); [ $i -lt 40 ] || fail "no SSH login"; sleep 2; done
timeout 120 ssh $opts -p $port user@127.0.0.1 "cat > /tmp/app && chmod +x /tmp/app && /tmp/app arg" \
	< "$dir/swiftpm/release/app" > "$dir/out" 2>&1 || { cat "$dir/out"; fail "the program failed"; }
timeout 60 ssh $opts -p $port user@127.0.0.1 "mkdir /tmp/calculator && cd /tmp/calculator && gzip -d | tar -xf - && Applications/SwiftCalculator.app/bin/Calculator --selftest" \
	< "$(ls "$calculator"/*.vpkg)" >> "$dir/out" 2>&1 || { cat "$dir/out"; fail "the calculator"; }
cat "$dir/out"
grep -q '^swift: ok' "$dir/out" && grep -q '^calculator: ok' "$dir/out" || fail "wrong output"
grep -aE 'KERNEL PANIC|init killed' "$log" && fail "something died"
echo "make test-swift: passed"
