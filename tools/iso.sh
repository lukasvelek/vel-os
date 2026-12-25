#!/bin/sh
# make iso (M61a): the live system and installer. One ISO that starts from a DVD or, written to it as it is, from a USB
# stick, with UEFI or BIOS. The boot loader reads the whole root filesystem into memory (kernel.c, module_request), so
# the live system needs no disk and changes none; vinstall installs from it.
# NET=1 (make iso-net): the small one. Of the ports it has only the packages below; vinstall downloads the others.
# SET=dir: installs this signed set for Secure Boot; the folder is called v and the version, as tools/bootset.sh was told.
# usage: iso.sh <disk image> <limine directory> <output.iso> [answers file: installs with no questions, erasing its disk]
set -eu
img=$1 limine=$2 out=$3 answers=${4:-}
work=$out.d
rm -rf "$work"
mkdir -p "$work/iso/boot/limine" "$work/iso/EFI/BOOT"

# the image's root partition, made smaller: what is used and 192 MiB (the small one: 96) for the live system to write in
room=192
root=$work/iso/boot/root.ext2
start=$(sgdisk -i 2 "$img" | sed -n 's/^First sector: \([0-9]*\).*/\1/p')
last=$(sgdisk -i 2 "$img" | sed -n 's/^Last sector: \([0-9]*\).*/\1/p')
dd if="$img" of="$root" bs=512 skip="$start" count=$((last - start + 1)) conv=sparse status=none
if [ -n "${NET:-}" ]; then
	# what the installer runs, and what somebody needs to look around, get online and mend a disk
	keep="dash dosfstools dropbear e2fsprogs file fonts-noto gzip less nano openssh-sftp tar toybox xz zstd"
	debugfs -R "rdump /var/lib/vpkg $work" "$root" 2> /dev/null
	debugfs -R "rdump /bin $work" "$root" 2> /dev/null
	debugfs -R "ls -l /bin" "$root" 2> /dev/null | awk '{ print $2, $NF }' > "$work/modes" # rdump loses the setuid bit
	for p in $keep; do cat "$work/vpkg/$p/files"; done | LC_ALL=C sort -u > "$work/kept"
	for d in "$work"/vpkg/*/; do
		p=$(basename "$d")
		case " base $keep " in *" $p "*) continue ;; esac
		cat "$d/files" >> "$work/gone.all"
		for f in PKGINFO files; do echo "/var/lib/vpkg/$p/$f"; done >> "$work/gone.all"
	done
	LC_ALL=C sort -u "$work/gone.all" | LC_ALL=C comm -23 - "$work/kept" > "$work/gone"
	{
		sed 's/.*/rm "&"/' "$work/gone"
		# without debug information, as in the package base; Limine reads all of this into memory
		find "$work/bin" -type f | while IFS= read -r f; do
			[ "$(head -c 4 "$f" | tail -c 3)" = ELF ] && ! grep -qxF "/bin/$(basename "$f")" "$work/gone" || continue
			n=/bin/$(basename "$f") mode=$(sed -n "s|^\([0-7]*\) $(basename "$f")\$|\1|p" "$work/modes")
			llvm-strip --strip-debug "$f"
			printf 'rm %s\nwrite %s %s\nsif %s mode 0%s\nsif %s uid 0\nsif %s gid 0\n' "$n" "$f" "$n" "$n" "$mode" "$n" "$n"
		done
	} | debugfs -w -f - "$root" > "$work/net.log" 2>&1
	# the folders that this emptied, the deepest first; rmdir refuses the others
	sed 's|/[^/]*$||' "$work/gone" | awk '{ while ($0 != "") { print; sub("/[^/]*$", "") } }' | LC_ALL=C sort -ru | sed 's/.*/rmdir "&"/' | debugfs -w -f - "$root" > /dev/null 2>&1
	tune2fs -O ^has_journal "$root" > /dev/null # it lives in memory
	room=96
fi
e2fsck -f -p "$root" > /dev/null || [ $? = 1 ]
min=$(resize2fs -P "$root" 2> /dev/null | sed 's/.*: *//')
resize2fs "$root" $((min + room * 256)) > /dev/null 2>&1 # 4 KiB blocks

