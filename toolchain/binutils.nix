# SPDX-License-Identifier: 0BSD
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

  # Keep in step with the toolchain/binutils-gdb submodule.
  src = fetchFromGitHub {
    owner = "elttil";
    repo = "salsola-binutils";
    rev = "04e5887eabb5f53e62043921f33437d8f12ca702";
    hash = "sha256-rmlgF0OG/FPw1jb0V0ePZcnS5K+YZGxx81o9NnhLTZg=";
  };
in
stdenv.mkDerivation {
  inherit pname version src;

  # stdenv's newer config.sub does not know the salsola target.
  dontUpdateAutotoolsGnuConfigScripts = true;

  nativeBuildInputs = [ texinfo bison flex ];
  buildInputs = [ zlib ];

  configureFlags = [
    "--target=${target}"
    "--with-sysroot=${sysroot}"
    "--disable-werror"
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
