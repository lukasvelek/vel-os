#!/bin/sh
# make test-install (M61a): installs from ISOs with an answer file, with nobody there; Linux's tools check the disks and the
# installed systems pass a few groups of the test suite. Two at once: "erase" takes an empty disk, breaks the system on
# it and repairs it from its recovery system; "beside" goes next to another system, encrypted.
# "net" (make test-install-net) installs from the small ISO and build/repo, over a connection that breaks; tries to without
# a network, which must change nothing; and repairs that system without one, which must keep its packages.
# usage: install-test.sh <image> <OVMF directory> <limine> [erase | beside | net]
set -eu
img=$1 ovmf=$2 limine=$3 what=${4:-}
if [ -z "$what" ]; then
	sh "$0" "$img" "$ovmf" "$limine" erase & a=$!
	sh "$0" "$img" "$ovmf" "$limine" beside & b=$!
	r=0; wait $a || r=1; wait $b || r=1
	[ $r = 0 ] && echo "make test-install: passed"
	exit $r
fi
t=build/install-$what disk=$t.img log=$t.log vars=$t-vars.fd part=$t-part.img
fail() { echo "make test-install: FAILED ($what: $1)"; tail -15 "$log" | cut -c1-300; exit 1; }
[ -f "$ovmf/OVMF_CODE_4M.fd" ] && cp "$ovmf/OVMF_VARS_4M.fd" "$vars" # the firmware's variables: they stay between the boots
boot() { # seconds, what to wait for and type, then -- and more for QEMU
	limit=$1; shift
	python3 tools/serial-expect.py "$log" "$limit" "$@" -M q35 -cpu qemu64,+smep,+smap,+rdrand,+aes,+ssse3 -m 2560M -display none -no-reboot -smp 4 \
		-drive if=pflash,format=raw,unit=0,file="$ovmf/OVMF_CODE_4M.fd",readonly=on -drive if=pflash,format=raw,unit=1,file="$vars" \
		-drive file="$disk",if=none,id=disk,format=raw -device virtio-blk-pci,drive=disk,disable-legacy=on \
		-device isa-debug-exit,iobase=0xf4,iosize=0x04 ${web:+-netdev "$web" -device virtio-net-pci,netdev=n,disable-legacy=on} ${offline:+-nic none}
}
web= offline=
extract() { # partition number, to $part
	first=$(sgdisk -i "$1" "$disk" | sed -n 's/^First sector: \([0-9]*\).*/\1/p')
	last=$(sgdisk -i "$1" "$disk" | sed -n 's/^Last sector: \([0-9]*\).*/\1/p')
	dd if="$disk" of="$part" bs=1M iflag=skip_bytes,count_bytes skip=$((first * 512)) count=$(((last - first + 1) * 512)) conv=sparse status=none
}
put_back() { dd if="$part" of="$disk" bs=1M oflag=seek_bytes seek=$((first * 512)) conv=notrunc status=none; }
esp_at() { echo "$disk@@$(($(sgdisk -i "$1" "$disk" | sed -n 's/^First sector: \([0-9]*\).*/\1/p') * 512))"; }
installed() { # ESP number: the next boot runs a few groups of the test suite
	mcopy -n -o -i "$(esp_at "$1")" ::/boot/limine/limine.conf "$t.conf"
	sed '0,/^    kaslr: yes/s//&\n    cmdline: testlate testonly=exec,files,links,efi/' "$t.conf" > "$t.test.conf"
	mcopy -o -i "$(esp_at "$1")" "$t.test.conf" ::/boot/limine/limine.conf
}
file() { debugfs -R "cat $1" "$part" 2> /dev/null; }
rm -f "$disk"; truncate -s 4G "$disk"
if [ "$what" = erase ]; then
	printf '# make test-install\ndisk=/dev/vda\nuser=anna\nname=Anna Test\npassword=Zq7-anna-Zq7\nrecovery=yes\n' > "$t.answers"
