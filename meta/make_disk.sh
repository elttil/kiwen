#!/bin/bash
# SPDX-License-Identifier: 0BSD
set -e
scriptdir="$(dirname "$0")"
cd "$scriptdir/.."

source meta/env.sh

rm -f "$DISK_IMG"
truncate -s 256M "$DISK_IMG"
mke2fs -q -t ext2 -b 4096 -I 256 -d sysroot "$DISK_IMG"
