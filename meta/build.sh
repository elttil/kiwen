#!/bin/bash
# SPDX-License-Identifier: 0BSD
set -e
scriptdir="$(dirname "$0")"
cd "$scriptdir/.."

kernel_flags="$(sed -n 's/^KERNEL_FLAGS *= *//p' meta/make_env)"

cd kernel
[ -x nob ] || cc -o nob nob.c
if [ "$1" = "clean" ]; then
  ./nob -clean
fi
./nob $kernel_flags
cd ..

./meta/build_services.sh "$@"
./meta/make_disk.sh
