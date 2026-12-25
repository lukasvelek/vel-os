#!/bin/sh
# make test's package repositories, which tools/http-test.sh serves at http://10.0.2.100/test-repo/:
# good/ has the lua port and made-up packages (deptest depends on deplib; clash has /etc/motd, a
# file of the system's), bad-pkg/ is good/ with a package changed after signing, bad-index/ with
# the index changed. user/test.c (test_vpkg) installs from each. revoke/ (M46b) is a key list, signed by the root
# key, that revokes <key> for a new package key: after it, good/ is refused.
# base/ is good/ with a made-up base, newer than any, whose /bin/basetest is setuid.
# usage: test-repo.sh <key> <out> <lua package dir> <root key> <update key>
set -eu
key=$1 out=$2 lua=$3 root=$4 update=$5
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# fixture <name> <depends> <file>: a package of one file holding its name
fixture() {
	mkdir -p "$tmp/$1/root/$(dirname "$3")"
	echo "$1" > "$tmp/$1/root/$3"
	printf 'version=1.0-1\ndepends="%s"\ndesc="make test fixture"\n' "$2" > "$tmp/$1/recipe"
	sh tools/pack.sh "$tmp/$1/recipe" "$tmp/$1/root" "$tmp/$1/pkg"
}
fixture deplib '' usr/share/deplib/data
fixture deptest deplib usr/share/deptest/data
fixture clash '' etc/motd
mkdir -p "$tmp/kinds/root/usr/share/kinds" "$tmp/kinds/root/var/cache/kinds" # a file with two names, and an empty folder
echo two > "$tmp/kinds/root/usr/share/kinds/a"
ln "$tmp/kinds/root/usr/share/kinds/a" "$tmp/kinds/root/usr/share/kinds/b"
fixture kinds '' usr/sbin/kinds

rm -rf "$out"
sh tools/repo.sh "$key" "$out/good" "$lua" "$tmp/deplib/pkg" "$tmp/deptest/pkg" "$tmp/clash/pkg" "$tmp/kinds/pkg"
mkdir -p "$tmp/base/var/lib/vpkg/lua" "$tmp/base/bin" "$tmp/base/usr/share/basetest" "$tmp/base/Applications" "$tmp/base/lib" "$tmp/base/etc/ssl/certs"
echo /bin/lua > "$tmp/base/var/lib/vpkg/lua/files"
for f in bin/lua bin/basetest usr/share/basetest/new; do echo new > "$tmp/base/$f"; done
sh tools/base.sh record "$tmp/base" 1000000
sh tools/base.sh pack "$tmp/base" "$tmp/basepkg" /bin/basetest
sh tools/repo.sh "$key" "$out/base" "$lua" "$tmp/deplib/pkg" "$tmp/basepkg"
cp -r "$out/good" "$out/bad-pkg"
printf x >> "$out/bad-pkg/deplib-1.0-1.vpkg"
cp -r "$out/good" "$out/bad-index"
sed -i '/^name = deplib$/{n;s/.*/version = 1.0-2/}' "$out/bad-index/index"

# update folders (M36b) with a made-up kernel; bad-pkg's has the kernel changed after signing
echo "FETCHED KERNEL" > "$tmp/kernel"
sh tools/keys.sh "$root" "$tmp/keys" 1 "$key" "$update"
sh tools/update.sh "$update" "$out/good/update" "$tmp/kernel" 1000 "$tmp/keys"
cp -r "$out/good/update" "$out/bad-pkg/update"
printf x >> "$out/bad-pkg/update/kernel-1000"

openssl genpkey -algorithm ed25519 -out "$tmp/new.key" 2> /dev/null
sh tools/keys.sh "$root" "$out/revoke" 2 "$tmp/new.key" "$update" "$key"
