#!/bin/sh
# Makes a signed set (M36f): what a machine with Secure Boot starts, and what its updates are. The config names the kernel by
# its BLAKE2B hash, Limine has the config's enrolled, and Limine and vboot are signed. SBSIGN is the sbsign program, KEY and CERT
# the vendor's (PEM); without them the set is not signed, for tests without Secure Boot. CMDLINE: added to every entry.
# usage: bootset.sh <out dir> <version> <kernel> <vboot.efi> <limine dir>
set -eu
out=$1 version=$2 kernel=$3 vboot=$4 limine=$5
mkdir -p "$out"
cp "$kernel" "$out/kernel"
path="boot():/EFI/vel/v$version/kernel#$(b2sum "$kernel" | cut -d' ' -f1)"
{
	printf 'timeout: 2\ndefault_entry: 1\n'
	for entry in "VEL OS:" "VEL OS (text mode):text" "VEL OS recovery:recovery"; do # the last one needs a recovery partition
		printf '\n/%s\n    protocol: limine\n    path: %s\n    kaslr: yes\n    cmdline: %s\n' "${entry%%:*}" "$path" "${entry#*:} ${CMDLINE:-}"
	done
} > "$out/limine.conf"
cp "$limine/BOOTX64.EFI" "$out/limine.efi"
cp "$vboot" "$out/vboot.efi"
"$limine/limine" enroll-config "$out/limine.efi" "$(b2sum "$out/limine.conf" | cut -d' ' -f1)" > /dev/null
[ -z "${SBSIGN:-}" ] || for f in limine vboot; do
	"$SBSIGN" --key "$KEY" --cert "$CERT" --output "$out/$f.signed" "$out/$f.efi" > /dev/null
	mv "$out/$f.signed" "$out/$f.efi"
done