elif [ "$what" = net ]; then
	printf 'disk=/dev/vda\nuser=anna\nname=Anna Test\npassword=Zq7-anna-Zq7\nrecovery=yes\npackages=all\n' > "$t.answers"
	# this test's web server: the fifth package breaks off halfway, and then nobody answers three times
	cat > "$t-http.sh" <<-'EOF'
		IFS= read -r line; path=${line#GET }; path=${path%% *}
		while IFS= read -r x && [ "${#x}" -gt 1 ]; do :; done
		echo "$path" >> "$1.requests"
		n=$(grep -c vpkg "$1.requests") down=$(cat "$1.down" 2> /dev/null || echo 0)
		[ "$down" = 0 ] || { echo $((down - 1)) > "$1.down"; exit 0; }
		[ -f "build$path" ] || { printf 'HTTP/1.0 404 Not Found\r\n\r\n'; exit 0; }
		size=$(stat -c %s "build$path")
		printf 'HTTP/1.0 200 OK\r\nContent-Length: %s\r\n\r\n' "$size"
		[ "$n" != 5 ] || [ -f "$1.down" ] || { echo 3 > "$1.down"; head -c $((size / 2)) "build$path"; exit 0; }
		cat "build$path"
	EOF
	rm -f "$t-http.down"; : > "$t-http.requests"
	export NET=1
else
	# "Windows": an EFI system partition of 100 MiB and its files, then the free space, then more of its files
	sgdisk -n 1:0:+100M -t 1:ef00 -c 1:"EFI system partition" -n 3:-200M:0 -t 3:8300 -c 3:other "$disk" > /dev/null
	truncate -s 100M "$t-esp.img"; mkfs.fat -F 32 "$t-esp.img" > /dev/null
	mmd -i "$t-esp.img" ::/EFI ::/EFI/Microsoft ::/EFI/Microsoft/Boot
	mcopy -i "$t-esp.img" "$limine/BOOTX64.EFI" ::/EFI/Microsoft/Boot/bootmgfw.efi
	dd if="$t-esp.img" of="$disk" bs=1M seek=1 conv=notrunc,sparse status=none
	extract 3; mkfs.ext4 -q -F "$part"; put_back
	extract 1; before=$(md5sum < "$part"); extract 3; before="$before $(md5sum < "$part")"
	printf 'disk=/dev/vda\nmode=beside\noem=yes\nencrypt=Blue horse 9\nkeymap=cz\n' > "$t.answers"
fi
ISO_CMDLINE=text sh tools/iso.sh "$img" "$limine" "$t.iso" "$t.answers" > /dev/null
if [ "$what" = net ]; then
	offline=1
	boot 300 "Nothing was changed" . -- qemu-system-x86_64 -cdrom "$t.iso" || fail "without a network the installer did not say so"
	[ "$(tr -d '\0' < "$disk" | head -c 1 | wc -c)" = 0 ] || fail "without a network the disk was changed"
	offline= web="user,id=n,guestfwd=tcp:10.0.2.100:80-cmd:sh $t-http.sh $t-http"
fi
boot 900 "VEL OS is installed on /dev/vda" - -- qemu-system-x86_64 -cdrom "$t.iso" || fail "the installer did not finish"
rm -f "$t.iso"
web=
grep -a "vinstall\|Found\|firmware did" "$log" | head -5
sgdisk -v "$disk" | grep -q "No problems found" || fail "sgdisk finds problems in the partition table"
grep -aqP 'V\0E\0L\0 \0O\0S\0\0\0' "$vars" || fail "no entry in the firmware's boot menu"

if [ "$what" = beside ]; then
	extract 1; after=$(md5sum < "$part"); extract 3; after="$after $(md5sum < "$part")"
	[ "$before" = "$after" ] || fail "the other system's partitions changed"
	extract 4
	[ "$(head -c 8 "$part")" = VELCRYPT ] || fail "the root is not encrypted"
	grep -aq "root:x:0" "$part" && fail "plain text on the encrypted root"
	installed 2
	grep -q "path: guid(.*):/EFI/Microsoft/Boot/bootmgfw.efi" "$t.conf" || fail "Windows is not in the menu"
	boot 300 "Passphrase for vda4" "wrong one" "wrong passphrase" "Blue horse 9" "unlocked as vda4c" - "make test-late: passed" - -- qemu-system-x86_64 \
		|| fail "the installed system: $(grep -a 'test: FAIL' "$log" | head -5)"
	echo "test-install: beside another system, encrypted: ok"
	rm -f "$disk" "$part" "$vars" "$t-esp.img"
	exit 0
fi

[ "$(mtype -i "$(esp_at 1)" ::/boot/version)" = "$(mtype -i "$img@@1048576" ::/boot/version)" ] || fail "the kernel's version is not on the disk"
extract 2
e2fsck -f -n "$part" > "$t-fsck.log" 2>&1 || fail "e2fsck: $(tail -3 "$t-fsck.log")"
file /etc/passwd | grep -q '^anna:x:1000:1000:Anna Test:/home/anna:' || fail "no account in /etc/passwd"
file /etc/shadow | grep -q '^root:\*:' || fail "root has a password"
debugfs -R "stat /bin/sudo" "$part" 2> /dev/null | grep -q "Mode:  04755" || fail "sudo lost its setuid bit"
debugfs -R "ls /usr/lib" "$part" 2> /dev/null | grep -q vel-boot && fail "the installer's files were copied too"
packages() { # they are all there, as they were built
	for p in $(ls build/ports/*/pkg/.PKGINFO | cut -d/ -f3 | grep -vx 'rust\|swift\|mesa\|swift-calculator'); do
		[ "$(file "/var/lib/vpkg/$p/files" | sort | md5sum)" = "$(sort "build/ports/$p/pkg/files" | md5sum)" ] || fail "$1: no package $p"
	done
	for f in netsurf/root/usr/bin/netsurf-fb mupdf/root/usr/bin/mutool; do
		[ "$(file "/${f#*/root/}" | md5sum)" = "$(md5sum < "build/ports/$f")" ] || fail "$1: $f differs"
	done
}
if [ "$what" = net ]; then
	packages "after the installation"
	grep -aq "The download stopped; trying again" "$log" || fail "the connection never broke"
	[ "$(grep vpkg "$t-http.requests" | sort | uniq -d | wc -l)" = 1 ] || fail "packages that had come were downloaded again"
	offline=1
