#!/bin/sh
# make test's package repositories, which tools/http-test.sh serves at http://10.0.2.100/test-repo/:
# good/ has the lua port and made-up packages (deptest depends on deplib; clash has /etc/motd, a
# file of the system's), bad-pkg/ is good/ with a package changed after signing, bad-index/ with
# the index changed. user/test.c (test_vpkg) installs from each.
# usage: test-repo.sh <key> <out> <lua package dir>
set -eu
key=$1 out=$2 lua=$3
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

rm -rf "$out"
sh tools/repo.sh "$key" "$out/good" "$lua" "$tmp/deplib/pkg" "$tmp/deptest/pkg" "$tmp/clash/pkg"
cp -r "$out/good" "$out/bad-pkg"
printf x >> "$out/bad-pkg/deplib-1.0-1.vpkg"
cp -r "$out/good" "$out/bad-index"
sed -i '/^name = deplib$/{n;s/.*/version = 1.0-2/}' "$out/bad-index/index"

# update folders (M36b) with a made-up kernel; bad-pkg's has the kernel changed after signing
echo "FETCHED KERNEL" > "$tmp/kernel"
sh tools/update.sh "$key" "$out/good/update" "$tmp/kernel" 1000
cp -r "$out/good/update" "$out/bad-pkg/update"
printf x >> "$out/bad-pkg/update/kernel-1000"
