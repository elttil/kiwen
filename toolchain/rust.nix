# SPDX-License-Identifier: 0BSD
{ lib
, stdenv
, fetchurl
, fetchFromGitHub
, rustPlatform
, autoPatchelfHook
, python3
, cmake
, ninja
, git
, curl
, pkg-config
, zlib
, openssl
, target ? "x86_64-unknown-salsola"
}:
let
  # From src/stage0 at the pinned rev.
  stage0Date = "2026-09-29";
  stage0Version = "beta";
  stage0Host = "x86_64-unknown-linux-gnu";

  stage0RustStd = fetchurl {
    url = "https://static.rust-lang.org/dist/${stage0Date}/rust-std-${stage0Version}-${stage0Host}.tar.xz";
    sha256 = "0zsl3p6jnalbqi5zs1vpmvvnhqmi76c3m7mgd0al9walwd9gm5ch";
  };
  stage0Rustc = fetchurl {
    url = "https://static.rust-lang.org/dist/${stage0Date}/rustc-${stage0Version}-${stage0Host}.tar.xz";
    sha256 = "02ghv93skcclxivxnyxvyfqwvnp5kwa3fbwvqyckxnnclywvwqp5";
  };
  stage0Cargo = fetchurl {
    url = "https://static.rust-lang.org/dist/${stage0Date}/cargo-${stage0Version}-${stage0Host}.tar.xz";
    sha256 = "0vc3d07znvwx1ma0d275glb83vkg2s0sbazbzk0dfn5y57839mbf";
  };

  # The last bors commit touching src/llvm-project: bootstrap keys ci-llvm by it.
  llvmCiRustSha = "701ce39ddc3b02efdf5146fd76c861b06c52aeb3";
  llvmAssertions = false;

  stage0CiLlvm = fetchurl {
    url = "https://ci-artifacts.rust-lang.org/rustc-builds/${llvmCiRustSha}/rust-dev-nightly-${stage0Host}.tar.xz";
    sha256 = "19c2czil2lri9b81w14yz1siqsk486np7s5lw9xmldjwrxx7hgpw";
  };

  # Keep in step with the toolchain/rust submodule.
  src = fetchFromGitHub {
    owner = "elttil";
    repo = "rust";
    rev = "1d4a6793278397aaa62724c9ea7a813f345cc78f";
    hash = "sha256-c1uHfb3Rz0RU/cnkpW7wpcqhw2Q8mTDOreaHBsRL1nc=";
  };

  # The only submodule a std build reads; rev is the gitlink at src's rev.
  backtrace = fetchFromGitHub {
    owner = "rust-lang";
    repo = "backtrace-rs";
    rev = "d902726a1dcdc1e1c66f73d1162181b5423c645b";
    hash = "sha256-MMyY73c7q3bRXJqXkRT1Jz2xhCE1PPvsQNQkLv3V+Co=";
  };

  vendoredLockFiles = map (lockFile: rustPlatform.importCargoLock { inherit lockFile; }) [
    "${src}/Cargo.lock"
    "${src}/library/Cargo.lock"
    "${backtrace}/Cargo.lock"
    "${src}/library/compiler-builtins/Cargo.lock"
    "${src}/library/portable-simd/Cargo.lock"
    "${src}/library/stdarch/Cargo.lock"
    "${src}/src/bootstrap/Cargo.lock"
  ];
in
stdenv.mkDerivation {
  pname = "rustc-salsola";
  version = "unstable-2026-12-09";

  inherit src;

  nativeBuildInputs = [ python3 cmake ninja git curl pkg-config autoPatchelfHook ];
  buildInputs = [ stdenv.cc.cc.lib zlib openssl curl ];

  postPatch = ''
    rm -rf library/backtrace
    cp -r ${backtrace} library/backtrace
    chmod -R u+w library/backtrace

    cat > config.toml <<EOF
    profile = "compiler"
    change-id = 137215

    [build]
    host = ["${stage0Host}"]
    target = ["${stage0Host}", "${target}"]
    patch-binaries-for-nix = false
    # compiler-rt's C sources are in src/llvm-project, which is not fetched.
    optimized-compiler-builtins = false

    [rust]
    incremental = true
    EOF

    # Read by bootstrap instead of git when src has no .git.
    printf '%s\n%s\n%s\n' \
      "${llvmCiRustSha}" "${builtins.substring 0 9 llvmCiRustSha}" "2026-10-14" \
      > git-commit-info

    # Extracted, patched and stamped here so bootstrap never downloads them.
    stage0_root="build/${stage0Host}/stage0"
    mkdir -p "$stage0_root"
    tar xf ${stage0RustStd} -C "$stage0_root" --strip-components=2 \
      "rust-std-${stage0Version}-${stage0Host}/rust-std-${stage0Host}"
    tar xf ${stage0Rustc} -C "$stage0_root" --strip-components=2 \
      "rustc-${stage0Version}-${stage0Host}/rustc"
    tar xf ${stage0Cargo} -C "$stage0_root" --strip-components=2 \
      "cargo-${stage0Version}-${stage0Host}/cargo"
    autoPatchelf "$stage0_root"
    printf '%s' "${stage0Date}" > "$stage0_root/.rustc-stamp"

    llvm_root="build/${stage0Host}/ci-llvm"
    mkdir -p "$llvm_root"
    tar xf ${stage0CiLlvm} -C "$llvm_root" --strip-components=2 \
      "rust-dev-nightly-${stage0Host}/rust-dev"
    tar xf ${stage0CiLlvm} -C "$llvm_root" --strip-components=1 \
      "rust-dev-nightly-${stage0Host}/builder-config"
    autoPatchelf "$llvm_root"
    printf '%s%s' "${llvmCiRustSha}" "${lib.boolToString llvmAssertions}" > "$llvm_root/.llvm-stamp"

    mkdir -p vendor
    ${lib.concatMapStringsSep "\n" (vendored: "cp -r --no-clobber ${vendored}/* vendor/") vendoredLockFiles}
    mkdir -p .cargo
    cat > .cargo/config.toml <<EOF
    [source.crates-io]
    replace-with = "vendored-sources"

    [source.vendored-sources]
    directory = "$(pwd)/vendor"
    EOF
  '';

  dontConfigure = true;
  enableParallelBuilding = true;

  buildPhase = ''
    # The stage1 rustc this builds runs mid-build and needs libstdc++.
    export HOME=$TMPDIR
    export LD_LIBRARY_PATH="${stdenv.cc.cc.lib}/lib''${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    ./x build library/std library/proc_macro --target ${stage0Host},${target}
  '';

  installPhase = ''
    mkdir -p $out
    cp -r build/${stage0Host}/stage1/. $out/
    rm -f $out/lib/rustlib/src/rust $out/lib/rustlib/rustc-src/rust
    # ci-llvm tools copied into $out still have an RPATH into /build.
    autoPatchelf $out
  '';

  meta = {
    description = "Custom rustc (stage1) targeting ${target}, from the salsola branch of https://github.com/elttil/rust";
    platforms = lib.platforms.linux;
  };
}
