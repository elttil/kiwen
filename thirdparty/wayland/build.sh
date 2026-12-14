#!/bin/sh
# SPDX-License-Identifier: 0BSD
# Builds libwayland for this machine and for Salsola, from upstream's source
# with wayland.patch applied. Each lands in its own prefix under build/;
# nothing is installed into sysroot/.
# Needs meson, ninja, pkg-config, libffi and expat; the dev shell has them.
# meta/build_services.sh runs this when libwayland is missing.
# Usage: build.sh [stage...]   stages: linux ffi salsola
#   linux    libwayland and wayland-scanner for this machine, in
#            build/linux/prefix. The salsola stage runs its wayland-scanner.
#   ffi      libffi for Salsola: libwayland calls listeners through it.
#   salsola  libwayland-client, libwayland-server and libwayland-cursor for
#            Salsola, in build/salsola/prefix. Needs libc installed in
#            sysroot/.
set -e

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
PORT=$ROOT/thirdparty/wayland
BUILD=$PORT/build
SYSROOT=$ROOT/sysroot
LINUX=$BUILD/linux
SALSOLA=$BUILD/salsola
JOBS=$(nproc)

# A commit on main, 16 past the 1.26.0 release.
COMMIT=f2ecaa61a3a82944ae069de5413104ab7ba2109f
NAME=wayland-$COMMIT
SUM=6e6a6fb5093d5f6e2527cf715d459c4c0d567b1f1e9a61e08fc99ab44b8df95f
URL=https://gitlab.freedesktop.org/wayland/wayland/-/archive/$COMMIT/$NAME.tar.gz
SRC=$BUILD/src/$NAME

FFI=libffi-3.5.2
FFI_SUM=f3a3082a23b37c293a4fcd1053147b371f2ff91fa7ea1b2a52e335676bac82dc
FFI_URL=https://github.com/libffi/libffi/releases/download/v3.5.2/$FFI.tar.gz

unpack() {
	mkdir -p "$BUILD/download" "$BUILD/src"
	file=$BUILD/download/$NAME.tar.gz
	if [ ! -f "$file" ]; then
		curl -fL --connect-timeout 20 -o "$file.part" "$URL"
		mv "$file.part" "$file"
	fi
	echo "$SUM  $file" | sha256sum -c -

	if [ ! -f "$SRC/.patched" ]; then
		rm -rf "$SRC"
		tar -C "$BUILD/src" -xf "$file"
		patch -d "$SRC" -p1 <"$PORT/wayland.patch"
		touch "$SRC/.patched"
	fi
}

stage_linux() {
	unpack
	if [ ! -f "$LINUX/obj/build.ninja" ]; then
		meson setup "$LINUX/obj" "$SRC" --prefix="$LINUX/prefix" \
			--libdir=lib -Ddefault_library=static \
			-Dtests=false -Ddocumentation=false -Ddtd_validation=false
	fi
	ninja -C "$LINUX/obj" install
}

stage_ffi() {
	mkdir -p "$BUILD/download" "$SALSOLA/src" "$SALSOLA/obj/libffi"
	file=$BUILD/download/$FFI.tar.gz
	if [ ! -f "$file" ]; then
		curl -fL --connect-timeout 20 -o "$file.part" "$FFI_URL"
		mv "$file.part" "$file"
	fi
	echo "$FFI_SUM  $file" | sha256sum -c -

	src=$SALSOLA/src/$FFI
	if [ ! -f "$src/.patched" ]; then
		rm -rf "$src"
		tar -C "$SALSOLA/src" -xf "$file"
		patch -d "$src" -p1 <"$PORT/libffi.patch"
		touch "$src/.patched"
	fi

	cd "$SALSOLA/obj/libffi"
	if [ ! -f Makefile ]; then
		CC="x86_64-salsola-gcc --sysroot=$SYSROOT" \
		AR=x86_64-salsola-ar RANLIB=x86_64-salsola-ranlib \
		"$src/configure" \
			--build=x86_64-pc-linux-gnu --host=x86_64-salsola \
			--prefix="$SALSOLA/prefix" --disable-shared --enable-static \
			--disable-docs --disable-multi-os-directory
	fi
	make -j"$JOBS"
	make install
}

stage_salsola() {
	if [ ! -x "$LINUX/prefix/bin/wayland-scanner" ]; then
		echo "wayland: no $LINUX/prefix/bin/wayland-scanner, run build.sh linux" >&2
		exit 1
	fi
	if [ ! -f "$SALSOLA/prefix/lib/pkgconfig/libffi.pc" ]; then
		echo "wayland: no libffi in $SALSOLA/prefix, run build.sh ffi" >&2
		exit 1
	fi
	if [ ! -f "$SYSROOT/lib/libc.a" ]; then
		echo "wayland: $SYSROOT/lib/libc.a missing, run make -C userland/libc install" >&2
		exit 1
	fi
	unpack

	mkdir -p "$SALSOLA"
	cross=$SALSOLA/cross.ini
	cat >"$cross" <<EOF
[binaries]
c = ['x86_64-salsola-gcc', '--sysroot=$SYSROOT']
ar = 'x86_64-salsola-ar'
strip = 'x86_64-salsola-strip'
pkg-config = 'pkg-config'

[built-in options]
default_library = 'static'
prefix = '$SALSOLA/prefix'
libdir = 'lib'

[properties]
pkg_config_libdir = '$SALSOLA/prefix/lib/pkgconfig'

[host_machine]
system = 'salsola'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
EOF
	# The pkg-config wrapper in a nix-shell searches this and nothing else,
	# which without this is the libffi of this machine.
	export PKG_CONFIG_PATH_FOR_TARGET="$SALSOLA/prefix/lib/pkgconfig:$LINUX/prefix/lib/pkgconfig"
	if [ ! -f "$SALSOLA/obj/wayland/build.ninja" ]; then
		meson setup "$SALSOLA/obj/wayland" "$SRC" --cross-file "$cross" \
			-Dbuild.pkg_config_path="$LINUX/prefix/lib/pkgconfig" \
			-Dscanner=false -Dtests=false -Ddocumentation=false
	fi
	ninja -C "$SALSOLA/obj/wayland" install
}

stages=${*:-linux ffi salsola}
for st in $stages; do
	echo "=== $st"
	(stage_"$st")
done
