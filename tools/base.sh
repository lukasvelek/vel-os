#!/bin/sh
# The package "base": everything in the image that no port brought (VEL OS's own programs, libc, the C headers, the kernel's
# sources), so that vpkg update renews it too (DESIGN.md, "How M25 works"). /etc stays the user's, but for the CA certificates.
# shortcut: so a new service file in /etc/vsvc reaches new installations only; when a release needs one, vpkg must add files
# there that were never there before
# usage: base.sh record <root> <version>              what the image keeps of it, in <root>/var/lib/vpkg/base
#        base.sh pack <root> <out> <setuid program>...   the package itself, in <out> (as tools/pack.sh makes a port's)
set -eu
cmd=$1 root=$2
db=$root/var/lib/vpkg/base
if [ "$cmd" = record ]; then
	rm -rf "$db"
	theirs=$(mktemp)
	cat "$root"/var/lib/vpkg/*/files | LC_ALL=C sort -u > "$theirs"
	mkdir -p "$db"
	(cd "$root" && find Applications bin lib usr etc/ssl/certs -type f -o -type l) | sed 's|^|/|' | LC_ALL=C sort | LC_ALL=C comm -23 - "$theirs" > "$db/files"
	rm "$theirs"
	printf 'name = base\nversion = %s\ndesc = VEL OS itself: its programs, C library and headers\n' "$3" > "$db/PKGINFO"
	exit
fi
out=$3
shift 3
rm -rf "$out"
mkdir -p "$out/stage/bin" "$out/stage/lib"
cp "$db/PKGINFO" "$out/.PKGINFO"
sed 's|^/||' "$db/files" > "$out/list"
tar -cf - -C "$root" -T "$out/list" | tar -xf - -C "$out/stage"
# without debug information, half the download; the symbols stay, for crash reports
find "$out/stage/bin" "$out/stage/lib" -type f | while IFS= read -r f; do
	[ "$(head -c 4 "$f" | tail -c 3)" != ELF ] || llvm-strip --strip-debug "$f"
done
# owned by root, modes as in the image (the Makefile's set_perms)
printf '%s\n' "$@" | sed 's|^/||' > "$out/setuid"
grep -vxFf "$out/setuid" "$out/list" > "$out/rest" || true
grep -E '^(bin|lib|usr/bin|usr/sbin|usr/libexec|Applications)/' "$out/rest" > "$out/exec" || true
grep -vE '^(bin|lib|usr/bin|usr/sbin|usr/libexec|Applications)/' "$out/rest" > "$out/data" || true
opts="--format=ustar --hard-dereference --owner=0 --group=0 --numeric-owner --mtime=@0"
tar -cf "$out/pkg.tar" $opts --mode=0644 -C "$out" .PKGINFO
tar -rf "$out/pkg.tar" $opts --mode=4755 -C "$out/stage" -T "$out/setuid"
tar -rf "$out/pkg.tar" $opts --mode=0755 -C "$out/stage" -T "$out/exec"
tar -rf "$out/pkg.tar" $opts --mode=0644 -C "$out/stage" -T "$out/data"
gzip -n -9 < "$out/pkg.tar" > "$out/base-$(sed -n 's/^version = //p' "$out/.PKGINFO").vpkg"
rm -r "$out/pkg.tar" "$out/stage" "$out/list" "$out/rest" "$out/setuid" "$out/exec" "$out/data"
