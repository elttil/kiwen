# SPDX-License-Identifier: 0BSD
{ pkgs ? import <nixpkgs> { } }:
let
  toolchain = import ./toolchain { inherit pkgs; };
in
pkgs.mkShell {
  packages = [
    toolchain.binutilsSalsola
    toolchain.gccSalsola
    toolchain.rustSalsola
    pkgs.nasm
    pkgs.bison
    pkgs.flex
    pkgs.m4
    pkgs.qemu
    pkgs.xorriso
    pkgs.grub2
    pkgs.e2fsprogs
    pkgs.cargo
    pkgs.clang-tools
    pkgs.meson
    pkgs.ninja
    pkgs.pkg-config
    pkgs.curl
  ];

  # The libwayland for this machine that thirdparty/wayland/build.sh builds
  # links these.
  buildInputs = [
    pkgs.libffi
    pkgs.expat
  ];

  shellHook = ''
    echo "Salsola cross toolchain ready: x86_64-salsola-gcc, -ld, -as, -ar, rustc (x86_64-unknown-salsola), ..."
  '';
}
