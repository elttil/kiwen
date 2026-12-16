#!/bin/bash
# SPDX-License-Identifier: 0BSD
set -e
scriptdir="$(dirname "$0")"
cd "$scriptdir/.."

source meta/env.sh

SERVICES="ahcid ext2fsd ps2d fbd wlcomp testgui terminal sysmon fontd usaged piped devfsd minibox rtl8139d ac97d i915d audiod netd echoserver httpd newhttpd virtio_netd clockd cmosd imagedec siv wallpaper bar ntpd virtio_gpud virtio_inputd pick oksh"
RUST_SERVICES="httpd_rs echoserver_rs"

echo "== libc =="
if [ "$1" = "clean" ]; then
  find userland/libc -name '*.o' -delete
  rm -f userland/libc/libc.a
fi
make -j`nproc` -C userland/libc
make -j`nproc` -C userland/libc install

echo "== libwayland =="
# wlcomp and every program with a window link against it. It needs libc
# installed above.
if [ ! -f thirdparty/wayland/build/salsola/prefix/lib/libwayland-server.a ]; then
  ./thirdparty/wayland/build.sh
fi

echo "== libncurses =="
# oksh links against it. It needs libc installed above.
if [ ! -f sysroot/usr/local/lib/libncurses.a ]; then
  ./thirdparty/ncurses/build.sh
  ./thirdparty/ncurses/install.sh
fi

echo "== services =="
if [ "$1" = "clean" ]; then
  find userland -name '*.o' -not -path 'userland/libc/*' -delete
  for d in $SERVICES init usbd; do
    rm -f "userland/$d/$d"
  done
fi
for d in $SERVICES; do
  make -j`nproc` -C "userland/$d"
done

echo "== initblob + iso =="
./meta/pack_initblob.sh

for d in $SERVICES; do
  case "$d" in
  ahcid | ext2fsd) ;;
  *) make -j`nproc` -C "userland/$d" install ;;
  esac
done

mkdir -p sysroot/home/user
mkdir -p sysroot/share/fonts
cp thirdparty/fonts/Iosevka-Regular.ttf thirdparty/fonts/LiberationMono-Regular.ttf \
  thirdparty/fonts/OpenMono-Regular.ttf sysroot/share/fonts/
cp userland/libtheme/theme sysroot/share/theme
for theme in userland/libtheme/themes/*; do
  name="$(basename "$theme")"
  mkdir -p "sysroot/share/themes/$name"
  cp "$theme" "sysroot/share/themes/$name/theme"
done
mkdir -p sysroot/share/wallpapers
cp userland/libtheme/wallpapers/*.jpg sysroot/share/wallpapers/
# The wallpaper unit shows it. It is not in the repository.
if [ -f example_desktops/wallpaper.jpg ]; then
  cp example_desktops/wallpaper.jpg sysroot/share/
fi

echo "== rust =="
if ./meta/build_rust.sh --available; then
  make -j`nproc` -C userland/rust_rt install
  for crate in $RUST_SERVICES; do
    ./meta/build_rust.sh "$crate"
  done
else
  echo "warning: no cargo or rustc for x86_64-unknown-salsola, skipping $RUST_SERVICES" >&2
fi

echo "build_services: done"
