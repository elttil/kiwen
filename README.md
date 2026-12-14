# kiwen

An attempt at a modern capability based UNIX-like microkernel OS
targeting amd64.

## Building the Toolchain

This project has a custom GCC, Binutils and Rust toolchain.

### Build the Toolchain (NixOS)

#### With flakes

Enable flakes once, in `configuration.nix`:

```nix
nix.settings.experimental-features = [ "nix-command" "flakes" ];
```

then:

```sh
nix develop
```

#### Without flakes

```sh
nix-shell
```

### Build the Toolchain (other distributions)

Needs a C compiler, make, bison, flex, texinfo, GMP, MPFR and MPC.

```sh
git submodule update --init toolchain/binutils-gdb toolchain/gcc
./toolchain/build-binutils.sh
./toolchain/build-gcc.sh
export PATH="$PWD/toolchain/bin/bin:$PATH"
```

### Rust (other distributions)

Optional: without it the build skips the Rust programs. The Nix shell
already has it. Otherwise this needs cargo:

```sh
git submodule update --init toolchain/rust
./meta/build_rust.sh --std
```

## Building the OS

Needs nasm, grub-mkrescue, xorriso, mke2fs and clang-format, and meson,
ninja, pkg-config, libffi, expat and curl for libwayland. The Nix shell
has them all.

```sh
git submodule update --init kernel/acpi/uACPI
./meta/build.sh
```

This produces `kernel/salsola.iso` and `meta/disk.img`.

## Running

Needs QEMU.

```sh
./meta/run.sh
```

Logs go to `logs/serial.log`.

## Creating an USB image

```sh
./meta/make_usb_image.sh
```
