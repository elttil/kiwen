#!/bin/sh
# SPDX-License-Identifier: 0BSD
set -e
cd "$(dirname "$0")"

PREFIX="$(pwd)/bin"
SYSROOT="$(pwd)/../sysroot"
export PATH="$PREFIX/bin:$PATH"

mkdir -p "$SYSROOT/usr/include"
cp -r ../include/. "$SYSROOT/usr/include/"
cp -r ../userland/libc/include/. "$SYSROOT/usr/include/"

rm -rf build-gcc
mkdir build-gcc
cd build-gcc
../gcc/configure --target=x86_64-salsola --prefix="$PREFIX" \
  --with-sysroot="$SYSROOT" --enable-languages=c,c++
make -j"$(nproc)" all-gcc
make -j"$(nproc)" all-target-libgcc
make install-gcc install-target-libgcc
