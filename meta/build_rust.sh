#!/bin/bash
# SPDX-License-Identifier: 0BSD
# Builds one of the userland/*_rs crates (or a zap_rs example) against the
# in-repo custom rustc and installs the resulting binary into sysroot/bin,
# so it shows up at /bin/<name> next boot. Run this yourself instead of
# asking for help every time - see userland/helloworld_rs/.cargo/config.toml
# for why cargo is pointed at toolchain/rust/'s stage1 rustc in the first
# place.
#
# Usage:
#   ./meta/build_rust.sh httpd_rs
#   ./meta/build_rust.sh echoserver_rs
#   ./meta/build_rust.sh zap_rs --example read_file
#   ./meta/build_rust.sh --std          # rebuild std itself, then nothing else
#
# --std is here because a change under toolchain/rust/library/ reaches
# nothing otherwise: nix-build toolchain -A rustSalsola fetches a pinned
# GitHub rev rather than the submodule's working tree, so the local
# ./x build that .cargo/config.toml's stage1 rustc comes out of is the only
# path that sees an edit. Rebuild std with this, then the crate.
#
# After this, run ./meta/install.sh to copy sysroot/ onto the disk image,
# then ./meta/run.sh to boot (or just ./meta/all.sh for build+install+run -
# but that also rebuilds the kernel/C services, which this script doesn't
# need).
set -e
scriptdir="$(dirname "$0")"
cd "$scriptdir/.."

crate="$1"
shift || true

# NixOS: stage0's rustc has no RPATH for libz.so.1 and there is no ldconfig
# cache to fall back on, so `./x` dies with exit 127 before it compiles
# anything. stage1's rustc links the same library and *does* carry an RPATH
# for it, so the directory it resolves to is the one stage0 is missing -
# read it back out rather than hardcoding a store path, so this tracks
# whatever the toolchain was actually built against.
#
# Only the std build needs this. A crate build runs stage1, which resolves
# libz on its own.
stage0_library_path() {
    local stage1="toolchain/rust/build/x86_64-unknown-linux-gnu/stage1/bin/rustc"
    local libz
    libz="$(ldd "$stage1" 2>/dev/null | awk '/libz\.so\.1 =>/ { print $3 }')"
    if [ -n "$libz" ] && [ -e "$libz" ]; then
        dirname "$libz"
        return
    fi
    # No stage1 yet, or it stopped needing libz: ask pkg-config instead.
    pkg-config --variable=libdir zlib 2>/dev/null
}

if [ "$crate" = "--std" ]; then
    libz_dir="$(stage0_library_path)"
    libstdcxx_dir="$(dirname "$(g++ -print-file-name=libstdc++.so.6 2>/dev/null)")"
    export LD_LIBRARY_PATH="$libz_dir:$libstdcxx_dir${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    # x writes into $HOME; a plain shell outside nix-shell may not have one
    # that is writable from here.
    export HOME="${HOME:-${TMPDIR:-/tmp}}"
    cd toolchain/rust
    # Both targets: the host one is what builds proc macros for the
    # cross build, so leaving it out breaks any crate using zap_rs_macros.
    ./x build library/std library/proc_macro \
        --target x86_64-unknown-linux-gnu,x86_64-unknown-salsola
    echo "build_rust.sh: std rebuilt - now build the crate that needs it"
    exit 0
fi

if [ -z "$crate" ] || [ ! -d "userland/$crate" ]; then
    echo "usage: $0 <crate-under-userland/> [--example <name>]" >&2
    echo "available crates:" >&2
    ls -d userland/*_rs 2>/dev/null | xargs -n1 basename | sed 's/^/  /' >&2
    exit 1
fi

# NixOS: the stage1 rustc dynamically links libstdc++, which isn't on the
# default loader path (NixOS has no ldconfig cache to check against - the
# library just plain isn't found unless something puts its directory on
# LD_LIBRARY_PATH). shell.nix already exports this inside `nix
# develop`/`nix-shell`; resolving it fresh here too (prepended, so it
# doesn't clobber anything a caller already set) means this script also
# works from a plain shell outside that environment.
libstdcxx="$(g++ -print-file-name=libstdc++.so.6 2>/dev/null)"
if [ -n "$libstdcxx" ] && [ -e "$libstdcxx" ]; then
    export LD_LIBRARY_PATH="$(dirname "$libstdcxx")${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
fi

cd "userland/$crate"
cargo build --release "$@"

# Figure out what binary just got produced: a plain crate build produces
# target/x86_64-unknown-salsola/release/<crate>; `--example foo` produces
# .../release/examples/foo instead.
out_dir="target/x86_64-unknown-salsola/release"
bin_name="$crate"
if [ "$1" = "--example" ]; then
    out_dir="$out_dir/examples"
    bin_name="$2"
fi

built="$out_dir/$bin_name"
if [ ! -f "$built" ]; then
    echo "build_rust.sh: expected binary at $crate/$built, but it's not there - nothing to install" >&2
    exit 1
fi

cd ../..
cp "userland/$crate/$built" "sysroot/bin/$bin_name"
if [ -f "userland/$crate/unit" ]; then
    mkdir -p "sysroot/services/generic/$crate"
    cp "userland/$crate/unit" "sysroot/services/generic/$crate/"
fi
echo "build_rust.sh: installed sysroot/bin/$bin_name"
