#!/bin/sh
# Builds the port ports/$1 from its recipe into $2 (DEVELOPMENT.md, "Add a port"). The Makefile
# passes the compiler and linker: PORT_CC, PORT_LD, PORT_CRT (start-up object), PORT_LIBS.
set -eu
name=$1 out=$2
url= sha256= commit= src=. skip= cflags=
. ports/$name/recipe
dir=build/ports/$name
tree=$dir/tree

# Fetch once per pinned version: a git commit, or a tarball that must match its sha256.
if [ "$(cat $dir/fetched 2>/dev/null)" != "$url $commit $sha256" ]; then
	rm -rf $dir
	mkdir -p $tree
	case $url in
	*.git)
		[ -n "$commit" ] || { echo "$name: a git port needs a commit" >&2; exit 1; }
		git clone -q "$url" $tree
		git -C $tree -c advice.detachedHead=false checkout -q "$commit" ;;
	*)
		curl -fL -o $dir/source.tar "$url"
		echo "$sha256  $dir/source.tar" | sha256sum -c --quiet
		tar -xf $dir/source.tar -C $tree --strip-components=1 ;;
	esac
	echo "$url $commit $sha256" > $dir/fetched
fi

compile() {
	$PORT_CC $cflags -I$tree/$src -c "$1" -o $dir/obj/$(basename "$1" .c).o
}

rm -rf $dir/obj
mkdir -p $dir/obj
for f in $tree/$src/*.c; do
	base=$(basename $f) skipped=
	set -f # skip holds patterns, not files here
	for p in $skip; do case $base in $p) skipped=1;; esac; done
	set +f
	[ -n "$skipped" ] || compile $f
done
for f in ports/$name/*.c; do
	if [ -e "$f" ]; then compile $f; fi
done
$PORT_LD $PORT_CRT $dir/obj/*.o $PORT_LIBS -o $out
