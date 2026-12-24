#!/bin/sh
# Makes an update folder (DESIGN.md, M36b): the kernel as kernel-<version>, and a manifest that names it
# with its SHA-512 and size, signed with <key> (the update key: an OpenSSL ed25519 private key, as tools/repo.sh signs
# the index). [keys dir]: a key list (tools/keys.sh) the update carries, so devices take a rotation or revocation (M46b).
# SET=dir: a signed set (tools/bootset.sh, of the same version) for machines with Secure Boot goes with it (M36f).
# usage: update.sh <key> <out> <kernel> <version> [keys dir]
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
	[ -z "${SET:-}" ] || for f in limine.efi limine.conf kernel vboot.efi; do
		cp "$SET/$f" "$out/set-$version-$f"
		echo "set $f $(sha512sum < "$SET/$f" | cut -d' ' -f1)"
	done
} > "$out/manifest"
openssl pkeyutl -sign -rawin -inkey "$key" -in "$out/manifest" -out "$out/manifest.sig"
if [ $# -ge 5 ]; then cp "$5/keys" "$5/keys.sig" "$out/"; fi
