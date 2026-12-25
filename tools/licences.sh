#!/bin/sh
# Puts a port's licence texts into <out>, from its <sources> and its <directory> (ports/<name>).
# usage: licences.sh <directory> <sources> <out>
set -eu
port=$1 tree=$2 out=$3
rm -rf "$out"
mkdir -p "$out"
# the usual names at the top and one level down (bundled libraries), and Qt's LICENSES directory
find "$tree/" "$port/" -maxdepth 2 -type f \( -iname 'licen[cs]e*' -o -iname 'copying*' -o -iname 'copyright*' \
	-o -iname 'notice*' -o -iname 'unlicense*' -o -iname 'ofl*' -o -iname 'artistic*' -o -iname 'ftl.txt' -o -iname 'gplv2.txt' -o -ipath '*/licenses/*' \) \
	! -name '*.py' ! -name '*.c' ! -name '*.h' ! -name '*.in' 2> /dev/null | LC_ALL=C sort -r | while IFS= read -r f; do cp -f "$f" "$out/$(basename "$f")"; done
if [ "$(basename "$port")" = lua ]; then sed -n '/^\* Copyright (C)/,/^\*\*\*\*/p' "$tree/src/lua.h" > "$out/lua-LICENSE"; fi
