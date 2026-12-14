# SPDX-License-Identifier: 0BSD
# The sysroot binutils and gcc are configured with. It takes nothing from the
# tree, so no header change rebuilds the toolchain. The OS build names the
# real sysroot itself, with --sysroot= or -I, -B and -L.
{ runCommand }:

runCommand "salsola-toolchain-sysroot" { } ''
  mkdir -p $out/usr/include
  # gcc only installs the limits.h that goes on to include libc's when one
  # exists here.
  touch $out/usr/include/limits.h
''
