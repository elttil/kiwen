#!/bin/sh
# SPDX-License-Identifier: 0BSD
scriptdir="$(dirname "$0")"
cd "$scriptdir/.."

make -C userland/init || exit 1

cp ./userland/init/init ./kernel/isodir/boot/initblob.img || exit 1

cd kernel
grub-mkrescue -o salsola.iso isodir || exit 1
cd ..

echo "pack_initblob: salsola.iso rebuilt with the new init blob"
