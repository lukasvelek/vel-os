#!/bin/sh
# make iso (M61a): the live system and installer. One ISO that starts from a DVD or, written to it as it is, from a USB
# stick, with UEFI or BIOS. The boot loader reads the whole root filesystem into memory (kernel.c, module_request), so
# the live system needs no disk and changes none; vinstall installs from it.
# SET=dir: installs this signed set for Secure Boot; the folder is called v and the version, as tools/bootset.sh was told.
# usage: iso.sh <disk image> <limine directory> <output.iso> [answers file: installs with no questions, erasing its disk]
set -eu
img=$1 limine=$2 out=$3 answers=${4:-}
work=$out.d
rm -rf "$work"
mkdir -p "$work/iso/boot/limine" "$work/iso/EFI/BOOT"

# the image's root partition, made smaller: what is used and 192 MiB for the live system to write in
root=$work/iso/boot/root.ext2
start=$(sgdisk -i 2 "$img" | sed -n 's/^First sector: \([0-9]*\).*/\1/p')
last=$(sgdisk -i 2 "$img" | sed -n 's/^Last sector: \([0-9]*\).*/\1/p')
dd if="$img" of="$root" bs=512 skip="$start" count=$((last - start + 1)) conv=sparse status=none
e2fsck -f -p "$root" > /dev/null || [ $? = 1 ]
min=$(resize2fs -P "$root" 2> /dev/null | sed 's/.*: *//')
resize2fs "$root" $((min + 192 * 256)) > /dev/null 2>&1 # 4 KiB blocks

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
