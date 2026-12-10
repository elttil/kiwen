# SPDX-License-Identifier: 0BSD
{ runCommand }:

runCommand "salsola-sysroot-headers" { } ''
  mkdir -p $out/usr/include
  cp -r ${../include}/. $out/usr/include/
  chmod -R u+w $out
  cp -r ${../userland/libc/include}/. $out/usr/include/
  chmod -R u+w $out
''
