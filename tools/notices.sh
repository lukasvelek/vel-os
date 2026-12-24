#!/bin/sh
# M48: the licences of everything in the image that isn't VEL OS's own: /usr/share/licenses/<name>/ with the texts, from
# the sources that were built, and /usr/share/licenses/NOTICE, which lists each with its version and where its source is.
# Fails when something has no licence text: a new port must not slip into the image without one.
# usage: notices.sh <root directory> <port>...
set -eu
root=$1; shift
out=$root/usr/share/licenses
ports=${PORTS_DIR:-${PORTS_DIR:-build/ports}}
rm -rf "$out"
mkdir -p "$out"
missing=

# name, version, where the source is, files with the licence...
add()
{
	name=$1 version=$2 from=$3; shift 3
	mkdir -p "$out/$name"
	for f in "$@"; do
		[ ! -f "$f" ] || cp "$f" "$out/$name/$(basename "$f")"
	done
	[ -n "$(ls "$out/$name")" ] || missing="$missing $name"
	printf '%-16s %-12s %s\n' "$name" "$version" "$from" >> "$out/NOTICE"
}

# the comment block of a source file that holds the licence
part() # file, first line's pattern, last line's pattern, output name
{
	mkdir -p build/notices
	sed -n "/$2/,/$3/p" "$1" > "build/notices/$4"
	[ -s "build/notices/$4" ] || { echo "notices: no licence in $1" >&2; exit 1; }
	echo "build/notices/$4"
}

mkdir -p "$out/vel-os"
cp LICENSE "$out/vel-os/"
cat > "$out/NOTICE" <<END
VEL OS itself is under the MIT licence (vel-os/LICENSE). It contains the programs and libraries below, each under its own licence; the texts are in the directories next to
this file. The sources are at the addresses given, unchanged except for what ports/<name>/ in VEL OS's repository does.

END
add limine "" https://github.com/Limine-Bootloader/Limine build/limine-binary/LICENSE
add mlibc "$(sed -n 's/^MLIBC_VERSION *:*= *//p' Makefile)" https://github.com/managarm/mlibc build/mlibc-src/LICENSE
add lwip "" https://savannah.nongnu.org/projects/lwip/ kernel/lib/lwip/COPYING
add uacpi "" https://github.com/uACPI/uACPI kernel/lib/uacpi/LICENSE
add monocypher "" https://monocypher.org user/monocypher/LICENCE.md
add flanterm "" https://github.com/mintsuki/flanterm "$(part kernel/lib/flanterm/flanterm.c 'Copyright' 'SUCH DAMAGE\|\*\/' flanterm-LICENSE)"
add stb "" https://github.com/nothings/stb "$(part user/vui/stb_truetype.h 'ALTERNATIVE A - MIT' '^\*\/' stb-LICENSE)"

add dejavu "" https://dejavu-fonts.github.io root/usr/share/fonts/DejaVuSans.license
cat >> "$out/NOTICE" <<END
tzdata                        https://www.iana.org/time-zones (public domain)
ca-certificates               https://www.mozilla.org/projects/security/certs/ (MPL 2.0: https://www.mozilla.org/MPL/2.0/)
C.utf8 locale                 https://sourceware.org/glibc/ (LGPL 2.1 or later: llvm, cmake and libtool have the text)
END

for name in "$@"; do
	version= url= commit=
	. "ports/$name/recipe"
	tree=$ports/$name/tree
	# the usual names at the top and one level down (bundled libraries), and Qt's LICENSES directory
	set -f; found=$(find "$tree" "ports/$name" -maxdepth 2 -type f \( -iname 'licen[cs]e*' -o -iname 'copying*' -o -iname 'copyright*' \
		-o -iname 'notice*' -o -iname 'unlicense*' -o -iname 'ofl*' -o -iname 'artistic*' -o -iname 'ftl.txt' -o -iname 'gplv2.txt' -o -ipath '*/licenses/*' \) ! -name '*.py' ! -name '*.c' ! -name '*.h' ! -name '*.in' 2>/dev/null | sort -r); set +f
	[ "$name" != lua ] || found=$(part "$tree/src/lua.h" '^\* Copyright (C)' '^\*\*\*\*' lua-LICENSE)
	IFS='
'
	add "$name" "$version" "${url:-$name}${commit:+ $commit}" $found
	unset IFS
done
[ -z "$missing" ] || { echo "notices: no licence text for:$missing" >&2; exit 1; }
