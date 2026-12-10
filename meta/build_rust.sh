#!/bin/bash
# SPDX-License-Identifier: 0BSD
# Usage:
#   ./meta/build_rust.sh httpd_rs
#   ./meta/build_rust.sh echoserver_rs
#   ./meta/build_rust.sh zap_rs --example read_file
#   ./meta/build_rust.sh --std          # rebuild std itself, then nothing else
#   ./meta/build_rust.sh --available    # exit 0 when cargo and a salsola rustc exist
set -e
scriptdir="$(dirname "$0")"
cd "$scriptdir/.."

crate="$1"
shift || true

# stage0's rustc has no RPATH for libz.so.1; take the directory stage1 resolves it from.
stage0_library_path() {
    local stage1="toolchain/rust/build/x86_64-unknown-linux-gnu/stage1/bin/rustc"
    local libz
    libz="$(ldd "$stage1" 2>/dev/null | awk '/libz\.so\.1 =>/ { print $3 }')"
    if [ -n "$libz" ] && [ -e "$libz" ]; then
        dirname "$libz"
        return
    fi
    pkg-config --variable=libdir zlib 2>/dev/null
}

if [ "$crate" = "--std" ]; then
    libz_dir="$(stage0_library_path)"
    libstdcxx_dir="$(dirname "$(g++ -print-file-name=libstdc++.so.6 2>/dev/null)")"
    export LD_LIBRARY_PATH="$libz_dir:$libstdcxx_dir${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    export HOME="${HOME:-${TMPDIR:-/tmp}}"
    cd toolchain/rust
    # The host target builds the proc macros zap_rs_macros needs.
    ./x build library/std library/proc_macro \
        --target x86_64-unknown-linux-gnu,x86_64-unknown-salsola
    echo "build_rust.sh: std rebuilt - now build the crate that needs it"
    exit 0
fi

stage1="$PWD/toolchain/rust/build/x86_64-unknown-linux-gnu/stage1/bin/rustc"
if [ -z "$RUSTC" ] && [ -x "$stage1" ]; then
    export RUSTC="$stage1"
    # The stage1 rustc links libstdc++, which NixOS does not put on the loader path.
    libstdcxx="$(g++ -print-file-name=libstdc++.so.6 2>/dev/null)"
    if [ -n "$libstdcxx" ] && [ -e "$libstdcxx" ]; then
        export LD_LIBRARY_PATH="$(dirname "$libstdcxx")${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    fi
fi

if [ "$crate" = "--available" ]; then
    command -v cargo >/dev/null || exit 1
    "${RUSTC:-rustc}" --print target-list 2>/dev/null | grep -qx x86_64-unknown-salsola
    exit
fi

if [ -z "$crate" ] || [ ! -d "userland/$crate" ]; then
    echo "usage: $0 <crate-under-userland/> [--example <name>]" >&2
    echo "available crates:" >&2
    ls -d userland/*_rs 2>/dev/null | xargs -n1 basename | sed 's/^/  /' >&2
    exit 1
fi

cd "userland/$crate"
cargo build --release "$@"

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
