# SPDX-License-Identifier: 0BSD
# Just the header half of userland/libc/Makefile's install target:
#   mkdir -p ../../sysroot/usr/
#   cp -r ../../include ../../sysroot/usr/
#   cp -r include ../../sysroot/usr/
# (crt*.o/libc.a are skipped here - they need a working x86_64-salsola-gcc,
# which is exactly what this sysroot is being built to bootstrap. gcc only
# needs headers present for fixincludes/all-target-libgcc to build.)
{ runCommand }:

runCommand "salsola-sysroot-headers" { } ''
  mkdir -p $out/usr/include
  cp -r ${../include}/. $out/usr/include/
  chmod -R u+w $out
  cp -r ${../userland/libc/include}/. $out/usr/include/
  chmod -R u+w $out
''
