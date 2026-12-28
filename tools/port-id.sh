#!/bin/sh
# A hash of what the port in <directory> (ports/<name>) is built from here: its recipe and files, the scripts that build it
# and VEL OS's own sources it takes. Not the ports it is built on: tools/prebuilt.sh looks at those itself.
# usage: port-id.sh <directory>   ($VELOS_ARCH: the cpu)
set -eu
case $(basename "$1") in # as the Makefile's rules for them
sdl2) own="user/wm.h user/egl_window.h" ;;
qt) own="user/vui/reader.h user/vui/settings.h user/vui/theme.h user/wm.h" ;;
netsurf) own="user/vui user/wm.h" ;;
swift-dev) own="user/swift/VelUI user/vui user/wm.h" ;;
swift-calculator) own="user/swift user/vui user/wm.h tools/velapp" ;;
dropbear) own="user/monocypher" ;;
*) own= ;;
esac
{
	echo "${VELOS_ARCH:-x86_64}"
	# shellcheck disable=SC2086
	(cd "$1" && find . -type f) | LC_ALL=C sort | while IFS= read -r f; do echo "$f"; cat "$1/$f"; done
	# shellcheck disable=SC2086
	find tools/port.sh tools/velos-cc tools/velos-c++ tools/meson-cross.sh $own -type f | LC_ALL=C sort | while IFS= read -r f; do echo "$f"; cat "$f"; done
} | sha256sum | cut -d' ' -f1
