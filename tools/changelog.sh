#!/bin/sh
# What a release brings (M48), from the milestone table in docs/DESIGN.md: the rows that are Done now and were not at the
# previous tag. usage: changelog.sh [previous tag; default: the newest one before HEAD that is no canary, or none]
set -eu
prev=${1:-$(git describe --tags --abbrev=0 --exclude '*-*' HEAD^ 2> /dev/null || true)}
done_rows() { awk -F' [|] ' '/^[|] M[0-9]/ && $2 == "Done" { sub(/^[|] /, "", $1); print $1 ": " $3 }'; }
old=$(mktemp)
trap 'rm -f "$old"' EXIT
[ -z "$prev" ] || git show "$prev:docs/DESIGN.md" | done_rows > "$old"
echo "## ${prev:+Since $prev}${prev:-What is in it}" | sed "s/Since $prev$prev/Since $prev/"
echo
done_rows < docs/DESIGN.md | grep -vxF -f "$old" | sed 's/^/- /' || echo "- fixes and preparations; no milestone was finished"
