#!/bin/sh
# M57b: ports built as jobs give the same bytes wherever they are built, and nothing is built twice. Two "nodes" that are
# folders here, no SSH (tools/cluster-local-test.sh tests vcluster itself). Writes to a copy of the tree, not to build/.
# usage: cluster-build-test.sh [port...]   (with none: a few small ones, one of each kind)
set -eu
cd "$(dirname "$0")/.."
here=$(pwd) ports=${*:-zlib ncurses less libpng dropbear ninja}
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
trap 'exit 1' INT TERM
fail() { echo "cluster-build-test: FAILED: $1"; exit 1; }
cc -O2 -w -Iuser/monocypher user/vcluster.c user/monocypher/monocypher.c -o "$t/vcluster"
export VCLUSTER="$t/vcluster" VCLUSTER_DIR="$t/a" CLUSTER=1
export VCLUSTER_SSH="HOME=$t/\$1; export HOME; exec $t/vcluster serve"
mkdir -p "$t/a" "$t/b" "$t/one" "$t/two"
echo "one x" > "$t/a/nodes"; echo "two x" > "$t/b/nodes"

copy() # a tree with links to what isn't built here
{
	mkdir -p "$1/build/ports"
	for f in Makefile kernel.mk aarch64.mk tools ports user kernel linker.ld root docs; do [ ! -e "$f" ] || ln -s "$here/$f" "$1/$f"; done
	ln -s "$here/build/sysroot" "$1/build/sysroot"
	for p in build/ports/*/; do
		p=$(basename "$p")
		case " $ports " in
		*" $p "*) mkdir -p "$1/build/ports/$p"
			for f in tree source.tar fetched; do [ ! -e "build/ports/$p/$f" ] || ln -s "$here/build/ports/$p/$f" "$1/build/ports/$p/$f"; done ;;
		*) ln -s "$here/build/ports/$p" "$1/build/ports/$p" ;;
		esac
	done
}
make_ports() # tree, cache: builds them there, packed
{
	set --  "$1" "$2" $(for p in $ports; do echo "build/ports/$p/pkg/.PKGINFO"; done)
	dir=$1 CLUSTER_CACHE=$2; export CLUSTER_CACHE
	shift 2
	for p in build/ports/*/installed; do case " $ports " in *" $(basename "$(dirname "$p")") "*) ;; *) set -- "$@" -o "$p" ;; esac; done # as they are
	make -C "$dir" -j4 -o build/sysroot/lib/libc.a CLUSTER=1 "$@" > "$t/log" 2>&1 || { tail -30 "$t/log"; fail "the build in $dir"; }
}
sums() { (cd "$1/build/ports" && for p in $ports; do sha256sum "$p"/pkg/*.vpkg; done); }

copy "$t/x"; copy "$t/y"
start=$(date +%s)
make_ports "$t/x" "$t/cx"; first=$(($(date +%s) - start))
sleep 1 # another second: a clock in the output would show
VCLUSTER_DIR=$t/b; make_ports "$t/y" "$t/cy"
sums "$t/x" > "$t/x.sums"; sums "$t/y" > "$t/y.sums"
cmp -s "$t/x.sums" "$t/y.sums" || { diff "$t/x.sums" "$t/y.sums" || true; [ -z "${KEEP:-}" ] || cp -r "$t/x/build/ports" "$t/y/build/ports" "$KEEP"; fail "two nodes made different packages"; }

rm -rf "$t/y"; copy "$t/y"
start=$(date +%s)
make_ports "$t/y" "$t/cx"
again=$(($(date +%s) - start))
[ "$(grep -c "from the cache" "$t/log")" = "$(echo $ports | wc -w)" ] || fail "something was built again"
sums "$t/y" | cmp -s - "$t/x.sums" || fail "the cache"

# single compiles sent away give what a compile here gives
cat > "$t/a.c" <<'END'
#include <stdio.h>
#include "a.h"
int main(void) { return printf("%s %d " WORD "\n", __FILE__, __LINE__); }
END
echo '#include <limits.h>' > "$t/a.h"
cd "$t"
export VELOS_SYSROOT=$here/build/sysroot
sh "$here/tools/velos-cc" -O2 -DWORD='"two words"' -MD -MF here.d -MT x.o -c a.c -o here.o
sed "s|^exec .cc |[ -n \"\$link\" ] \|\| exec sh $here/tools/cluster-cc \$cc \"\$@\"\n&|" "$here/tools/velos-cc" > away
sh away -O2 -DWORD='"two words"' -MD -MF there.d -MT x.o -c a.c -o there.o
cmp here.o there.o && cmp here.d there.d || fail "a compile sent away"
ls two/store | grep -q . || fail "the compile did not go away"
! sh away -DWORD=1 -c a.c -o bad.o 2> why && grep -q "error" why || fail "a compile with an error"
echo "cluster-build-test: passed: $(echo $ports | wc -w) ports in $first s, the same bytes on both; from the cache in $again s"
