# For the tests of big packages (test-swift-dev, test-chromium), which source it: a copy of the disk image with a larger root, SSH on, and
# a repository of the packages; QEMU started, and $opts and $port for ssh -> user. It sets $dir, $log, fail() and
# press(), which presses keys there, by QEMU's names for them.
# usage, with the arguments <disk image> <OVMF.fd> <the key of the repository> <directory of a package>...:
#   name=NAME mb=MEGABYTES port=PORT; . tools/package-vm.sh
img=$1 ovmf=$2 key=$3
shift 3
dir=build/test-$name.d work=build/test-$name.img log=build/test-$name.log
rm -rf "$dir"; mkdir -p "$dir"
qemu= ; trap '[ -z "$qemu" ] || kill $qemu 2> /dev/null; rm -f "$work" "$dir/root.img"' EXIT
fail() { echo "make test-$name: FAILED ($1)"; tail -15 "$log" 2> /dev/null | cut -c1-200; exit 1; }
sh tools/repo.sh "$key" "$dir/repo" "$@" # http-test.sh gives it out

field() { sgdisk -i 2 "$img" | sed -n "s/^$1: '\{0,1\}\([^' ]*\).*/\1/p"; }
start=$(field 'First sector') size=$(field 'Partition size')
dd if="$img" of="$dir/root.img" bs=1M skip=$((start / 2048)) count=$((size / 2048)) conv=sparse status=none
truncate -s ${mb}M "$dir/root.img"
resize2fs -f "$dir/root.img" > "$dir/resize.log" 2>&1
ssh-keygen -q -t ed25519 -N '' -f "$dir/key"
echo "repo = http://10.0.2.100/test-$name.d/repo" > "$dir/vpkg.conf"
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

mkfifo "$dir/monitor"
exec 3<> "$dir/monitor"
press() { for k; do echo "sendkey $k" >&3; sleep 0.3; done; }
timeout 2400 qemu-system-x86_64 -M q35 -cpu qemu64,+smep,+smap,+rdrand,+ssse3 -m 3G -smp 4 -bios "$ovmf" -nodefaults -vga none \
	-device virtio-vga -display none -serial file:"$log" -monitor stdio \
	-netdev "user,id=n0,hostfwd=tcp:127.0.0.1:$port-:22,guestfwd=tcp:10.0.2.100:80-cmd:sh tools/http-test.sh" \
	-device virtio-net-pci,netdev=n0,disable-legacy=on \
	-drive file="$work",if=none,id=boot,format=raw -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0 < "$dir/monitor" > "$dir/monitor.log" &
qemu=$!
opts="-F none -i $dir/key -o StrictHostKeyChecking=no -o UserKnownHostsFile=$dir/known -o IdentitiesOnly=yes -o ConnectTimeout=20 -o LogLevel=ERROR -o BatchMode=yes"
i=0; until timeout 30 ssh -n $opts -p $port user@127.0.0.1 id > "$dir/id" 2> /dev/null; do i=$((i + 1)); [ $i -lt 40 ] || fail "no SSH login"; sleep 2; done

