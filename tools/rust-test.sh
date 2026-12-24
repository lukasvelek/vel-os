#!/bin/sh
# make test-rust (M35b): the rust port is too big for the image, so its files are put on a copy with a larger root
# partition; then rustc compiles a program on VEL OS, and cargo a crate with a dependency.
# usage: rust-test.sh <disk image> <OVMF.fd> <the rust port's root>
set -eu
img=$1 ovmf=$2 port=7962
root=$(cd "$3" && pwd)
dir=build/test-rust.d work=build/test-rust.img log=build/test-rust.log
rm -rf "$dir"; mkdir -p "$dir"
qemu= ; trap '[ -z "$qemu" ] || kill $qemu 2> /dev/null; rm -f "$work" "$dir/root.img"' EXIT
fail() { echo "make test-rust: FAILED ($1)"; tail -15 "$log" 2> /dev/null | cut -c1-200; exit 1; }

start=$(sgdisk -i 2 "$img" | sed -n 's/^First sector: \([0-9]*\).*/\1/p')
size=$(sgdisk -i 2 "$img" | sed -n 's/^Partition size: \([0-9]*\).*/\1/p')
dd if="$img" of="$dir/root.img" bs=1M skip=$((start / 2048)) count=$((size / 2048)) conv=sparse status=none
truncate -s 3G "$dir/root.img"
resize2fs -f "$dir/root.img" > "$dir/resize.log" 2>&1
ssh-keygen -q -t ed25519 -N '' -f "$dir/key"
{
	(cd "$root" && find . -mindepth 1 -type d | sort) | sed 's|^\.|mkdir |; s|mkdir /|mkdir /|'
	(cd "$root" && find . -type f) | sed "s|^\.\(.*\)|write \"$root\1\" \"\1\"|"
	(cd "$root" && find . -type f -path './usr/bin/*') | sed 's|^\.\(.*\)|sif "\1" mode 0100755|'
	(cd "$root" && find . -type l -printf '%p %l\n') | sed 's|^\.\([^ ]*\) \(.*\)|symlink \1 \2|'
	echo "rm /etc/vsvc/ssh.off
write root/etc/vsvc/ssh.off /etc/vsvc/ssh
mkdir /home/user/.ssh
write $dir/key.pub /home/user/.ssh/authorized_keys
sif /home/user/.ssh uid 1000
sif /home/user/.ssh mode 040700
sif /home/user/.ssh/authorized_keys uid 1000
sif /home/user/.ssh/authorized_keys mode 0100600"
} > "$dir/commands"
debugfs -w -f "$dir/commands" "$dir/root.img" > /dev/null 2> "$dir/debugfs.log"

cp --sparse=always "$img" "$work"
truncate -s $((start * 512 + (3 << 30) + (2 << 20))) "$work"
type=$(sgdisk -i 2 "$work" | sed -n 's/^Partition GUID code: \([^ ]*\).*/\1/p')
guid=$(sgdisk -i 2 "$work" | sed -n 's/^Partition unique GUID: //p')
name=$(sgdisk -i 2 "$work" | sed -n "s/^Partition name: '\(.*\)'/\1/p")
sgdisk -e -d 2 -n "2:$start:$((start + (3 << 21) - 1))" -t "2:$type" -u "2:$guid" -c "2:$name" "$work" > "$dir/sgdisk.log"
dd if="$dir/root.img" of="$work" bs=1M seek=$((start / 2048)) conv=notrunc,sparse status=none

timeout 1500 qemu-system-x86_64 -M q35 -cpu qemu64,+smep,+smap,+rdrand -m 4G -smp 4 -bios "$ovmf" -nodefaults -vga none \
	-device virtio-vga -display none -serial file:"$log" \
	-netdev user,id=n0,hostfwd=tcp:127.0.0.1:$port-:22 -device virtio-net-pci,netdev=n0,disable-legacy=on \
	-drive file="$work",if=none,id=boot,format=raw -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0 &
qemu=$!
opts="-F none -i $dir/key -o StrictHostKeyChecking=no -o UserKnownHostsFile=$dir/known -o IdentitiesOnly=yes -o ConnectTimeout=20 -o LogLevel=ERROR -o BatchMode=yes"
i=0; until timeout 30 ssh $opts -p $port user@127.0.0.1 id > "$dir/id" 2> /dev/null; do i=$((i + 1)); [ $i -lt 40 ] || fail "no SSH login"; sleep 2; done

timeout 1300 ssh $opts -p $port user@127.0.0.1 dash > "$dir/out" 2>&1 <<'END' || { cat "$dir/out"; fail "a command failed"; }
set -e
export HOME=/home/user
rustc --version; cargo --version
mkdir -p rust/dep/src rust/app/src && cd rust
echo 'fn main() { let v: Vec<u32> = (1..=4).map(|n| n * n).collect(); println!("squares {v:?}"); }' > one.rs
rustc one.rs && ./one
printf '[package]\nname = "dep"\nversion = "0.1.0"\nedition = "2021"\n' > dep/Cargo.toml
echo 'pub fn join(words: &[&str]) -> String { words.join("-") }' > dep/src/lib.rs
printf '[package]\nname = "app"\nversion = "0.1.0"\nedition = "2021"\n[dependencies]\ndep = { path = "../dep" }\n' > app/Cargo.toml
cat > app/src/main.rs <<'RS'
fn main() {
    let t = std::thread::spawn(|| dep::join(&["a", "crate", "with", "a", "dependency"]));
    println!("{}", t.join().unwrap());
    println!("caught {}", std::panic::catch_unwind(|| panic!("on purpose")).is_err());
}
RS
cd app && cargo run --offline --release
END
cat "$dir/out"
grep -q 'squares \[1, 4, 9, 16\]' "$dir/out" && grep -q 'a-crate-with-a-dependency' "$dir/out" && grep -q 'caught true' "$dir/out" || fail "wrong output"
grep -aE 'KERNEL PANIC|init killed' "$log" && fail "something died"
echo "make test-rust: passed"
