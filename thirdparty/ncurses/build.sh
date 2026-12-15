#!/bin/sh
# SPDX-License-Identifier: 0BSD
# Cross-builds a static libncurses for Salsola from the release tarball.
# The xterm entries are compiled into the library, so nothing on the disk
# needs a terminfo database. Needs libc installed in sysroot/, and tic and
# infocmp on PATH to compile those entries.
set -e

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
PORT=$ROOT/thirdparty/ncurses
BUILD=$PORT/build
SYSROOT=$ROOT/sysroot
NAME=ncurses-6.6
SUM=355b4cbbed880b0381a04c46617b7656e362585d52e9cf84a67e2009b749ff11
URL=https://ftp.gnu.org/gnu/ncurses/$NAME.tar.gz

if [ ! -f "$SYSROOT/lib/libc.a" ]; then
	echo "ncurses: $SYSROOT/lib/libc.a missing, run make -C userland/libc install" >&2
	exit 1
fi
for tool in tic infocmp; do
	if ! command -v $tool >/dev/null; then
		echo "ncurses: $tool not found on PATH" >&2
		exit 1
	fi
done

mkdir -p "$BUILD/download" "$BUILD/src"
file=$BUILD/download/$NAME.tar.gz
if [ ! -f "$file" ]; then
	curl -fL --connect-timeout 20 -o "$file.part" "$URL"
	mv "$file.part" "$file"
fi
echo "$SUM  $file" | sha256sum -c -

SRC=$BUILD/src/$NAME
if [ ! -f "$SRC/.patched" ]; then
	rm -rf "$SRC"
	tar -C "$BUILD/src" -xf "$file"
	patch -d "$SRC" -p1 <"$PORT/ncurses.patch"
	touch "$SRC/.patched"
fi

mkdir -p "$BUILD/obj"
cd "$BUILD/obj"

if [ ! -f Makefile ]; then
	CC="x86_64-salsola-gcc --sysroot=$SYSROOT" \
	AR=x86_64-salsola-ar RANLIB=x86_64-salsola-ranlib \
	"$SRC/configure" \
		--build=x86_64-pc-linux-gnu --host=x86_64-salsola \
		--prefix=/usr/local --with-build-cc=cc \
		--without-shared --with-normal --without-debug --without-profile \
		--without-cxx --without-cxx-binding --without-ada \
		--without-progs --without-tests --without-manpages \
		--disable-widec --disable-database --disable-db-install \
		--with-fallbacks=xterm,xterm-256color,vt100,dumb \
		--with-tic-path="$(command -v tic)" \
		--with-infocmp-path="$(command -v infocmp)" \
		--disable-stripping
fi

make -j"$(nproc)"
