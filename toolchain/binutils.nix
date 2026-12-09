# SPDX-License-Identifier: 0BSD
# Cross binutils for Salsola from the toolchain/binutils-gdb fork.
{ lib
, stdenv
, fetchFromGitHub
, runCommand
, texinfo
, bison
, flex
, zlib
, target ? "x86_64-salsola"
, sysroot ? import ./sysroot-headers.nix { inherit runCommand; }
}:
let
  pname = "binutils-cross";
  version = "2.40";

  # The toolchain/binutils-gdb submodule's commit; bump both together.
  src = fetchFromGitHub {
    owner = "elttil";
    repo = "salsola-binutils";
    rev = "04e5887eabb5f53e62043921f33437d8f12ca702";
    hash = "sha256-rmlgF0OG/FPw1jb0V0ePZcnS5K+YZGxx81o9NnhLTZg=";
  };
in
stdenv.mkDerivation {
  inherit pname version src;

  # nixpkgs' stdenv otherwise overwrites config.sub/config.guess with a newer
  # upstream copy, clobbering the fork's "salsola" triple - breaks target
  # detection at configure time.
  dontUpdateAutotoolsGnuConfigScripts = true;

  nativeBuildInputs = [ texinfo bison flex ];
  buildInputs = [ zlib ];

  configureFlags = [
    "--target=${target}"
    "--with-sysroot=${sysroot}"
    "--disable-werror"
    # In the git tree but not in a binutils release tarball.
    "--disable-gdb"
    "--disable-gdbserver"
    "--disable-sim"
    "--disable-readline"
    "--disable-libdecnumber"
  ];

  enableParallelBuilding = true;
  doCheck = false;

  meta = {
    description = "GNU binutils cross toolchain targeting ${target}";
    platforms = lib.platforms.linux;
  };
}
