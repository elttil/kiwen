# SPDX-License-Identifier: 0BSD
# Custom Rust fork (x86_64-unknown-salsola target + the salsola PAL under
# library/std/src/sys/pal/salsola/) built through rustc's own ./x bootstrap
# inside a Nix derivation. Source is fetched straight from
# https://github.com/elttil/rust's `salsola` branch (a fork of
# rust-lang/rust - see that repo for full history, this is not just a diff),
# pinned by commit+hash below - *not* read from the toolchain/rust/ git
# submodule this repo also has checked out at the same commit, see the
# `src` definition further down for why.
#
# Unlike gcc.nix/binutils.nix's single fetchurl, rustc's own ./x bootstrap
# reaches out to the network *itself*, mid-build, for three things: a pinned
# stage0 rustc+cargo+std tarball, a prebuilt CI LLVM tarball, and crates.io
# deps for compiler/'s and library/'s own Cargo.lock files. None of that is
# expressed as a Nix-visible fixed-output fetch by default, so a plain
# sandboxed build has no network and fails. Every one of those three is
# pre-fetched here as its own fetchurl/importCargoLock (fixed-output,
# hash-verified, allowed under a strict sandbox) - no `__noChroot` needed
# anywhere in this derivation.
#
# stage0 and the CI LLVM tarball both need a second step beyond just
# fetching, learned the hard way by actually running this derivation and
# reading the two tracebacks it produced:
#
# 1. Pre-placing the raw tarball at bootstrap's own cache path and letting
#    its *own* extraction code run (the first approach tried) works for the
#    Rust-based downloader (src/bootstrap/src/core/download.rs) but not for
#    the very first invocation, which goes through a *separate* Python
#    implementation (src/bootstrap/bootstrap.py, used before the real
#    Rust-based bootstrap binary even exists yet to extract/build it) that
#    disagrees with it on the cache directory's name (keyed by the literal
#    stage0 date string there, vs. the literal string "stage0" in the Rust
#    version). Rather than keep chasing which of two differing conventions
#    actually runs when, this extracts both tarballs *ourselves*, places
#    the final content directly where each downloader's own freshness-stamp
#    check (`program_out_of_date`/`rustc_stamp` in bootstrap.py,
#    `BuildStamp`/`is_up_to_date` in build_stamp.rs) expects it, and writes
#    a matching stamp file by hand - both downloaders see their target
#    already fresh and skip straight past their own download+extract+patch
#    code entirely.
# 2. The stage0/LLVM tarballs are plain FHS-linked prebuilt binaries (they
#    expect e.g. /lib64/ld-linux-x86-64.so.2, which doesn't exist under
#    Nix) - bootstrap has its own `patch-binaries-for-nix` config knob for
#    this, but it works by shelling out to `nix-build` itself to assemble a
#    patchelf+libs closure, which cannot reach the Nix daemon/store from
#    inside this derivation's own sandboxed build. Disabled
#    (`patch-binaries-for-nix = false`) in favor of running nixpkgs'
#    ordinary `autoPatchelfHook` ourselves, directly on the pre-extracted
#    directories above, before `./x` ever gets a chance to execute anything
#    from them.
#
# Known fragility, by construction: all the pins below are tied to this
# exact commit of the salsola branch (stage0's date/hashes come from its
# own src/stage0, checked in; the LLVM pin's commit+hash were derived by
# hand - see below; Cargo.lock's hash is implicit in importCargoLock).
# Bumping the submodule to a newer commit means re-deriving the LLVM pin
# and letting Nix complain about the new Cargo.lock hash - normal
# "update a pinned dependency" maintenance, not a design flaw.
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
  # From toolchain/rust/src/stage0: compiler_date/compiler_version at this
  # commit - the pinned stage0 bootstrap compiler, host-only
  # (x86_64-unknown-linux-gnu), hashes re-verified independently via
  # nix-prefetch-url rather than trusting src/stage0's own hex checksums
  # blindly (bootstrap re-checks them against its own copy anyway, so this
  # is belt-and-suspenders, not a trust requirement).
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

  # LLVM: bootstrap keys its CI-prebuilt-LLVM cache by the *rust-lang/rust*
  # commit that last bumped the src/llvm-project submodule gitlink (not the
  # LLVM commit itself) - found by replicating build_helper::git's own
  # `git rev-list --first-parent HEAD --author=bors@rust-lang.org -1 --
  # src/llvm-project` against this fork's history (same algorithm
  # `maybe_download_ci_llvm` uses to pick `llvm_sha`, run by hand once
  # since it needs real git history introspection, not something a Nix
  # expression can reasonably redo at eval time). Channel is "nightly" at
  # that commit's src/ci/channel, giving the `rust-dev-nightly-<host>`
  # filename `artifact_version_part()`/`download_ci_llvm()` construct.
  llvmCiRustSha = "701ce39ddc3b02efdf5146fd76c861b06c52aeb3";
  llvmAssertions = false;

  stage0CiLlvm = fetchurl {
    url = "https://ci-artifacts.rust-lang.org/rustc-builds/${llvmCiRustSha}/rust-dev-nightly-${stage0Host}.tar.xz";
    sha256 = "19c2czil2lri9b81w14yz1siqsk486np7s5lw9xmldjwrxx7hgpw";
  };

  # Fetched independently from the fork, pinned by rev+hash - exactly
  # gcc.nix/binutils.nix's own fetchurl-from-an-external-server pattern,
  # just a git fetcher instead of fetchurl. `toolchain/rust` is *also* a
  # git submodule of this repo pointed at the same commit (for day-to-day
  # hand-editing/building - see meta/build_rust.sh), but this derivation
  # deliberately does not read through that local checkout at all: doing
  # so (tried first, via `builtins.path ./rust`) meant any Nix invocation
  # that evaluates this flake's "self" needed `?submodules=1` on every
  # single command line, since a submodule's files are structurally
  # invisible to a flake's own git-tracked-files listing otherwise (no way
  # to default that from flake.nix - git itself has no way to list a
  # submodule's files from the superproject's side). A fetch like this one
  # is a completely independent operation from "self" and was never
  # subject to that restriction in the first place. `fetchSubmodules`
  # replaces the local submodule's own nested submodules (library/backtrace
  # - needed; src/llvm-project, src/tools/cargo, docs, etc. - not needed
  # for this build but fetched anyway, no way to be selective here) with
  # real fetches from their own registered upstream URLs.
  src = fetchFromGitHub {
    owner = "elttil";
    repo = "rust";
    rev = "a48a411d773c621aa2ad24b8710a294c515062ff";
    fetchSubmodules = true;
    hash = "sha256-VtBGULSzjvGVV5w1VVJwgwG7H6CXdRplWhGGHt7Wg7o=";
  };

  # compiler/'s and library/'s crates.io deps, vendored up front instead of
  # left for cargo to fetch mid-build. `find . -name Cargo.lock` turns up
  # 17 *independent* lockfiles in this tree, not one - rust-lang/rust keeps
  # several components (src/bootstrap, each library/ submodule-shaped
  # crate) as standalone packages with their own lock on purpose, each
  # free to pin a different version of a shared dependency (discovered
  # directly: src/bootstrap's Cargo.lock pins `cc = 1.2.62`, the root one
  # pins `cc = 1.4.3` - a plain merge of "vendor the root lockfile" alone
  # left `cc` only available at the version root/library didn't ask for,
  # and bootstrap failed to resolve). This vendors every lockfile actually
  # reachable from `library/std,library/proc_macro`'s build graph - the
  # root workspace, `library/`'s own, and every library/* nested crate
  # that has its own lock - and skips the ones that obviously aren't
  # (rustfmt/rust-analyzer/miri/citool/rustbook/the two alternate codegen
  # backends and their build_systems) rather than vendoring all 17 - same
  # "don't trim below what's needed, do trim what's clearly irrelevant"
  # judgement call as not hand-filtering the root lockfile's own 657
  # packages down to a minimal set. Read from `src` itself (forcing its
  # realization at eval time - standard IFD, same as any other
  # read-a-file-from-a-fetched-source pattern), not `./rust/...` - a
  # relative path here would hit exactly the same self/flake visibility
  # problem `src` above was just changed to avoid, since it'd still be
  # reading through this repo's own submodule checkout.
  vendoredLockFiles = map (lockFile: rustPlatform.importCargoLock { inherit lockFile; }) [
    "${src}/Cargo.lock"
    "${src}/library/Cargo.lock"
    "${src}/library/backtrace/Cargo.lock"
    "${src}/library/compiler-builtins/Cargo.lock"
    "${src}/library/portable-simd/Cargo.lock"
    "${src}/library/stdarch/Cargo.lock"
    "${src}/src/bootstrap/Cargo.lock"
  ];
