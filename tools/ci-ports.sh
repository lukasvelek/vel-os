#!/bin/sh
# The ports in the CI of their own repository (ports/.github/workflows, M48): build/ports comes from a cache, and a checkout gives every file today's date, which would rebuild
# all of them. So each port is known by a hash of its recipe and the build scripts: the files of unchanged ones get an old date.
# The stamps keep theirs, so a port rebuilt in one job is newer in the next one, which then rebuilds those built on it.
# A run that ends early leaves what it finished (and LLVM's and Qt's half-done build folders) for the next one.
# usage: ci-ports.sh [seconds] [llvm|base]   exit 0: every port is built (llvm: only that one; base: those that do not need it)
set -u
limit=${1:-18000}
common=$(git ls-files -s tools/port.sh tools/velos-cc tools/velos-c++ | sha256sum)
# not the ones the image leaves out (hours each, or their own compilers)
extra=$(sed -n 's/^EXTRA_PORTS := //p' Makefile | tr ' ' '|')
ports=$(ls -d ports/*/recipe | cut -d/ -f2 | grep -vxE "${extra:-none}")
cxx='cmake|gdb|harfbuzz|mupdf|ninja|qt' # those that need llvm's libc++
# base: a port that needs llvm belongs in cxx; one missing there builds llvm a second time
case ${2:-} in
llvm) want=llvm ;;
base) want=$(echo "$ports" | grep -vxE "llvm|netsurf|$cxx") ;;
"") want=$ports ;;
*) echo "ci-ports: unknown part $2" >&2; exit 2 ;;
esac
# VEL OS's own headers that a port is rebuilt for (the Makefile's rules for sdl2 and qt)
headers_of() { case $1 in sdl2) echo user/wm.h user/egl_window.h ;; qt) echo user/vui/reader.h user/vui/settings.h user/vui/theme.h user/wm.h ;; esac; }
# shellcheck disable=SC2046
hash_of() { { echo "$common"; git -C ports ls-files -s "$1"; for h in $(headers_of "$1"); do git ls-files -s "$h"; done; } | sha256sum | cut -d' ' -f1; }
for p in $ports; do
	d=build/ports/$p
	[ -d "$d" ] || continue
	if [ "$(cat "$d/ci-hash" 2> /dev/null)" = "$(hash_of "$p")" ]; then
		# shellcheck disable=SC2046
		find "ports/$p" $(headers_of "$p") tools/port.sh tools/velos-cc tools/velos-c++ -exec touch -d 2000-01-01 {} +
	else
		rm -f "$d/installed"
	fi
done
# a cache from before the cleanup below kept cxx and host-m4: build them again once a port that reads them has to be built
for p in $(echo "$cxx" | tr '|' ' '); do
	[ -e "build/ports/$p/installed" ] || [ -d build/ports/llvm/build/cxx ] || rm -f build/ports/llvm/installed
done
[ -e build/ports/libtool/installed ] || [ -d build/ports/autoconf/build/host-m4 ] || rm -f build/ports/autoconf/installed
stamps=$(for p in $want; do echo "build/ports/$p/installed"; done)
for p in $ports; do [ -d "build/ports/$p" ] || mkdir -p "build/ports/$p"; hash_of "$p" > "build/ports/$p/ci-hash"; done
# a port still to build gets a stamp older than its recipe: with none, make may take those built on it as up to date
for p in $ports; do [ -e "build/ports/$p/installed" ] || touch -d 1990-01-01 "build/ports/$p/installed"; done
# first, on their own: make rebuilds what depends on a file that was missing when it started, whatever the date it gets
for h in $(headers_of sdl2) $(headers_of qt); do echo "build/sysroot/include/velos/${h##*/}"; done | sort -u | xargs make || exit 1
# shellcheck disable=SC2086
timeout "$limit" make -k -j"$(nproc)" $stamps
made=$?
for p in $ports; do [ ! "build/ports/$p/installed" -ot "ports/$p/recipe" ] || rm -f "build/ports/$p/installed"; done
missing=
for p in $want; do
	if [ -e "build/ports/$p/installed" ]; then # only an unfinished build is worth its space, and what other ports read:
		# llvm's libc++ (cxx) and autoconf's m4 (host-m4)
		find "build/ports/$p/build" -mindepth 1 -maxdepth 1 ! -name cxx ! -name host-m4 -exec rm -rf {} + 2> /dev/null
	else missing="$missing $p"; fi
done
[ "$made" = 0 ] && [ -z "$missing" ] && echo "ci-ports: all built" && exit 0
echo "ci-ports: not built yet:${missing:- a new build of one that was built before (make: $made)}"
exit 1