fi
grep -aq "Zq7-anna-Zq7" "$part" && fail "the password is on the disk in plain text"

# broken: no /bin/init and no shell, something in /usr/bin that isn't ours; the user has a file
echo "anna's own" > "$t.mine"
printf 'rm /bin/init\nrm /bin/sh\nwrite %s /home/anna/mine\nwrite %s /usr/bin/stranger\n' "$t.mine" "$t.mine" | debugfs -w -f - "$part" > /dev/null 2>&1
put_back
mcopy -n -o -i "$(esp_at 1)" ::/boot/limine/limine.conf "$t.conf"
sed 's/^default_entry: 1/default_entry: 3/; s/cmdline: recovery/cmdline: recovery text/' "$t.conf" > "$t.rec.conf"
mcopy -o -i "$(esp_at 1)" "$t.rec.conf" ::/boot/limine/limine.conf
boot 600 "login: " user "assword: " user "$ " "sudo vinstall" "assword" user "What to do" 3 "disk number" 1 "Type yes" yes "VEL OS is installed on" - "$ " "sudo reboot" \
	-- qemu-system-x86_64 || fail "the repair from the recovery system"
extract 2
e2fsck -f -n "$part" > "$t-fsck.log" 2>&1 || fail "e2fsck after the repair: $(tail -3 "$t-fsck.log")"
[ "$(file /home/anna/mine)" = "anna's own" ] || fail "the repair lost the user's file"
file /etc/shadow | grep -q '^anna:\$6\$' || fail "the repair lost the account"
file /home/anna/.config/vel/settings | grep -q '^wallpaper-image=/usr/share/images/ridges.jpg$' || fail "the new user has no desktop picture"
[ "$what" != net ] || packages "after a repair with no network"
[ -z "$(file /usr/bin/stranger)" ] || fail "the repair left a file that is not the system's"
installed 1
boot 200 "make test-late: passed" - -- qemu-system-x86_64 || fail "the repaired system: $(grep -a 'test: FAIL' "$log" | head -5)"
echo "test-install: an empty disk$([ "$what" != net ] || echo ", from the network"), and its repair: ok"
rm -f "$disk" "$part" "$vars"
