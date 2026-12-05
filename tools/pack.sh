#!/bin/sh
# Packs a built port into a package (DESIGN.md, "How M25 works"): <out>/<name>-<version>.vpkg, a
# gzipped USTAR tar of .PKGINFO (from the recipe's version=, depends= and desc=) and every file under
# <root>; also <out>/.PKGINFO and <out>/files, the record of it as installed (the image keeps these
# in /var/lib/vpkg/<name>). The port's name is the recipe's directory.
# usage: pack.sh <recipe> <root> <out>
set -eu
recipe=$1 root=$2 out=$3
name=$(basename "$(dirname "$recipe")")
version= depends= desc=
. "$recipe"
[ -n "$version" ] || { echo "pack: $recipe has no version=" >&2; exit 1; }

rm -rf "$out"
mkdir -p "$out"
{
	echo "name = $name"
	echo "version = $version"
	for d in $depends; do echo "depends = $d"; done
	echo "desc = $desc"
} > "$out/.PKGINFO"
(cd "$root" && find . -type f | sed 's|^\./||' | LC_ALL=C sort) > "$out/list"
sed 's|^|/|' "$out/list" > "$out/files"

# owned by root, modes as in the image (the Makefile's set_perms): programs and libraries 0755,
# other files 0644; no directories (vpkg makes them)
grep -E '^(bin|lib|usr/bin|usr/libexec)/' "$out/list" > "$out/exec" || true
grep -vE '^(bin|lib|usr/bin|usr/libexec)/' "$out/list" > "$out/data" || true
opts="--format=ustar --owner=0 --group=0 --numeric-owner --mtime=@0"
tar -cf "$out/pkg.tar" $opts --mode=0644 -C "$out" .PKGINFO
tar -rf "$out/pkg.tar" $opts --mode=0755 -C "$root" -T "$out/exec"
tar -rf "$out/pkg.tar" $opts --mode=0644 -C "$root" -T "$out/data"
gzip -n -9 < "$out/pkg.tar" > "$out/$name-$version.vpkg"
rm "$out/pkg.tar" "$out/list" "$out/exec" "$out/data"