# the files vinstall puts on the EFI system partition
esp="$img@@1048576"
mcopy -n -i "$esp" ::/boot/kernel "$work/kernel"
mcopy -n -i "$esp" ::/EFI/BOOT/BOOTX64.EFI "$work/vboot.efi"
mcopy -n -i "$esp" ::/EFI/vel/limine.efi "$work/limine.efi"
mcopy -n -i "$esp" ::/boot/limine/limine.conf "$work/limine.conf"
mcopy -n -i "$esp" ::/boot/version "$work/version"
[ -z "${SET:-}" ] || basename "$SET" | sed "s/^v//" > "$work/version"
{
	# the Installer: in the menu, and started with the desktop
	printf 'Name=Install VEL OS\nExec=installer\n' > "$work/installer"; echo installer > "$work/autostart"
	echo "write $work/installer /usr/share/apps/installer"
	echo "mkdir /home/user/.config"
	echo "write $work/autostart /home/user/.config/autostart"
	for d in "" /EFI /EFI/BOOT /EFI/vel /boot /boot/limine; do echo "mkdir /usr/lib/vel-boot$d"; done
	[ -z "${NET:-}" ] || { : > "$work/net"; echo "write $work/net /usr/lib/vel-boot/net"; }
	echo "write $work/kernel /usr/lib/vel-boot/boot/kernel"
	echo "write $work/version /usr/lib/vel-boot/boot/version"
	echo "write $work/vboot.efi /usr/lib/vel-boot/EFI/BOOT/BOOTX64.EFI"
	echo "write $work/limine.efi /usr/lib/vel-boot/EFI/vel/limine.efi"
	echo "write $work/limine.conf /usr/lib/vel-boot/boot/limine/limine.conf"
	if [ -n "${SET:-}" ]; then # M36f: a signed set (tools/bootset.sh) to install. shortcut: the ISO itself starts only with Secure Boot off
		printf %s "$(basename "$SET")" > "$work/current"
		echo "mkdir /usr/lib/vel-boot/EFI/vel/$(basename "$SET")"
		echo "write $work/current /usr/lib/vel-boot/EFI/vel/current"
		for f in limine.efi limine.conf kernel vboot.efi; do echo "write $SET/$f /usr/lib/vel-boot/EFI/vel/$(basename "$SET")/$f"; done
	fi
} | debugfs -w -f - "$root" > "$work/debugfs.log" 2>&1
debugfs -R "stat /usr/lib/vel-boot/EFI/BOOT/BOOTX64.EFI" "$root" 2> /dev/null | grep -q "Type: regular" || { cat "$work/debugfs.log"; exit 1; }
debugfs -R "stat /bin/sudo" "$root" 2> /dev/null | grep -q "Mode:  04755" || { echo "iso.sh: sudo is not setuid"; exit 1; }

cp "$work/kernel" "$work/iso/boot/kernel"
cp "$limine/limine-bios.sys" "$limine/limine-bios-cd.bin" "$limine/limine-uefi-cd.bin" "$work/iso/boot/limine/"
cp "$limine/BOOTX64.EFI" "$work/iso/EFI/BOOT/"
entry() # name, extra command line
{
	printf '/%s\n    protocol: limine\n    path: boot():/boot/kernel\n    kaslr: yes\n    module_path: boot():/boot/root.ext2\n' "$1"
	[ -z "$answers" ] || printf '    module_path: boot():/boot/answers\n'
	printf '    cmdline: fw=${FW_TYPE} %s\n' "$2" # Limine fills in UEFI or BIOS: vinstall refuses BIOS
}
{
	printf 'timeout: 5\n\n'
	entry "Try or install VEL OS" "${ISO_CMDLINE:-}"
	entry "Try or install VEL OS (text mode)" text
} > "$work/iso/boot/limine/limine.conf"
[ -z "$answers" ] || cp "$answers" "$work/iso/boot/answers"

xorriso -as mkisofs -quiet -R -r -J -V VELOS -b boot/limine/limine-bios-cd.bin -no-emul-boot -boot-load-size 4 -boot-info-table \
	--efi-boot boot/limine/limine-uefi-cd.bin -efi-boot-part --efi-boot-image --protective-msdos-label "$work/iso" -o "$out" 2> "$work/xorriso.log" \
	|| { cat "$work/xorriso.log"; exit 1; }
"$limine/limine" bios-install "$out" > /dev/null 2>&1
rm -rf "$work"
echo "$out: $(($(stat -c %s "$out") >> 20)) MiB"
