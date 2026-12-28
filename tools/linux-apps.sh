#!/bin/sh
# A Linux tree for /compat/linux (M50c) from Ubuntu's or Debian's own packages and everything they need, for desktop
# programs. Runs on such a system (WSL is one), needs no root and changes nothing on it; apt checks the archive's
# signatures. The packages stay in build/linux-debs. usage: linux-apps.sh DIR PACKAGE...
set -eu
root=$1
shift
debs=${LINUX_DEBS:-build/linux-debs}
mkdir -p "$debs/partial" "$debs/none/partial" "$root/usr/bin" "$root/usr/sbin" "$root/usr/lib" "$root/usr/lib64" "$root/etc" "$root/var/cache"
debs=$(cd "$debs" && pwd)
for d in bin sbin lib lib64; do ln -sfn usr/$d "$root/$d"; done
apt() { apt-get install -y --no-install-recommends -o Dir::State::status=/dev/null -o Dir::Cache::archives="$debs" -o Debug::NoLocking=1 "$@"; }
# (apt lists only what it doesn't have yet, so it looks at an empty folder)
apt --print-uris -o Dir::Cache::archives="$debs/none" "$@" | sed -n "s/^'[^']*' \([^ ]*\) .*/\1/p" > "$debs/list"
[ -s "$debs/list" ]
apt --download-only "$@" > "$debs/log" 2>&1 || { tail -5 "$debs/log" >&2; exit 1; }
while read -r deb; do dpkg-deb --fsys-tarfile "$debs/$deb" | tar -C "$root" -x --keep-directory-symlink --no-same-owner; done < "$debs/list"
# what the packages' install scripts would have done, by the tree's own programs
cat > "$root/setup" <<'EOF'
lib=/usr/lib/x86_64-linux-gnu
run() { [ ! -x "$1" ] || "$@" || echo "linux-apps: $1 failed" >&2; }
run /usr/bin/glib-compile-schemas /usr/share/glib-2.0/schemas
run $lib/glib-2.0/glib-compile-schemas /usr/share/glib-2.0/schemas
mkdir -p $lib/gdk-pixbuf-2.0/2.10.0
run $lib/gdk-pixbuf-2.0/gdk-pixbuf-query-loaders --update-cache
run $lib/libgtk-3-0t64/gtk-query-immodules-3.0 --update-cache
run $lib/glib-2.0/gio-querymodules $lib/gio/modules
run /usr/bin/update-mime-database /usr/share/mime
run /usr/bin/fc-cache
run /usr/bin/dbus-uuidgen --ensure=/etc/machine-id
# Java's own list of certificates. shortcut: one whose file name is not ASCII (a Hungarian one) is left out, which Java says
jar=/usr/share/ca-certificates-java/ca-certificates-java.jar
[ ! -e $jar ] || for java in /usr/lib/jvm/java-*/bin/java; do
    mkdir -p /etc/ssl/certs/java
    for c in /usr/share/ca-certificates/*/*.crt; do echo "+$c"; done | "$java" -jar $jar -storepass changeit > /dev/null || echo "linux-apps: no certificates for $java" >&2
    break
done
[ ! -d /usr/share/ca-certificates ] || { mkdir -p /etc/ssl/certs; cat /usr/share/ca-certificates/*/*.crt > /etc/ssl/certs/ca-certificates.crt; }
exit 0
EOF
# programs that only know ALSA play through PulseAudio too, which pulsed stands in for
if ls "$root"/usr/lib/*/alsa-lib/libasound_module_pcm_pulse.so > /dev/null 2>&1; then
    printf 'pcm.!default { type pulse }\nctl.!default { type pulse }\n' > "$root/etc/asound.conf"
fi
[ -x "$root/usr/bin/sh" ] || cp -L /bin/sh "$root/usr/bin/sh"
mkdir -p "$root/proc" # Java finds its libraries through it. Not to stay: it would hide VEL OS's own
unshare -rm sh -c 'mount --rbind /proc "$1/proc"; /sbin/ldconfig -r "$1"; chroot "$1" /usr/bin/sh /setup' - "$root"
rm "$root/setup"
rmdir "$root/proc"
# absolute links would lead into VEL OS's own tree
find "$root" -type l -lname '/*' | while IFS= read -r l; do
    ln -sfn "$(realpath -ms --relative-to="$(dirname "$l")" "$root$(readlink "$l")")" "$l"
done
