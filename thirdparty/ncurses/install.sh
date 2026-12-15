#!/bin/sh
# SPDX-License-Identifier: 0BSD
# Installs what build.sh built into DESTDIR (default sysroot/).
set -e

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
DESTDIR=${1:-$ROOT/sysroot}

cd "$ROOT/thirdparty/ncurses/build/obj"
make install DESTDIR="$DESTDIR"
