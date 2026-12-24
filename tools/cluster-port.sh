#!/bin/sh
# make repo CLUSTER=1 (M57b): builds the port $1 as tools/port.sh does, but on whichever machine of the cluster has room (vcluster,
# M57a), or takes it from the cache. $2...: the ports it is built against.
# What it is built from goes into one tar file, the same bytes for the same inputs; its hash names the result in
# $CLUSTER_CACHE. The build runs in /tmp/velos-build/<port> on every machine, since paths end up in programs.
# llvm and qt are too big for one machine: they build here and send each compile away (tools/cluster-cc). CLUSTER_LOCAL=1:
# all of it on this machine, without vcluster, in the same place and with the same cache.
set -eu
name=$1
shift
cache=${CLUSTER_CACHE:-$HOME/.cache/velos-ports} here=$(pwd) dir=build/ports/$name
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
trap 'exit 1' INT TERM
same="--sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner --format=gnu"

. "ports/$name/recipe"
# only what tools/port.sh does up to there: fetches. (An option in it would make every port look out of date once)
sed '/^mkdir -p \$2/,$d' tools/port.sh > "$t/fetch"
sh "$t/fetch" "$name" "$dir/root"
case ${url:-} in
'') : > "$t/source.tar" ;;
*.git) git -C "$dir/tree" archive --prefix=x/ "$commit" > "$t/source.tar" ;;
*) cp "$dir/source.tar" "$t/source.tar" ;;
esac

# of the ports it needs: what they installed, and what recipes take from their build
all=" " # with what those were built against: a header of one includes the next one's
todo=$*
while set -- $todo; [ $# -gt 0 ]; do
	d=$1; shift; todo=$*
	case $all in *" $d "*) continue ;; esac
	all="$all$d "
	todo="$todo $(sed -n "s/^cluster_needs=//p" "build/ports/$d/needs" 2>/dev/null || true)"
done
set -- tools/port.sh tools/velos-cc tools/velos-c++ "ports/$name" build/sysroot
[ ! -d ports/compat ] || set -- "$@" ports/compat
for d in $all; do
	[ "$d" = llvm ] || set -- "$@" "build/ports/$d/root" # its compiler is not used, only libc++
	for p in recipe build/cxx build/sdk build/host-m4/src/m4; do
		[ ! -e "build/ports/$d/$p" ] || set -- "$@" "build/ports/$d/$p"
	done
done
case $name in
autoconf) set -- "$@" build/ports/m4/tree ;; # it builds an m4 of its own
dropbear|netsurf) set -- "$@" user ;;
esac
tools=$(clang --version | head -n 1; ld.lld --version)
cat > "$t/env" <<END
name='$name'
tools='$tools'
export PORT_CC='$PORT_CC' PORT_LD='$PORT_LD' PORT_CRT='$PORT_CRT' PORT_LIBS='$PORT_LIBS' SOURCE_DATE_EPOCH=$SOURCE_DATE_EPOCH LC_ALL=C TZ=UTC
END
cat > "$t/build" <<'END'
set -eu
. ./env
[ "$(clang --version | head -n 1; ld.lld --version)" = "$tools" ] || { echo "$(uname -n) has another clang or lld than the machine that asks"; exit 1; }
job=$(pwd) d=/tmp/velos-build/$name
mkdir -p -m 1777 /tmp/velos-build
if ! mkdir "$d" 2> /dev/null; then # left by a build that was cut off, or one that runs
	[ -O "$d" ] && ! kill -0 "$(cat "$d/pid")" 2> /dev/null && rm -rf "$d" && mkdir "$d" || { echo "$d is in use"; exit 1; }
fi
echo $$ > "$d/pid"
trap 'cd /; rm -rf "$d"' EXIT
cd "$d"
tar -xf "$job/in.tar"
mkdir -p "build/ports/$name/tree"
if [ -s "$job/source.tar" ]; then
	tar -xf "$job/source.tar" -C "build/ports/$name/tree" --strip-components=1
	mv "$job/source.tar" "build/ports/$name/source.tar"
fi
url= sha256= commit=
. "ports/$name/recipe"
echo "$url $commit $sha256" > "build/ports/$name/fetched"
export VELOS_SYSROOT="$d/build/sysroot"
[ -z "${CLUSTER_CC:-}" ] || sed -i "s|^exec .cc |[ -n \"\$link\" ] \|\| exec sh $CLUSTER_CC \$cc \"\$@\"\n&|" tools/velos-cc # here only
umask 022
env -u HOME sh tools/port.sh "$name" "build/ports/$name/root" > "$job/log" 2>&1 < /dev/null || { tail -n 40 "$job/log"; exit 1; }
cd "build/ports/$name"
keep=
for p in root recipe build/cxx build/sdk build/host-m4/src/m4; do [ ! -e "$p" ] || keep="$keep $p"; done
tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner --format=gnu -cf "$job/out.tar" $keep
END
tar $same -cf "$t/in.tar" "$@"
key=$(cd "$t" && sha256sum in.tar source.tar env build | sha256sum | cut -c1-64)
if [ -f "$cache/$key.tar" ]; then
	echo "$name: from the cache"
else
	mkdir -p "$cache"
	cd "$t"
	case ${CLUSTER_LOCAL:-}$name in
	llvm|qt) CLUSTER_CC=$here/tools/cluster-cc OMP_NUM_THREADS=${CLUSTER_JOBS:-64} sh build ;; # what nproc says
	1*) sh build ;;
	*) ${VCLUSTER:-vcluster} run -n clang -c "${CLUSTER_CPUS:-4}" -i in.tar -i source.tar -i env -i build -o out.tar sh build ;;
	esac
	cd "$here"
	cp "$t/out.tar" "$cache/$key.$$" && mv "$cache/$key.$$" "$cache/$key.tar"
fi
for p in root recipe build/cxx build/sdk; do rm -rf "${dir:?}/$p"; done
tar -xf "$cache/$key.tar" -C "$dir"
echo "cluster_needs=$(echo $all)" > "$dir/needs"
