#!/bin/bash
# SPDX-License-Identifier: 0BSD
# Rebuilds the whole kernel + microkernel-services chain and repacks
# the bootable ISO.
#
# Order matters: libc must be rebuilt (and reinstalled into sysroot)
# before any service, since a header change with stale .o/.a files is
# silently wrong (libc's Makefile has no .d dependency tracking). Every service
# after that is independent of build order among themselves; init is
# listed last
# only because pack_initblob.sh (which it needs anyway, to embed
# ahcid/ext2fsd/usbd and produce initblob.img) already rebuilds
# it.
set -e
scriptdir="$(dirname "$0")"
cd "$scriptdir/.."

source meta/env.sh

echo "== kernel =="
# -clean, not a plain ./nob: nob_needs_rebuild1() in kernel/nob.c
# compares each .o against its own .c and nothing else, so a change to
# a kernel header leaves every other object compiled against the old
# version of it. That fails the same silent way a stale service object
# does - a field removed from struct object left kpoll.c and task.c
# disagreeing about its layout, which showed up as a memcpy faulting
# inside list_listener_add().
(cd kernel && ./nob -clean && ./nob)
# nob's own clang-format step races harmlessly against itself and can
# print "[ERROR] could not wait on command" - not a real build
# failure.

echo "== libc =="
find userland/libc -name '*.o' -delete
rm -f userland/libc/libc.a
make -C userland/libc
make -C userland/libc install

echo "== services =="
# None of the service Makefiles declare header or libc dependencies, so
# nothing here can be left to mtime: both the .o files and the linked
# binaries are removed and rebuilt from scratch.
#
# Objects used to be kept on the grounds that they "don't need
# recompiling". That is wrong for any shared-header change, and it
# fails silently in the worst way - adding a field to struct
# fs_server_ops left registryd.o compiled against the old layout while
# fsserver.o used the new one, so the server read a function pointer
# past the end of its own ops struct and called into garbage. It
# presented as a GPF inside registryd with nothing wrong in the source.
find userland -name '*.o' -not -path 'userland/libc/*' -delete
rm -f userland/ahcid/ahcid userland/ext2fsd/ext2fsd \
  userland/ps2d/ps2d userland/fbd/fbd \
  userland/guisetup/guisetup userland/wmx/wmx userland/testgui/testgui \
  userland/gfxtool/gfxtool userland/ansitest/ansitest \
  userland/terminal/terminal userland/settings/settings \
  userland/fontd/fontd userland/piped/piped \
  userland/devfsd/devfsd \
  userland/init/init userland/minibox/minibox \
  userland/rtl8139d/rtl8139d userland/ac97d/ac97d userland/i915d/i915d userland/audiod/audiod userland/audiotest/audiotest userland/netd/netd userland/echoserver/echoserver \
  userland/httpd/httpd userland/newhttpd/newhttpd \
  userland/cmosd/cmosd userland/clockd/clockd
for d in ahcid ext2fsd ps2d fbd guisetup wmx testgui gfxtool ansitest terminal settings fontd piped devfsd minibox rtl8139d ac97d i915d audiod audiotest netd echoserver httpd newhttpd cmosd clockd; do
  make -C "userland/$d"
done

# vidplay links against ffmpeg, which is not in this repo (thirdparty/
# is ignored - upstream source, its own history and licence). Built
# only when a cross-built tree is actually present, so a clean checkout
# still builds everything else.
if [ -d thirdparty/build-ffmpeg/libavcodec ]; then
  make -C userland/vidplay
else
  echo "vidplay: skipped, no thirdparty/build-ffmpeg"
fi

echo "== initblob + iso =="
./meta/pack_initblob.sh

# ps2d/fbd/guisetup/wmx/testgui live on the real ext2 disk rather than
# being embedded into init's blob - this only stages them, and their
# units, into sysroot/; they still have to be copied onto the mounted
# disk image by hand.
make -C userland/ps2d install
make -C userland/fbd install
make -C userland/guisetup install
make -C userland/wmx install
make -C userland/testgui install
make -C userland/gfxtool install
make -C userland/ansitest install
make -C userland/terminal install
make -C userland/settings install
make -C userland/fontd install
make -C userland/piped install
make -C userland/devfsd install
make -C userland/cmosd install
make -C userland/clockd install

# The settings panel draws with a real typeface, so one has to be on
# the disk for it to find. Only the regular weight, and only if the
# (gitignored, third-party) font tree is actually present - same
# treatment ffmpeg gets above, so a clean checkout still builds.
if [ -f thirdparty/fonts/Iosevka-Regular.ttf ]; then
  mkdir -p sysroot/share/fonts
  cp thirdparty/fonts/Iosevka-Regular.ttf sysroot/share/fonts/
else
  echo "fonts: skipped, no thirdparty/fonts"
fi
make -C userland/minibox install
make -C userland/rtl8139d install
make -C userland/ac97d install
make -C userland/i915d install
make -C userland/audiod install
make -C userland/audiotest install
make -C userland/netd install
make -C userland/echoserver install
make -C userland/httpd install
make -C userland/newhttpd install
if [ -d thirdparty/build-ffmpeg/libavcodec ]; then
  make -C userland/vidplay install
fi

echo "build_services: done"
