#!/bin/sh
# /etc/os-release, which About and Settings show. "v1.0.0-canary.0" is build 0 of a canary; a stable tag has no build, and
# neither has what git describe calls a commit after a tag. usage: os-release.sh <tag, or git describe's name> <system number>
set -eu
build=$(printf '%s\n' "$1" | sed -n 's/^v[0-9.]*-[a-z]*\.\([0-9][0-9]*\)$/\1/p')
printf 'NAME="VEL OS"\nID=velos\nVERSION_ID=%s\nBUILD_ID=%s\nPRETTY_NAME="VEL OS %s"\n' "${1#v}" "${build:-$2}" "$1${build:+ (build $build)}"
