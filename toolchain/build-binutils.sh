#!/bin/sh
# SPDX-License-Identifier: 0BSD
set -e
cd "$(dirname "$0")"

PREFIX="$(pwd)/bin"
SYSROOT="$(pwd)/../sysroot"

rm -rf build-binutils
mkdir build-binutils
cd build-binutils
../binutils-gdb/configure --target=x86_64-salsola --prefix="$PREFIX" \
  --with-sysroot="$SYSROOT" --disable-werror --disable-gdb \
  --disable-gdbserver --disable-sim --disable-readline --disable-libdecnumber
make -j"$(nproc)"
make install
