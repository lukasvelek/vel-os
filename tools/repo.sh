#!/bin/sh
# Makes a package repository (DESIGN.md, "How M25 works"): static files in <repo>, the packages
# from each <package dir> (tools/pack.sh's <out>), an index with each one's .PKGINFO plus its size
# and SHA-512, and index.sig, the index's ed25519 signature by <key> (an OpenSSL private key).
# usage: repo.sh <key> <repo> <package dir>...
set -eu
key=$1 repo=$2
shift 2
rm -rf "$repo"
mkdir -p "$repo"
for dir; do
	pkg=$(ls "$dir"/*.vpkg)
	cp "$pkg" "$repo/"
	cat "$dir/.PKGINFO"
	echo "size = $(wc -c < "$pkg")"
	echo "sha512 = $(sha512sum < "$pkg" | cut -d' ' -f1)"
	echo
done > "$repo/index"
openssl pkeyutl -sign -rawin -inkey "$key" -in "$repo/index" -out "$repo/index.sig"
