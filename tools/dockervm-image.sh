#!/bin/sh
# The Linux of dockervm (M60b, user/dockervm.c) from Alpine's kernel and packages and Docker's own static programs: kernel, initrd
# and root.img in DIR, and Docker's client with Compose in DIR/bin. Needs no root; apk checks the packages' signatures.
# usage: dockervm-image.sh DIR MINIROOTFS.tar.gz DOCKER.tgz DOCKER-COMPOSE
set -eu
out=$1 mini=$2 docker=$3 compose=$4 here=$(cd "$(dirname "$0")" && pwd)/dockervm
root=$out/root
rm -rf "$root" "$out/early"
mkdir -p "$root" "$out/early/bin" "$out/early/root" "$out/early/proc" "$out/early/dev" "$out/bin"
tar -C "$root" -xzf "$mini"
cp /etc/resolv.conf "$root/etc/resolv.conf"
unshare -r chroot "$root" /sbin/apk add --no-cache --no-scripts linux-virt busybox-static kmod iptables ip6tables e2fsprogs iproute2-minimal ca-certificates > "$out/apk.log" 2>&1 || { tail -5 "$out/apk.log"; exit 1; }
tar -C "$root/usr/bin" --strip-components=1 -xzf "$docker"
mv "$root/usr/bin/docker" "$out/bin/docker"
cp "$compose" "$out/bin/docker-compose"
chmod 755 "$out/bin/docker-compose"
cp "$here/init" "$root/init"
cp "$here/vel-proxy" "$root/usr/bin/vel-proxy"
chmod 755 "$root/init" "$root/usr/bin/vel-proxy"
mkdir -p "$root/old"
release=$(ls "$root/lib/modules")
unshare -r chroot "$root" /sbin/depmod "$release"
mv "$root/boot/vmlinuz-virt" "$out/kernel"
rm -rf "$root/boot" "$root/var/cache/apk"

# what it takes to mount the disk: the kernel has no driver built in
cp "$root/bin/busybox.static" "$out/early/bin/busybox"
modules="virtio_pci virtio_blk virtio_net ext4 overlay"
unshare -r chroot "$root" /sbin/modprobe -a -D -S "$release" $modules | sed -n 's/^insmod //p' | awk '!seen[$0]++' > "$out/list"
n=100
while read -r m; do
	n=$((n + 1))
	case $m in *.gz) gzip -dc "$root$m" ;; *.zst) zstd -dcq "$root$m" ;; *) cat "$root$m" ;; esac > "$out/early/$n.ko"
done < "$out/list"
cat > "$out/early/init" << 'END'
#!/bin/busybox sh
/bin/busybox mount -t devtmpfs dev /dev
for m in /*.ko; do /bin/busybox insmod "$m"; done
i=0; while [ ! -b /dev/vda ] && [ $i -lt 100 ]; do /bin/busybox sleep 0.1; i=$((i + 1)); done
/bin/busybox mount -o ro /dev/vda /root
exec /bin/busybox switch_root /root /init
END
chmod 755 "$out/early/init"
(cd "$out/early" && find . | cpio -o -H newc --quiet -R 0:0 | gzip -9) > "$out/initrd"

size=$(du -sm "$root" | cut -f1)
rm -f "$out/root.img"
truncate -s $((size * 5 / 4 + 16))M "$out/root.img"
tar --owner=0 --group=0 --numeric-owner -C "$root" -cf "$out/root.tar" .
mke2fs -q -F -t ext4 -O ^has_journal -m 0 -d "$out/root.tar" "$out/root.img"
rm -rf "$out/root.tar" "$out/early" "$out/list"
ls -l "$out"
