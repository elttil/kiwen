# SPDX-License-Identifier: 0BSD
# nix-shell/nix develop at the repo root: puts x86_64-salsola-gcc/-ld/-as/-ar
# on PATH (from toolchain/{binutils,gcc}.nix), the custom Rust fork's rustc
# (toolchain/rust.nix, targets x86_64-unknown-salsola - built through rustc's
# own ./x bootstrap entirely inside the Nix derivation now, see that file's
# comments for the full story), plus nasm, which kernel/nob.c also shells
# out to for the .s files.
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
    pkgs.perf
    pkgs.xorriso
    pkgs.grub2
  ];

  # Only still needed for the *hand-built* toolchain/rust/build/.../stage1/
  # bin/rustc (via toolchain/rust/x - see meta/build_rust.sh) that each
  # userland/*_rs crate's .cargo/config.toml still points `rustc` at today -
  # that binary was linked against some host libstdc++.so.6, which nixpkgs
  # doesn't put on the dynamic linker's path by default. toolchain.rustSalsola
  # above doesn't need this - it's already autoPatchelf'd as part of its own
  # Nix build. Switching those .cargo/config.toml files over to
  # `${toolchain.rustSalsola}/bin/rustc` (and deleting this line along with
  # the manual ./x workflow) is a follow-up, not
  # done yet.
  LD_LIBRARY_PATH = "${pkgs.stdenv.cc.cc.lib}/lib";

  shellHook = ''
    echo "Salsola cross toolchain ready: x86_64-salsola-gcc, -ld, -as, -ar, rustc (x86_64-unknown-salsola), ..."
  '';
}
