#!/bin/sh
# SPDX-License-Identifier: 0BSD
QEMU=qemu-system-x86_64

CC=x86_64-salsola-gcc

DISK_IMG=./meta/disk.img
LOG_FILE=./logs/serial.log
ISO_FILE=./kernel/salsola.iso

NPROC=`nproc`

MAKE_CMD="make -j$NPROC"
