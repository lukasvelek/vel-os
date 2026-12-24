#!/bin/sh
# The ports in CI (M48): build/ports comes from a cache, and a checkout gives every file today's date, which would rebuild
# all of them. So each port is known by a hash of its recipe and the build scripts: unchanged ones are marked up to date.
# A run that ends early leaves what it finished (and LLVM's and Qt's half-done build folders) for the next one.
# usage: ci-ports.sh [seconds]   exit 0: every port is built
set -u
limit=${1:-18000}
common=$(git ls-files -s tools/port.sh tools/velos-cc tools/velos-c++ | sha256sum)
ports=$(ls -d ports/*/recipe | cut -d/ -f2)
hash_of() { { echo "$common"; git ls-files -s "ports/$1"; } | sha256sum | cut -d' ' -f1; }
now=$(date "+%F %T") # one time for all: a port that is newer than one built on it would rebuild that one
for p in $ports; do
	d=build/ports/$p
	[ -d "$d" ] || continue
	if [ "$(cat "$d/ci-hash" 2> /dev/null)" = "$(hash_of "$p")" ]; then
		[ ! -e "$d/installed" ] || touch -d "$now" "$d/installed"
	else
		rm -f "$d/installed"
	fi
done
# a cache from before the cleanup below kept cxx and host-m4: build them again once a port that reads them has to be built
for p in cmake harfbuzz ninja qt; do
	[ -e "build/ports/$p/installed" ] || [ -d build/ports/llvm/build/cxx ] || rm -f build/ports/llvm/installed
done
[ -e build/ports/libtool/installed ] || [ -d build/ports/autoconf/build/host-m4 ] || rm -f build/ports/autoconf/installed
for f in build/ports/*/pkg/.PKGINFO; do [ ! -e "$f" ] || touch -d "$now" "$f"; done
stamps=$(for p in $ports; do echo "build/ports/$p/installed"; done)
for p in $ports; do [ -d "build/ports/$p" ] || mkdir -p "build/ports/$p"; hash_of "$p" > "build/ports/$p/ci-hash"; done
# shellcheck disable=SC2086
timeout "$limit" make -k -j"$(nproc)" $stamps
missing=
for p in $ports; do
	if [ -e "build/ports/$p/installed" ]; then # only an unfinished build is worth its space, and what other ports read:
		# llvm's libc++ (cxx) and autoconf's m4 (host-m4)
		find "build/ports/$p/build" -mindepth 1 -maxdepth 1 ! -name cxx ! -name host-m4 -exec rm -rf {} + 2> /dev/null
	else missing="$missing $p"; fi
done
[ -z "$missing" ] && echo "ci-ports: all built" && exit 0
echo "ci-ports: not built yet:$missing"
exit 1
