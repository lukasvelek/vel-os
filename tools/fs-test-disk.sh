#!/bin/sh
# make test's filesystem disk (M45c), made fresh every run: partition 1 is ext4 as today's Linux
# mkfs.ext4 makes it with its default options, partition 2 exFAT (tools/mkexfat.py). VEL OS mounts
# them on /media/<name> and /bin/test writes to both; "check" afterwards has Linux's e2fsck look at
# the ext4 one and mkexfat.py's own reader at the exFAT one, and both read what VEL OS wrote.
# With exfatprogs' mkfs.exfat and fsck.exfat on PATH, the exFAT partition is made by mkfs.exfat and checked by
# fsck.exfat too.
# usage: fs-test-disk.sh <image>        fs-test-disk.sh check <image>
set -e
EXT4_MB=600 EXFAT_MB=64
command -v fsck.exfat > /dev/null && command -v mkfs.exfat > /dev/null && exfatprogs=1 || exfatprogs=
if [ "$1" = check ]; then
	img=$2
	tmp=$(mktemp -d)
	trap 'rm -r "$tmp"' EXIT
	dd if="$img" of="$tmp/ext4" bs=1M skip=1 count=$EXT4_MB status=none
	dd if="$img" of="$tmp/exfat" bs=1M skip=$((1 + EXT4_MB)) count=$EXFAT_MB status=none
	e2fsck -fn "$tmp/ext4" > "$tmp/e2fsck.log" 2>&1 || { cat "$tmp/e2fsck.log"; echo "fs-test-disk: e2fsck found errors in the ext4 partition"; exit 1; }
	[ "$(debugfs -R 'cat /from-velos.txt' "$tmp/ext4" 2>/dev/null)" = "written by VEL OS" ] \
		|| { echo "fs-test-disk: Linux (debugfs) cannot read /from-velos.txt on ext4"; exit 1; }
	[ "$(debugfs -R 'ea_get -V /from-linux user.velos' "$tmp/ext4" 2>/dev/null)$(debugfs -R 'ea_get -V /from-linux user.zone' "$tmp/ext4" 2>/dev/null)" = "written by VEL OSwritten-by-Linux" ] \
		|| { echo "fs-test-disk: Linux does not find the extended attributes on ext4"; exit 1; }
	python3 -I tools/mkexfat.py check "$tmp/exfat" /from-velos.txt "written by VEL OS" \
		|| { echo "fs-test-disk: the exFAT partition is not right"; exit 1; }
	if [ -n "$exfatprogs" ]; then
		fsck.exfat -n "$tmp/exfat" > "$tmp/fsck.log" 2>&1 || { cat "$tmp/fsck.log"; echo "fs-test-disk: fsck.exfat found errors"; exit 1; }
		echo "fs-test-disk: fsck.exfat is happy with exFAT"
	fi
	echo "fs-test-disk: e2fsck is happy with ext4, the exFAT reader with exFAT; both read what VEL OS wrote"
	exit
fi
img=$1
tmp=$(mktemp -d) # off /mnt/c: mkfs is slow there
trap 'rm -r "$tmp"' EXIT
rm -f "$img"
truncate -s $((1 + EXT4_MB + EXFAT_MB + 1))M "$img"
sgdisk -n 1:2048:+${EXT4_MB}M -c 1:velos-ext4 -n 2:0:+${EXFAT_MB}M -c 2:velos-exfat "$img" > /dev/null
truncate -s ${EXT4_MB}M "$tmp/ext4"
mkfs.ext4 -q -F "$tmp/ext4"
echo linux > "$tmp/from-linux" # M54b: a file whose attribute sits in the inode itself, as Linux puts small ones
debugfs -w -R "write $tmp/from-linux from-linux" "$tmp/ext4" > /dev/null 2>&1
debugfs -w -R "ea_set /from-linux user.zone written-by-Linux" "$tmp/ext4" > /dev/null 2>&1
if [ -n "$exfatprogs" ]; then
	truncate -s ${EXFAT_MB}M "$tmp/exfat"
	mkfs.exfat -q "$tmp/exfat" > /dev/null
else
	python3 -I tools/mkexfat.py "$tmp/exfat" $EXFAT_MB
fi
dd if="$tmp/ext4" of="$img" bs=1M seek=1 conv=notrunc,sparse status=none
dd if="$tmp/exfat" of="$img" bs=1M seek=$((1 + EXT4_MB)) conv=notrunc,sparse status=none
