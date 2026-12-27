#!/bin/sh
# Everything a release consists of, in out/ (M48): the ISO, the USB image, the signed update files, the changelog and the
# checksums. usage: release.sh <version, such as v1.0>   (.github/workflows/release.yml runs it for a tag)
set -eu
version=$1
rm -rf out; mkdir -p out
export OS_RELEASE="$version" # not git describe: a canary and its release can be tags of one commit
make -j"$(nproc)"
make iso repo
mv build/vel-os.iso "out/vel-os-$version.iso"
case $version in
*-*) ;; # a canary: the public repository stays the last release's, which this ISO could not install from
*) make iso-net; mv build/vel-os-net.iso "out/vel-os-$version-net.iso" ;; # small: the installer downloads the packages
esac
xz -T0 -3 -c build/vel-os.img > "out/vel-os-$version-usb.img.xz" # written to a stick, it runs from it and keeps changes
tar -cf out/update.tar -C build/repo update
sh tools/changelog.sh > out/CHANGELOG.md
(cd out && sha256sum vel-os-* update.tar > SHA256SUMS)
ls -la out
