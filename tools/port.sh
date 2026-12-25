#!/bin/sh
# Builds the port ports/$1 from its recipe into the root $2: what it installs there is copied into
# VEL OS's root filesystem (DEVELOPMENT.md, "Add a port"). The Makefile passes the compiler and
# linker for simple ports: PORT_CC, PORT_LD, PORT_CRT (start-up object), PORT_LIBS; and VELOS_SYSROOT
# (plus VELOS_CXX_ROOT once libc++ is built) for tools/velos-cc, which ports with a build() use.
set -eu
name=$1
url= sha256= commit= src=. skip= cflags= libs=
. ports/$name/recipe
# sources and build directories: PORTS_DIR, if set, puts them somewhere faster than build/ (on WSL,
# the Linux side rather than /mnt/c: big ports like llvm build many times faster there)
dir=${PORTS_DIR:-build/ports}/$name
tree=$dir/tree

# Fetch once per pinned version: a git commit, or a tarball that must match its sha256. A recipe without a url
# (M39a: fonts) fetches its own files in build().
mkdir -p $tree
if [ -n "$url" ] && [ "$(cat $dir/fetched 2>/dev/null)" != "$url $commit $sha256" ]; then
	rm -rf $dir
	mkdir -p $tree
	case $url in
	*.git)
		[ -n "$commit" ] || { echo "$name: a git port needs a commit" >&2; exit 1; }
		git clone -q "$url" $tree
		git -C $tree -c advice.detachedHead=false checkout -q "$commit" ;;
	*)
		other=build/ports/$name/source.tar # the build for the other cpu (M44) may have it
		if echo "$sha256  $other" | sha256sum -c --quiet 2> /dev/null; then cp $other $dir/; else curl -fL -o $dir/source.tar "$url"; fi
		echo "$sha256  $dir/source.tar" | sha256sum -c --quiet
		tar -xf $dir/source.tar -C $tree --strip-components=1 ;;
	esac
	echo "$url $commit $sha256" > $dir/fetched
fi
mkdir -p $2 # after fetching, which may have emptied build/ports/<name>
out=$(cd $2 && pwd)

# A port with its own build system: the recipe's build() runs in build/ports/<name>/build (kept
# between builds, so they are incremental) and installs into $DESTDIR. velos-cc and velos-c++ are on
# the PATH; $tree is the absolute path of the sources, $ports of a copy of ports/<name>.
if type build 2>/dev/null | grep -q function; then
	tree=$(cd $tree && pwd)
	# the compilers and the recipe's directory, copied next to the build: cmake and ninja keep their
	# absolute paths, which then stay the same however the repository's path is spelled (WSL takes
	# /mnt/c/Users and /mnt/c/users alike)
	mkdir -p $dir/build $dir/bin $dir/recipe
	cp -p tools/velos-cc tools/velos-c++ $dir/bin/ # -p: an unchanged file must not look new to make or ninja
	chmod +x $dir/bin/velos-cc $dir/bin/velos-c++ # git has them as plain files
	if [ "${VELOS_ARCH:-x86_64}" != x86_64 ]; then # the host's strip knows its own cpu only: velos-cc links without symbols instead
		printf '#!/bin/sh\n[ "$1" = -o ] && exec cp -f "$3" "$2"\nexit 0\n' > $dir/bin/strip && chmod +x $dir/bin/strip
	fi
	cp -Rp ports/$name/. $dir/recipe/
	ports=$(cd $dir/recipe && pwd)
	export VELOS_REPO=$(pwd) DESTDIR=$out PATH="$(cd $dir/bin && pwd):$PATH" JOBS=$(nproc)
	cd $dir/build
	build
	exit
fi

compile() {
	$PORT_CC $cflags -I$tree/$src -c "$1" -o $dir/obj/$(basename "$1" .c).o
}

rm -rf $dir/obj
mkdir -p $dir/obj $out/bin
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
$PORT_LD $PORT_CRT $dir/obj/*.o $libs $PORT_LIBS -o $out/bin/$name
