# SPDX-License-Identifier: 0BSD
# Cross GCC for Salsola from the toolchain/gcc fork. Builds only gcc + libgcc
# (no target libc/libstdc++ yet).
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
, sysroot ? import ./sysroot-headers.nix { inherit runCommand; }
}:
let
  pname = "gcc-cross";
  version = "13.1.0";

  # The toolchain/gcc submodule's commit; bump both together.
  src = fetchFromGitHub {
    owner = "elttil";
    repo = "salsola-gcc";
    rev = "8a5938aa8d4e1c8634b34da9c03aa3726b3fd83c";
    hash = "sha256-ZUpIX0c2eHBXW+Nqqerq/NrhXgdNga6m0soS+FnU+V8=";
  };
in
stdenv.mkDerivation {
  inherit pname version src;

  # see binutils.nix: don't let stdenv clobber the fork's config.sub
  dontUpdateAutotoolsGnuConfigScripts = true;

  # nixpkgs' default "format" hardening flag adds -Werror=format-security,
  # which a 2023-era GCC's own libcpp sources trip on when compiled by a much
  # newer host g++. Same fix nixpkgs' own old-gcc bootstraps use.
  hardeningDisable = [ "format" ];

  nativeBuildInputs = [ texinfo bison flex binutilsSalsola ];
  buildInputs = [ gmp libmpc mpfr ];

  # GCC must be configured out-of-tree: its toplevel configure only sets
  # host_subdir=. (what libgcc's generated Makefile assumes when looking up
  # ../.././gcc/libgcc.mvars) when srcdir != "."; building in-tree (Nix's
  # default configurePhase) makes it host-$host instead, and libgcc can no
  # longer find libgcc.mvars.
  preConfigure = ''
    configureScript=$PWD/configure
    mkdir -p ../build
    cd ../build
  '';

  configureFlags = [
    "--target=${target}"
    "--with-sysroot=${sysroot}"
    "--with-gmp=${gmp.dev or gmp}"
    "--with-mpfr=${mpfr.dev or mpfr}"
    "--with-mpc=${libmpc}"
    "--enable-languages=c,c++"
  ];

  # Split into two make invocations (rather than one "make all-gcc
  # all-target-libgcc") because with -j, make doesn't serialize the two top
  # level goals, and all-target-libgcc needs gcc/libgcc.mvars which all-gcc
  # only finishes writing partway through - a known GCC/OSDev build-order gotcha.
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
