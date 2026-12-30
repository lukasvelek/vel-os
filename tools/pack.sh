#!/bin/sh
# Packs a built port into a package (DESIGN.md, "How M25 works"): <out>/<name>-<version>.vpkg, a
# gzipped USTAR tar of .PKGINFO (from the recipe's version=, depends= and desc=) and every file under
# <root>; also <out>/.PKGINFO and <out>/files, the record of it as installed (the image keeps these
# in /var/lib/vpkg/<name>). The port's name is the recipe's directory. "build" says what it was built from
# (tools/port-id.sh); its licence texts, from the sources next to <root>, go into <root>/usr/share/licenses/<name>.
# usage: pack.sh <recipe> <root> <out>
set -eu
recipe=$1 root=$2 out=$3
name=$(basename "$(dirname "$recipe")")
version= depends= desc= setuid= # setuid: the one file that runs as its owner, root; vpkg has a list of those it allows
. "$recipe"
[ -n "$version" ] || { echo "pack: $recipe has no version=" >&2; exit 1; }

# scripts run by VEL OS's dash: its /bin/sh is not a POSIX shell and there is no bash (libtoolize says
# "#! /usr/bin/env sh", libtool "#! /bin/bash"). shortcut: bashisms in such a script still fail under dash
for f in "$root"/usr/bin/* "$root"/bin/*; do
	[ -f "$f" ] && [ ! -L "$f" ] || continue
	case $(head -c 32 "$f" | head -n 1 | tr -d '\0') in
	'#!/bin/sh'*|'#! /bin/sh'*|'#!/usr/bin/env sh'*|'#! /usr/bin/env sh'*|'#!/bin/bash'*|'#! /bin/bash'*)
		sed -i '1s|^#! *\(/usr/bin/env \)\{0,1\}[/a-z]*sh\b|#!/bin/dash|' "$f";;
	esac
done

[ "$(cat "$(dirname "$root")/prebuilt" 2> /dev/null)" = package ] || sh tools/licences.sh "$(dirname "$recipe")" "${PORTS_DIR:-$(dirname "$(dirname "$root")")}/$name/tree" "$root/usr/share/licenses/$name"

rm -rf "$out"
mkdir -p "$out"
{
	echo "name = $name"
	echo "version = $version"
	for d in $depends; do echo "depends = $d"; done
	echo "desc = $desc"
	echo "build = $(sh tools/port-id.sh "$(dirname "$recipe")")"
} > "$out/.PKGINFO"
(cd "$root" && find . \( -type f -o -type l \) | sed 's|^\./||' | LC_ALL=C sort) > "$out/list"
sed 's|^|/|' "$out/list" > "$out/files"

# owned by root, modes as in the image (the Makefile's set_perms): programs, libraries, app bundles and Linux trees 0755,
# other files 0644; of the directories only empty ones (vpkg makes the others)
(cd "$root" && find . -mindepth 1 -type d -empty) | sed 's|^\./||' | LC_ALL=C sort > "$out/dirs"
grep -E '^(bin|lib|usr/bin|usr/sbin|usr/libexec|Applications|compat)/' "$out/list" > "$out/exec" || true
grep -vE '^(bin|lib|usr/bin|usr/sbin|usr/libexec|Applications|compat)/' "$out/list" > "$out/data" || true
opts="--format=ustar --hard-dereference --owner=0 --group=0 --numeric-owner --mtime=@0"
tar -cf "$out/pkg.tar" $opts --mode=0644 -C "$out" .PKGINFO
[ -z "$setuid" ] || { grep -vxF "$setuid" "$out/exec" > "$out/rest"; mv "$out/rest" "$out/exec"; }
tar -rf "$out/pkg.tar" $opts --mode=0755 -C "$root" -T "$out/exec"
[ -z "$setuid" ] || tar -rf "$out/pkg.tar" $opts --mode=04755 -C "$root" "$setuid"
tar -rf "$out/pkg.tar" $opts --mode=0644 -C "$root" -T "$out/data"
tar -rf "$out/pkg.tar" $opts --mode=0755 --no-recursion -C "$root" -T "$out/dirs"
gzip -n -9 < "$out/pkg.tar" > "$out/$name-$version.vpkg"
rm "$out/pkg.tar" "$out/list" "$out/exec" "$out/data" "$out/dirs"
