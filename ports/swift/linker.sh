#!/bin/sh
# How swiftc and SwiftPM link a program for VEL OS (sdk/bin/clang): as velos-cc does, with every library Swift may need. A static
# library gives a program only the parts it uses. What compiles C goes to the real clang.
here=$(cd "$(dirname "$0")/.." && pwd)
usr=$here/sysroot/usr
for a; do
	case $a in -c|-E|-S|-M|-MM|--version|-v|-\#\#\#|-print-*|-dumpmachine) exec "$(PATH=${PATH#"$here/bin:"} command -v clang)" "$@" ;; esac
done
# swiftc's own ideas about the linker and a static libc
n=$#
while [ $n -gt 0 ]; do
	a=$1 n=$((n - 1))
	shift
	case $a in
	-resource-dir) shift; n=$((n - 1)) ;; # the compiler-rt that comes with clang, not the SDK's (which has none)
	-static|-static-pie|-fuse-ld=*|--ld-path=*|-lstdc++) ;;
	*) set -- "$@" "$a" ;;
	esac
done
swift=$usr/lib/swift_static/musl/x86_64
exec clang++ --target=x86_64-linux-musl --ld-path=/usr/bin/ld.lld --rtlib=compiler-rt --unwindlib=none -nostartfiles -nostdlib++ \
	-Wl,--dynamic-linker=/lib/ld.so -Wl,-z,max-page-size=0x1000 -Wl,--gc-sections "$usr/lib/crt1.o" "$@" \
	-L"$usr/lib" -L"$usr/lib/swift_static/musl" -L"$swift" -Wl,--start-group -lFoundationNetworking -l_CFURLSessionInterface -lFoundation \
	-lCoreFoundation -lFoundationInternationalization -lFoundationEssentials -l_FoundationCollections -l_FoundationCShims -l_FoundationICU \
	-lvui -lharfbuzz -lfreetype -lfribidi -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -lz -lRegexBuilder -l_StringProcessing -l_RegexParser -lswiftSynchronization -lDispatch -ldispatch \
	-lBlocksRuntime -lMusl -lswift_Concurrency -lswiftCore -lswiftCommandLineSupport -Wl,--end-group -lc++ -lc++abi -lunwind -lm
