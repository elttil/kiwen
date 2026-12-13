#!/bin/sh
# SPDX-License-Identifier: 0BSD
# Builds the compositor, then runs it.
# Needs libwayland built by thirdparty/wayland/build.sh.
# Usage: run.sh linux [program...]
#          wlcomp in an X11 window, with each program started as a client.
#          SUPER+N starts the first one again.
set -e

USERLAND=$(cd "$(dirname "$0")/.." && pwd)

case "$1" in
linux)
	shift
	# pkg-config, Xlib and libffi are not in the shell of shell.nix.
	nix-shell -p pkg-config libx11 libffi --run "
		make -C '$USERLAND/wlcomp' -f Makefile.linux"
	exec "$USERLAND/wlcomp/linux/wlcomp" "$@"
	;;
*)
	sed -n '3,7s/^# \{0,1\}//p' "$0" >&2
	exit 1
	;;
esac
