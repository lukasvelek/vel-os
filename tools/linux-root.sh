#!/bin/sh
# A Linux tree for /compat/linux (M50a) from this machine's own files: the programs given and the libraries they need,
# python3 with its standard library. usage: linux-root.sh DIR PROGRAM...
set -eu
root=$1
shift
mkdir -p "$root/etc" "$root/usr/bin" "$root/usr/lib64"
ln -sfn usr/bin "$root/bin"
ln -sfn usr/lib "$root/lib"
ln -sfn usr/lib64 "$root/lib64"
put() { # to the same path without symbolic links on the way, /lib and /lib64 being usr/lib and usr/lib64
	to=$(echo "$1" | sed 's,^/lib,/usr/lib,; s,^/bin,/usr/bin,')
	mkdir -p "$root$(dirname "$to")"
	[ -e "$root$to" ] || cp -L "$1" "$root$to"
}
for p in "$@"; do
	path=$(which "$p")
	put "$path"
	for lib in $(ldd "$path" | grep -o '/[^ ]*'); do put "$lib"; done
	case $p in python3)
		std=$(python3 -I -c 'import sysconfig; print(sysconfig.get_path("stdlib"))')
		mkdir -p "$root$std"
		tar -C "$std" --exclude=__pycache__ --exclude=test --exclude='config-*' --exclude=dist-packages -ch . | tar -C "$root$std" -x
		for so in "$std"/lib-dynload/*.so; do
			for lib in $(ldd "$so" | grep -o '/[^ ]*'); do put "$lib"; done
		done ;;
	esac
done
