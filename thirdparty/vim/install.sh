#!/bin/sh
# SPDX-License-Identifier: 0BSD
# Installs what build.sh built into DESTDIR (default sysroot/).
set -e

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
DESTDIR=${1:-$ROOT/sysroot}

cd "$ROOT/thirdparty/vim/build/src/vim-9.2.1417/src"
make installvimbin installrtbase installmacros installpack installtools \
	DESTDIR="$DESTDIR" STRIP=x86_64-salsola-strip
cp "$ROOT/thirdparty/vim/vimrc" "$DESTDIR/share/vim/vimrc"
mkdir -p "$DESTDIR/share/vim/vimfiles/after/syntax"
cp "$ROOT/thirdparty/vim/c.vim" "$DESTDIR/share/vim/vimfiles/after/syntax/c.vim"
cp "$ROOT/thirdparty/vim/kiwen.vim" "$DESTDIR/share/vim/vim92/colors/kiwen.vim"
