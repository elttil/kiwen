#!/bin/bash
# SPDX-License-Identifier: 0BSD
# Builds a disk image to dd onto a USB stick: partition 1 is a GRUB
# hybrid ISO holding the kernel and initblob, partition 2 is sysroot/
# as the ext2 root, which init finds as usb<n>p2. BIOS boot only (the
# GRUB here is i386-pc), which is what SeaBIOS needs.
#
# Uses whatever kernel and initblob are already in kernel/isodir - run
# meta/build_services.sh (or pack_initblob.sh) first.
#
#   ROOT_SIZE=512M GFXMODE=1920x1080x32,auto meta/make_usb_image.sh
#   GRUB_TIMEOUT=10 meta/make_usb_image.sh   # time to press c, then videoinfo
#   sudo dd if=kernel/salsola-usb.img of=/dev/sdX bs=4M conv=fsync
set -e
scriptdir="$(dirname "$0")"
cd "$scriptdir/.."

ROOT_SIZE=${ROOT_SIZE:-256M}
GFXMODE=${GFXMODE:-1366x768x32,1280x800x32,1280x768x32,1024x768x32,auto}
GRUB_TIMEOUT=${GRUB_TIMEOUT:-0}
OUT=${OUT:-kernel/salsola-usb.img}

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

mkdir -p "$work/iso/boot/grub"
cp kernel/isodir/boot/salsola.elf kernel/isodir/boot/initblob.img \
  "$work/iso/boot/"
cat >"$work/iso/boot/grub/grub.cfg" <<EOF
set timeout=$GRUB_TIMEOUT
set default=0

menuentry "os" {
	multiboot2 /boot/salsola.elf
	set gfxpayload=$GFXMODE
	module2 /boot/initblob.img initblob root=usb0p2,usb1p2,usb2p2,usb3p2
	boot
}
EOF

truncate -s "$ROOT_SIZE" "$work/root.ext2"
mke2fs -q -t ext2 -b 4096 -I 256 -d sysroot "$work/root.ext2"

rm -f "$OUT"
grub-mkrescue -o "$OUT" "$work/iso" -- \
  -append_partition 2 0x83 "$work/root.ext2" 2>/dev/null

echo "make_usb_image: wrote $OUT"
sfdisk -l "$OUT" | tail -n 3