in
stdenv.mkDerivation {
  pname = "rustc-salsola";
  version = "unstable-2026-10-24";

  inherit src;

  nativeBuildInputs = [ python3 cmake ninja git curl pkg-config autoPatchelfHook ];
  buildInputs = [ stdenv.cc.cc.lib zlib openssl curl ];

  # autoPatchelfHook's normal automatic phase (over $out, after
  # installPhase) is left enabled, and does real work here, not just
  # stage0/ci-llvm's: bootstrap copies several of ci-llvm's own tool
  # binaries (llc, llvm-nm, rust-objcopy, ...) straight into the final
  # sysroot's lib/rustlib/<host>/bin/, still carrying the RPATH the manual
  # `autoPatchelf "$llvm_root"` call below gave them - which points at
  # their *build-time* location (/build/...), not their copy's final
  # location in $out. Nix's own reference scan correctly rejects that
  # (confirmed by hitting it directly: "forbidden reference to /build/").
  # The automatic phase re-patches those copies against $out's own already
  # -copied libLLVM.so instead, which is what's actually needed; the
  # manual calls below are additionally still needed on top of this, for
  # stage0/LLVM to be executable *during* the build, well before $out
  # exists for this phase to run over.

  postPatch = ''
    cat > config.toml <<EOF
    profile = "compiler"
    change-id = 137215

    [build]
    host = ["${stage0Host}"]
    target = ["${stage0Host}", "${target}"]
    patch-binaries-for-nix = false

    [rust]
    incremental = true
    EOF

    # Makes the LLVM-sha resolution above work even when `.git` isn't
    # present at all (e.g. when src comes from Nix's own git/flake fetcher
    # via `nix develop '.?submodules=1'`, which - confirmed by testing it
    # directly - never hands back a real `.git`, regardless of `shallow`/
    # `submodules` settings, only a tree snapshot: this is a deliberate
    # property of Nix's git fetcher, not a flag to find). This is the
    # *same* mechanism rust-lang/rust's own non-git source tarballs use
    # (src/bootstrap/src/utils/channel.rs's `read_commit_info_file`/
    # `GitInfo::RecordedForTarball`) - a `git-commit-info` file at the
    # project root (sha, short-sha, commit-date, one per line) that
    # `detect_llvm_freshness()` reads directly instead of running any git
    # commands when `is_managed_git_subrepository()` is false. Harmless
    # when `.git` *is* present (the live-git path in that function takes
    # priority regardless), load-bearing when it's not.
    printf '%s\n%s\n%s\n' \
      "${llvmCiRustSha}" "${builtins.substring 0 9 llvmCiRustSha}" "2026-10-14" \
      > git-commit-info

    # Extract stage0 (rust-std + rustc + cargo) ourselves, merged into the
    # exact directory bootstrap.py's bin_root()/stage0_compiler expects,
    # patchelf the result, then write .rustc-stamp so both of bootstrap's
    # own downloader implementations see it as already-fresh and never try
    # to touch the network or extract it a second time themselves - see the
    # file-level comment above for why this (rather than pre-seeding a
    # cache dir and letting bootstrap's own extraction run) is what's
    # actually needed here.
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

    # Same idea for the CI LLVM tarball: extract into build/<host>/ci-llvm/
    # (what maybe_download_ci_llvm()'s llvm_root resolves to), patchelf,
    # then write .llvm-stamp with exactly the content
    # `maybe_download_ci_llvm()` computes (`format!("{}{}", llvm_sha,
    # llvm_assertions)` - the Rust `{}` formatting of a bool gives
    # "true"/"false" literally) so it's seen as already up to date.
    llvm_root="build/${stage0Host}/ci-llvm"
    mkdir -p "$llvm_root"
    tar xf ${stage0CiLlvm} -C "$llvm_root" --strip-components=2 \
      "rust-dev-nightly-${stage0Host}/rust-dev"
    # builder-config sits at the tarball's top level, a sibling of
    # rust-dev/ rather than inside it - bootstrap reads it directly from
    # ci-llvm/ (not ci-llvm/rust-dev/) to cross-check how this prebuilt
    # LLVM was itself configured, so it needs its own separate extraction.
    tar xf ${stage0CiLlvm} -C "$llvm_root" --strip-components=1 \
      "rust-dev-nightly-${stage0Host}/builder-config"
    autoPatchelf "$llvm_root"
    printf '%s%s' "${llvmCiRustSha}" "${lib.boolToString llvmAssertions}" > "$llvm_root/.llvm-stamp"

    # Vendored crates.io sources for both Cargo.lock files, merged into one
    # directory (vendor dirs are just plain <crate>-<version>/ subfolders +
    # a checksum manifest - no real conflict between the two sets, only
    # possible overlap is identical crate@version appearing in both, which
    # is harmless duplication, not a collision).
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

  # bootstrap's downloaded cargo wants a real, writable $HOME to put its
  # registry cache in - not set by default in a Nix build environment.
  # LD_LIBRARY_PATH: the *freshly-built* stage1 rustc needs libstdc++.so.6
  # too, same issue (and same fix) shell.nix already documents for the
  # hand-built stage1 rustc this derivation is meant to replace -
  # autoPatchelf (used above for stage0/ci-llvm, both prebuilt) can't help
  # here since this binary doesn't exist until partway through this same
  # buildPhase, and bootstrap turns around and executes it again later in
  # the same invocation (to build std with the compiler it just built).
  buildPhase = ''
    export HOME=$TMPDIR
    export LD_LIBRARY_PATH="${stdenv.cc.cc.lib}/lib''${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    ./x build library/std library/proc_macro --target ${stage0Host},${target}
  '';

  # build/x86_64-unknown-linux-gnu/stage1/ is the same directory
  # .cargo/config.toml's `rustc` path already points at by hand today.
  # The explicit `autoPatchelf $out` at the end is not optional fixup-hook
  # redundancy: it's load-bearing, and has to live *here*, not in
  # `postInstall`. A `postInstall` hook is only ever invoked by the
  # *default* installPhase's own `runHook postInstall` call - since this
  # custom installPhase replaces that default outright, a `postInstall`
  # attribute here would silently never run at all (confirmed by trying
  # exactly that first: zero autoPatchelf output for $out, not even a
  # skipped/no-op message - the hook simply never fired). Needed in the
  # first place because the ci-llvm tool binaries (llc, llvm-nm, ...)
  # bootstrap copies into $out still carry the RPATH the manual
  # `autoPatchelf "$llvm_root"` call in postPatch gave them, pointing at
  # their *build-time* location (/build/...) - the separate, automatic
  # fixupPhase that autoPatchelfHook schedules does not seem to re-patch
  # these (most likely because that build-time path is still genuinely
  # present on disk at fixup time, so dependency resolution against the
  # stale RPATH still "succeeds" and whatever heuristic decides "does this
  # need patching" sees nothing wrong) - confirmed empirically, the exact
  # same "forbidden reference to /build/" binaries came back unpatched
  # even with that automatic phase left enabled.
  installPhase = ''
    mkdir -p $out
    cp -r build/${stage0Host}/stage1/. $out/
    # lib/rustlib/{src/rust,rustc-src/rust}: symlinks back at this build's
    # own ephemeral source checkout (for the optional rust-src component /
    # IDE source browsing, not needed to use this as a compiler) - dangle
    # once /build/ is gone, which Nix's fixupPhase correctly refuses to
    # ship as-is.
    rm -f $out/lib/rustlib/src/rust $out/lib/rustlib/rustc-src/rust
    autoPatchelf $out
  '';

  meta = {
    description = "Custom rustc (stage1) targeting ${target}, from the salsola branch of https://github.com/elttil/rust";
    platforms = lib.platforms.linux;
  };
}
