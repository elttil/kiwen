#!/bin/sh
# SPDX-License-Identifier: 0BSD
# Builds the compositor, then runs it.
# Needs libwayland built by thirdparty/wayland/build.sh.
# Usage: run.sh linux [program...]
#          wlcomp in an X11 window, with each program started as a client.
#          SUPER+N starts the first one again.
#        run.sh salsola [meta/run.sh argument...]
#          Installs wlcomp, the terminal and ps2d into sysroot/, remakes the
#          disk image and boots it. wlcomp owns the screen there and starts
#          a terminal; SUPER+N starts another.
set -e

USERLAND=$(cd "$(dirname "$0")/.." && pwd)
ROOT=$(cd "$USERLAND/.." && pwd)

case "$1" in
linux)
	shift
	# pkg-config, Xlib and libffi are not in the shell of shell.nix.
	nix-shell -p pkg-config libx11 libffi --run "
		make -C '$USERLAND/wlcomp' -f Makefile.linux"
	exec "$USERLAND/wlcomp/linux/wlcomp" "$@"
	;;
salsola)
	shift
	for d in ps2d wlcomp terminal; do
		make -C "$USERLAND/$d" install
	done
	"$ROOT/meta/make_disk.sh"
	exec "$ROOT/meta/run.sh" "$@"
	;;
*)
	sed -n '3,11s/^# \{0,1\}//p' "$0" >&2
	exit 1
	;;
esac
