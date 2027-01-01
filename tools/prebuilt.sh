#!/bin/sh
# make PREBUILT=<address or directory of a repository>: takes the port from its package there instead of building it, if the
# package was built from the recipe that is here (its "build", tools/port-id.sh) and so was everything it is built on.
# Otherwise it builds the port as tools/port.sh does. A port whose sources are here (build/ports) stays one that is built here.
# The index must be signed by PREBUILT_KEY (64 hex digits, as /etc/vpkg.pub); only a directory of one's own may do without.
# usage: prebuilt.sh <name> <root> <port it is built on>...   (the environment of tools/port.sh)
set -eu
name=$1 root=$2
shift 2
ports=$(dirname "$(dirname "$root")") # build/ports
dir=$ports/$name
got=$(dirname "$ports")/prebuilt

get() # file, where to
{
	case $PREBUILT in
	*://*) curl -fsSL --retry 3 -o "$2" "$PREBUILT/$1" ;;
	*) cp "$PREBUILT/$1" "$2" ;;
	esac || { echo "prebuilt: cannot get $PREBUILT/$1" >&2; exit 1; }
}

# the index, once an hour; the ports of one make ask for it at the same time
index()
{
	mkdir -p "$got"
	exec 9> "$got/lock"
	flock 9
	if [ "$(cat "$got/from" 2> /dev/null)" != "$PREBUILT ${PREBUILT_KEY:-}" ] || [ -z "$(find "$got/index" -mmin -60 2> /dev/null)" ]; then
		get index "$got/index.new"
		if [ -n "${PREBUILT_KEY:-}" ]; then
			get index.sig "$got/index.sig"
			# the key as OpenSSL reads it: a DER header, then its 32 bytes
			python3 -c 'import sys; sys.stdout.buffer.write(bytes.fromhex(sys.argv[1]))' "302a300506032b6570032100$PREBUILT_KEY" > "$got/key.der"
			openssl pkeyutl -verify -rawin -pubin -keyform DER -inkey "$got/key.der" -in "$got/index.new" -sigfile "$got/index.sig" > /dev/null 2>&1 \
				|| { echo "prebuilt: $PREBUILT's index is not signed by PREBUILT_KEY" >&2; exit 1; }
		else
			case $PREBUILT in *://*) echo "prebuilt: PREBUILT_KEY must name the key that signs $PREBUILT" >&2; exit 1 ;; esac
		fi
		mv "$got/index.new" "$got/index"
		echo "$PREBUILT ${PREBUILT_KEY:-}" > "$got/from"
	fi
	exec 9>&-
}

field() { awk -v RS= -v FS='\n' -v n="name = $1" -v k="$2 = " '$1 == n { for (i = 2; i <= NF; i++) if (index($i, k) == 1) print substr($i, length(k) + 1) }' "$got/index"; }

same() { [ "$(field "$1" build)" = "$(sh tools/port-id.sh "ports/$1")" ]; }

# The sources of $1, a tarball, as tools/port.sh gets them. With none there it would empty build/ports/$1 first, and with it
# the package that make has already packed, or is packing now
sources()
{
	(
		. "ports/$1/recipe"
		mkdir -p "$ports/$1/tree"
		curl -fL --retry 3 -o "$ports/$1/source.tar" "$url"
		echo "$sha256  $ports/$1/source.tar" | sha256sum -c --quiet
		tar -xf "$ports/$1/source.tar" -C "$ports/$1/tree" --strip-components=1
		echo "$url  $sha256" > "$ports/$1/fetched" # no commit between them
	)
}

# Builds $1 here and installs it into $2. What a port reads from another one's build and not from what that installed is in no
# package, so then that one is built here too, beside its package: llvm's libc++, autoconf's m4, m4's sources
build()
{
	case $1 in
	cmake|gdb|harfbuzz|mupdf|ninja|qt|mesa|rust|swift) needs=llvm ;;
	libtool|automake) needs=autoconf ;;
	autoconf) needs=m4 ;;
	*) needs= ;;
	esac
	set -- "$1" "$2" $needs # not a variable: the build() below sets those anew
	if [ $# = 3 ]; then
		(
			flock 8
			if [ "$(cat "$ports/$3/prebuilt" 2> /dev/null)" = package ]; then
				echo "prebuilt: $1 needs $3's own build, not only its package"
				sources "$3"
				build "$3" "$ports/$3/own"
				rm -rf "$ports/$3/own" # the package has the same
				echo both > "$ports/$3/prebuilt" # the same recipe: what is built on it can still be taken
			fi
		) 8> "$ports/$3.lock"
	fi
	sh tools/port.sh "$1" "$2"
}

why=
if [ -d "${PORTS_DIR:-$ports}/$name/tree" ]; then
	why="its sources are here"
else
	index
	same "$name" || why="no package of this recipe"
	for d in "$@"; do
		[ -e "$ports/$d/prebuilt" ] && same "$d" || why="$d was built here"
	done
fi
if [ -n "$why" ]; then
	echo "prebuilt: building $name ($why)"
	rm -f "$dir/prebuilt"
	build "$name" "$root"
	exit
fi
file=$name-$(field "$name" version).vpkg
rm -rf "$root" "$dir/prebuilt"
mkdir -p "$root"
get "$file" "$dir/$file"
echo "$(field "$name" sha512)  $dir/$file" | sha512sum -c --quiet || { rm "$dir/$file"; echo "prebuilt: $file is not the one in the index" >&2; exit 1; }
tar -xzf "$dir/$file" -C "$root" --no-same-owner -m --exclude=.PKGINFO
rm "$dir/$file"
echo package > "$dir/prebuilt"
echo "prebuilt: $file"
