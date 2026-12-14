# SPDX-License-Identifier: 0BSD
{ lib
, stdenv
, fetchFromGitHub
, runCommand
, texinfo
, bison
, flex
, gmp
, libmpc
, mpfr
, binutilsSalsola
, target ? "x86_64-salsola"
, sysroot ? import ./stub-sysroot.nix { inherit runCommand; }
}:
let
  pname = "gcc-cross";
  version = "13.1.0";

  # Keep in step with the toolchain/gcc submodule.
  src = fetchFromGitHub {
    owner = "elttil";
    repo = "salsola-gcc";
    rev = "8a5938aa8d4e1c8634b34da9c03aa3726b3fd83c";
    hash = "sha256-ZUpIX0c2eHBXW+Nqqerq/NrhXgdNga6m0soS+FnU+V8=";
  };
in
stdenv.mkDerivation {
  inherit pname version src;

  # stdenv's newer config.sub does not know the salsola target.
  dontUpdateAutotoolsGnuConfigScripts = true;

  # -Werror=format-security fails on gcc 13's own sources.
  hardeningDisable = [ "format" ];

  nativeBuildInputs = [ texinfo bison flex binutilsSalsola ];
  buildInputs = [ gmp libmpc mpfr ];

  # libgcc only finds gcc/libgcc.mvars in an out-of-tree build.
  preConfigure = ''
    configureScript=$PWD/configure
    mkdir -p ../build
    cd ../build
  '';

  configureFlags = [
    "--target=${target}"
    "--with-sysroot=${sysroot}"
    # libgcc is built without libc headers. With a sysroot, gcc's configure
    # only does that when --with-newlib is given.
    "--with-newlib"
    "--without-headers"
    "--with-gmp=${gmp.dev or gmp}"
    "--with-mpfr=${mpfr.dev or mpfr}"
    "--with-mpc=${libmpc}"
    "--enable-languages=c,c++"
  ];

  # all-target-libgcc needs libgcc.mvars, which all-gcc writes partway through.
  buildPhase = ''
    runHook preBuild
    make -j$NIX_BUILD_CORES all-gcc
    make -j$NIX_BUILD_CORES all-target-libgcc
    runHook postBuild
  '';

  installTargets = [ "install-gcc" "install-target-libgcc" ];

  enableParallelBuilding = true;
  doCheck = false;

  meta = {
    description = "GCC cross compiler (gcc + libgcc only) targeting ${target}";
    platforms = lib.platforms.linux;
  };
}
