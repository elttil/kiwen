#!/bin/sh
# SPDX-License-Identifier: 0BSD
# Cross-builds a terminal-only vim for Salsola from the release tarball,
# linked against the ncurses that thirdparty/ncurses installs. Needs libc
# and ncurses installed in sysroot/.
set -e

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
PORT=$ROOT/thirdparty/vim
BUILD=$PORT/build
SYSROOT=$ROOT/sysroot
VERSION=9.2.1417
NAME=vim-$VERSION
SUM=01ca38dbe63f5e2235949c08779f80ba3c1073cbb1fa51f1789d6e7eb0e94e77
URL=https://github.com/vim/vim/archive/refs/tags/v$VERSION.tar.gz

if [ ! -f "$SYSROOT/lib/libc.a" ]; then
	echo "vim: $SYSROOT/lib/libc.a missing, run make -C userland/libc install" >&2
	exit 1
fi
if [ ! -f "$SYSROOT/usr/local/lib/libncurses.a" ]; then
	echo "vim: libncurses.a missing, run thirdparty/ncurses/build.sh and install.sh" >&2
	exit 1
fi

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
	if [ -s "$PORT/vim.patch" ]; then
		patch -d "$SRC" -p1 <"$PORT/vim.patch"
	fi
	touch "$SRC/.patched"
fi

# vim configures and builds inside its own src/.
cd "$SRC/src"

if [ ! -f auto/config.status ]; then
	# What configure would otherwise find out by running a program here.
	export vim_cv_toupper_broken=no
	export vim_cv_terminfo=yes
	export vim_cv_tgetent=zero
	export vim_cv_getcwd_broken=no
	export vim_cv_stat_ignores_slash=yes
	export vim_cv_memmove_handles_overlap=yes
	export vim_cv_bcopy_handles_overlap=yes
	export vim_cv_memcpy_handles_overlap=no
	export vim_cv_timer_create=no
	export vim_cv_timer_create_works=no
	export vim_cv_uname_output=Salsola
	export vim_cv_uname_r_output=0
	export vim_cv_uname_m_output=x86_64

	CC="x86_64-salsola-gcc --sysroot=$SYSROOT" \
	CPPFLAGS="-I$PORT/include -I$SYSROOT/usr/local/include/ncurses" \
	LDFLAGS="-L$SYSROOT/usr/local/lib" \
	./configure \
		--build=x86_64-pc-linux-gnu --host=x86_64-salsola \
		--prefix=/usr/local --bindir=/bin --datarootdir=/share \
		--with-features=normal --with-tlib=ncurses \
		--enable-gui=no --without-x --without-wayland \
		--disable-nls --disable-channel --disable-netbeans \
		--disable-terminal --disable-gpm --disable-sysmouse \
		--disable-xsmp --disable-xsmp-interact --disable-xattr \
		--disable-acl --disable-selinux --disable-smack \
		--disable-canberra --disable-libsodium --disable-darwin \
		--disable-icon-cache-update --disable-desktop-database-update \
		--enable-fail-if-missing
fi

# Nothing in the Makefiles depends on libc.a, so relink against the current one.
rm -f vim xxd/xxd

make -j"$(nproc)"
