#!/bin/sh
# Writes the meson cross file for a port (its recipe calls it in the build directory): velos-cc, and pkg-config for the
# libraries of the ports named, which it finds where they were built.
# usage: meson-cross.sh <file> <ports directory> <port>...
set -eu
out=$1 ports=$2
shift 2
dirs= inc= lib=
for p; do
	r=$(cd "$ports/$p/root/usr" && pwd)
	dirs=$dirs:$r/lib/pkgconfig inc="$inc'-I$r/include', " lib="$lib'-L$r/lib', "
done
arch=${VELOS_ARCH:-x86_64}
cat > "$out.new" << END
[binaries]
c = 'velos-cc'
cpp = 'velos-c++'
ar = 'ar'
strip = 'strip'
pkg-config = ['pkg-config', '--define-prefix']
[built-in options]
c_args = ['-w', ${inc}]
cpp_args = ['-w', ${inc}]
c_link_args = [${lib}]
cpp_link_args = [${lib}]
[properties]
pkg_config_libdir = '${dirs#:}'
needs_exe_wrapper = true
[host_machine]
system = 'velos'
cpu_family = '$arch'
cpu = '$arch'
endian = 'little'
END
cmp -s "$out.new" "$out" || mv "$out.new" "$out"
