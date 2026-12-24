#!/bin/sh
# make test-gpu (M40a): puts the mesa port on a disk copy, starts VEL OS on QEMU's virtio-gpu with 3D (virglrenderer, on whatever
# OpenGL the build host has; SDL's off-screen display, so no window opens), and runs tools/gpu-test.c and gears there: on the
# host's GPU, and on llvmpipe. usage: gpu-test.sh <disk image> <OVMF.fd> <the mesa port's /usr> <gpu-test>
set -eu
img=$1 ovmf=$2 port=7967
mesa=$3 program=$4
dir=build/test-gpu.d work=build/test-gpu.img log=build/test-gpu.log
rm -rf "$dir"; mkdir -p "$dir"
qemu= ; trap '[ -z "$qemu" ] || kill $qemu 2> /dev/null; rm -f "$work"' EXIT
fail() { echo "make test-gpu: FAILED ($1)"; tail -15 "$log" 2> /dev/null | cut -c1-200; exit 1; }

for f in lib/libEGL.so.1.0.0 lib/libGLESv2.so.2.0.0 lib/libgallium-25.2.5.so bin/gears; do [ -e "$mesa/$f" ] || fail "no $f"; done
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
rm /bin/greeter
rm /bin/welcome
write $mesa/lib/libEGL.so.1.0.0 /usr/lib/libEGL.so.1
write $mesa/lib/libGLESv2.so.2.0.0 /usr/lib/libGLESv2.so.2
write $mesa/lib/libgallium-25.2.5.so /usr/lib/libgallium-25.2.5.so
write $mesa/bin/gears /usr/bin/gears
write $program /usr/bin/gpu-test
sif /usr/bin/gears mode 0100755
sif /usr/bin/gpu-test mode 0100755" > "$dir/commands"
debugfs -w -f "$dir/commands" "$work?offset=$((start * 512))" > /dev/null 2> "$dir/debugfs.log"

SDL_VIDEODRIVER=offscreen timeout 300 qemu-system-x86_64 -M q35 -cpu qemu64,+smep,+smap,+rdrand -m 2G -smp 4 -bios "$ovmf" -nodefaults -vga none \
	-device virtio-vga-gl -display sdl,gl=on -serial file:"$log" \
	-netdev "user,id=n0,hostfwd=tcp:127.0.0.1:$port-:22" \
	-device virtio-net-pci,netdev=n0,disable-legacy=on \
	-drive file="$work",if=none,id=boot,format=raw -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0 &
qemu=$!
opts="-F none -i $dir/key -o StrictHostKeyChecking=no -o UserKnownHostsFile=$dir/known -o IdentitiesOnly=yes -o ConnectTimeout=20 -o LogLevel=ERROR -o BatchMode=yes"
i=0; until timeout 30 ssh $opts -p $port user@127.0.0.1 id > "$dir/id" 2> /dev/null; do i=$((i + 1)); [ $i -lt 40 ] || fail "no SSH login"; sleep 2; done
run() { timeout 90 ssh $opts -p $port user@127.0.0.1 "$1" >> "$dir/out" 2>&1 || { cat "$dir/out"; fail "$1"; }; }
run gpu-test
run "echo user | sudo wm gears --test 8"
run "echo user | sudo env LIBGL_ALWAYS_SOFTWARE=1 wm gears --test 8"
cat "$dir/out"
grep -q '^gpu: ok' "$dir/out" && grep -q 'gears: virgl' "$dir/out" && grep -q 'gears: llvmpipe' "$dir/out" && [ "$(grep -c '^gears: ok' "$dir/out")" = 2 ] || fail "wrong output"
sed -n 's/^gears: \([0-9]*\)\.[0-9]* frames.*/\1/p' "$dir/out" | { read -r gpu; read -r cpu; [ "$gpu" -gt "$cpu" ]; } || fail "the GPU is no faster than llvmpipe"
grep -aE 'KERNEL PANIC|init killed' "$log" && fail "something died"
echo "make test-gpu: passed"
