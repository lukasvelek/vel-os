#!/bin/sh
# Makes a key list (M46b, user/keys.h): <out>/keys names the package and update keys and the revoked ones by their
# public halves (hex), with a serial; <out>/keys.sig is its ed25519 signature by the root key. Keys are OpenSSL
# private key files; only the root key signs, the others give their public halves.
# usage: keys.sh <root key> <out> <serial> <package key> <update key> [revoked key...]
set -eu
root=$1 out=$2 serial=$3 package=$4 update=$5
shift 5
pub() { openssl pkey -in "$1" -pubout -outform DER | tail -c 32 | od -An -v -tx1 | tr -d ' \n'; }
mkdir -p "$out"
{
	echo "serial $serial"
	echo "package $(pub "$package")"
	echo "update $(pub "$update")"
	for k; do echo "revoked $(pub "$k")"; done
} > "$out/keys"
openssl pkeyutl -sign -rawin -inkey "$root" -in "$out/keys" -out "$out/keys.sig"
