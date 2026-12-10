# SPDX-License-Identifier: 0BSD
{ pkgs ? import <nixpkgs> { } }:
let
  binutilsSalsola = pkgs.callPackage ./binutils.nix { };
  gccSalsola = pkgs.callPackage ./gcc.nix { inherit binutilsSalsola; };
  rustSalsola = pkgs.callPackage ./rust.nix { };
in
{
  inherit binutilsSalsola gccSalsola rustSalsola;

  shell = pkgs.mkShell {
    packages = [ binutilsSalsola gccSalsola rustSalsola ];
  };
}
