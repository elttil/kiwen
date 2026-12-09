# SPDX-License-Identifier: 0BSD
# nix-build toolchain -A binutilsSalsola
# nix-build toolchain -A gccSalsola
# nix-build toolchain -A rustSalsola
{ pkgs ? import <nixpkgs> { } }:
let
  binutilsSalsola = pkgs.callPackage ./binutils.nix { };
  gccSalsola = pkgs.callPackage ./gcc.nix { inherit binutilsSalsola; };
  rustSalsola = pkgs.callPackage ./rust.nix { };
in
{
  inherit binutilsSalsola gccSalsola rustSalsola;

  # x86_64-salsola-gcc, -ld, -as, -ar, ... all on PATH together, matching
  # how build-binutils.sh/build-gcc.sh installed both into the same prefix.
  # rustSalsola's own bin/rustc is also just on PATH here - unlike the
  # hand-built toolchain/rust/build/.../stage1/bin/rustc this replaces, it's
  # already autoPatchelf'd (see rust.nix), so no LD_LIBRARY_PATH juggling is
  # needed to run it from this shell.
  shell = pkgs.mkShell {
    packages = [ binutilsSalsola gccSalsola rustSalsola ];
  };
}
