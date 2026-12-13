#!/bin/sh
# Makes an update folder (DESIGN.md, M36b): the kernel as kernel-<version>, and a manifest that names it
# with its SHA-512 and size, signed with <key> (an OpenSSL ed25519 private key, as tools/repo.sh signs the index).
# usage: update.sh <key> <out> <kernel> <version>
set -eu
key=$1 out=$2 kernel=$3 version=$4
mkdir -p "$out"
cp "$kernel" "$out/kernel-$version"
{
	echo "version $version"
	echo "date $(date +%s)"
	echo "file kernel-$version"
	echo "kernel $(sha512sum < "$kernel" | cut -d' ' -f1)"
	echo "size $(wc -c < "$kernel")"
} > "$out/manifest"
openssl pkeyutl -sign -rawin -inkey "$key" -in "$out/manifest" -out "$out/manifest.sig"
