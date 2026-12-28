#!/bin/sh
# make test-swift-dev (M49b): VEL OS with a larger disk installs the package swift-dev with vpkg, makes an app with swiftapp, builds it, gets an
# error with its place in the file, and runs a program with a dependency from git.
# usage: swift-dev-test.sh <disk image> <OVMF.fd> <the package's directory> <the repository's key>
set -eu
img=$1 ovmf=$2 pkg=$3 key=$4 port=7966 mb=4096
dir=build/test-swift-dev.d work=build/test-swift-dev.img log=build/test-swift-dev.log
rm -rf "$dir"; mkdir -p "$dir"
qemu= ; trap '[ -z "$qemu" ] || kill $qemu 2> /dev/null; rm -f "$work" "$dir/root.img"' EXIT
fail() { echo "make test-swift-dev: FAILED ($1)"; tail -15 "$log" 2> /dev/null | cut -c1-200; exit 1; }
sh tools/repo.sh "$key" "$dir/repo" "$pkg" # http-test.sh gives it out

field() { sgdisk -i 2 "$img" | sed -n "s/^$1: '\{0,1\}\([^' ]*\).*/\1/p"; }
start=$(field 'First sector') size=$(field 'Partition size')
dd if="$img" of="$dir/root.img" bs=1M skip=$((start / 2048)) count=$((size / 2048)) conv=sparse status=none
truncate -s ${mb}M "$dir/root.img"
resize2fs -f "$dir/root.img" > "$dir/resize.log" 2>&1
ssh-keygen -q -t ed25519 -N '' -f "$dir/key"
echo "repo = http://10.0.2.100/test-swift-dev.d/repo" > "$dir/vpkg.conf"
echo "rm /etc/vsvc/ssh.off
write root/etc/vsvc/ssh.off /etc/vsvc/ssh
rm /etc/vpkg.conf
write $dir/vpkg.conf /etc/vpkg.conf
mkdir /home/user/.ssh
write $dir/key.pub /home/user/.ssh/authorized_keys
sif /home/user/.ssh uid 1000
sif /home/user/.ssh mode 040700
sif /home/user/.ssh/authorized_keys uid 1000
sif /home/user/.ssh/authorized_keys mode 0100600" > "$dir/commands"
debugfs -w -f "$dir/commands" "$dir/root.img" > /dev/null 2> "$dir/debugfs.log"
cp --sparse=always "$img" "$work"
truncate -s $((start * 512 + ((mb + 2) << 20))) "$work"
sgdisk -e -d 2 -n "2:$start:$((start + mb * 2048 - 1))" -t "2:$(field 'Partition GUID code')" -u "2:$(field 'Partition unique GUID')" \
	-c "2:$(field 'Partition name')" "$work" > "$dir/sgdisk.log"
dd if="$dir/root.img" of="$work" bs=1M seek=$((start / 2048)) conv=notrunc,sparse status=none
rm "$dir/root.img"

timeout 2400 qemu-system-x86_64 -M q35 -cpu qemu64,+smep,+smap,+rdrand,+ssse3 -m 3G -smp 4 -bios "$ovmf" -nodefaults -vga none \
	-device virtio-vga -display none -serial file:"$log" \
	-netdev "user,id=n0,hostfwd=tcp:127.0.0.1:$port-:22,guestfwd=tcp:10.0.2.100:80-cmd:sh tools/http-test.sh" \
	-device virtio-net-pci,netdev=n0,disable-legacy=on \
	-drive file="$work",if=none,id=boot,format=raw -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0 &
qemu=$!
opts="-F none -i $dir/key -o StrictHostKeyChecking=no -o UserKnownHostsFile=$dir/known -o IdentitiesOnly=yes -o ConnectTimeout=20 -o LogLevel=ERROR -o BatchMode=yes"
i=0; until timeout 30 ssh -n $opts -p $port user@127.0.0.1 id > "$dir/id" 2> /dev/null; do i=$((i + 1)); [ $i -lt 40 ] || fail "no SSH login"; sleep 2; done

timeout 2200 ssh $opts -p $port user@127.0.0.1 dash > "$dir/out" 2>&1 <<'END' || { cat "$dir/out"; fail "a command failed"; }
set -e
export HOME=/home/user
cd
echo user | sudo vpkg install swift-dev
swiftapp new Probe
cd Probe
swiftapp build
echo 'let wrong: Int = "text"' >> Sources/Probe/main.swift
if swiftapp build > errors 2>&1; then echo "a wrong program was built"; exit 1; fi
grep -m 1 'Sources/Probe/main.swift:[0-9]*:18: error:' errors
# a program without a window, with a package from git
cd
mkdir -p Dep/Sources/Dep Dep/Plugins/Nothing # the plugin is compiled for Linux and with Foundation
printf '// swift-tools-version:6.0\nimport PackageDescription\nlet package = Package(name: "Dep", products: [.library(name: "Dep", targets: ["Dep"]), .plugin(name: "Nothing", targets: ["Nothing"])], targets: [.target(name: "Dep"),\n    .plugin(name: "Nothing", capability: .command(intent: .custom(verb: "nothing", description: "Does nothing")))])\n' > Dep/Package.swift
echo 'public func join(_ words: [String]) -> String { words.joined(separator: "-") }' > Dep/Sources/Dep/Dep.swift
printf 'import Foundation\nimport PackagePlugin\n@main struct Nothing: CommandPlugin {\n    func performCommand(context: PluginContext, arguments: [String]) async throws {}\n}\n' > Dep/Plugins/Nothing/Nothing.swift
(cd Dep && git init -q && git add . && git -c user.name=test -c user.email=test@example.com commit -q -m first && git tag 1.0.0)
swiftapp new Tool
cd Tool
printf '// swift-tools-version:6.0\nimport PackageDescription\nlet package = Package(name: "Tool", dependencies: [.package(url: "file:///home/user/Dep", from: "1.0.0")],\n    targets: [.executableTarget(name: "Tool", dependencies: ["Dep"])])\n' > Package.swift
printf 'import Dep\nimport Foundation\nprint(join(["a", "package", "from", "git"]), CommandLine.arguments.dropFirst().joined(), String(format: "%%.2f", 1.5))\n' > Sources/Tool/main.swift
swiftapp run now
swiftapp install
ls "$HOME/Applications/Tool.app/bin/Tool" "$HOME/Applications/Tool.app/Info"
cd
echo user | sudo vpkg remove swift-dev
[ ! -e /compat/linux/opt ] && [ ! -e /usr/bin/swiftapp ] && echo "all of it is gone"
END
cat "$dir/out"
for want in '^Built Probe.app' 'main.swift:[0-9]*:18: error:' 'Compiling plugin Nothing' '^a-package-from-git now 1.50' 'Applications/Tool.app/bin/Tool' '^all of it is gone'; do
	grep -q "$want" "$dir/out" || fail "no $want"
done
grep -aE 'KERNEL PANIC|init killed' "$log" && fail "something died"
echo "make test-swift-dev: passed"
