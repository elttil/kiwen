# kiwen

An attempt at a modern capability-based microkernel OS targeting amd64.

kiwen aims to give desktops and servers a reasonable security model,
while, unlike ChromeOS, it is designed to appeal to power users. Services
can be tightly sandboxed, while the desktop and terminal keep their
broad control over the system. Due to the capability model, sandboxing
gets first-class treatment: the granular control falls naturally out of
the capability design, where Linux and the BSDs add seccomp, Capsicum
and jails on top of existing structures.

The OS can be seen as UNIX-like, though this is primarily for
portability and POSIX functions act more like shims to the underlying
design.

Successor to [sbOS](https://github.com/elttil/sbOS) (2023–2025), an OS I
used to first learn osdev. kiwen has been developed privately from
around 2025 and published here in December 2026.

## Screenshots

![vim in a terminal next to sysmon](screenshots/shot1.png)

*sysmon on the left, and a terminal on the right running vim on
`kernel/kmalloc.c`.*

![mpv next to sysmon](screenshots/shot3.png)

*mpv playing Touhou Gensou Mangekyou - The Memories of Phantasm, with
sysmon on the right.*

## Quick start

With Nix (flakes enabled) and a machine that can run KVM:

```sh
git clone https://github.com/elttil/kiwen.git
cd kiwen
git submodule update --init kernel/acpi/uACPI
nix develop --profile .dev-profile   # first time: builds the toolchain
./meta/build.sh
./meta/run.sh
```

The first `nix develop` compiles the cross toolchain (Binutils, GCC and
Rust), which takes a long time; GCC alone is around half an hour.
Everything after that is quick.

## The toolchain

The OS is built with its own GCC, Binutils and Rust, targeting
`x86_64-salsola`.

### With Nix

Enable flakes once. On NixOS, in `configuration.nix`:

```nix
nix.settings.experimental-features = [ "nix-command" "flakes" ];
```

Elsewhere, add `experimental-features = nix-command flakes` to
`~/.config/nix/nix.conf`.

Build the toolchain and save the shell as a profile:

```sh
nix develop --profile .dev-profile
```

From then on, enter the shell from the saved profile:

```sh
nix develop ./.dev-profile
```

This skips evaluating the flake, so it is close to instant. The `./`
matters: without it Nix reads `.dev-profile` as a flake name. The profile
also keeps the toolchain from being removed by `nix-collect-garbage`.

Run `nix develop --profile .dev-profile` again after changing
`flake.nix`, `flake.lock`, `shell.nix` or anything in `toolchain/`.
`.dev-profile` points into your own Nix store, so git ignores it and each
machine makes its own.

Changes to the OS's headers or libc do not rebuild the toolchain. GCC
and Binutils are built against an empty sysroot, and the OS build points
them at the real headers and libraries in `sysroot/` on the command line.

Without flakes, `nix-shell` gives the same shell, but evaluates it on
every entry.

### Without Nix

Needs a C compiler, make, bison, flex, texinfo, GMP, MPFR and MPC.

```sh
git submodule update --init toolchain/binutils-gdb toolchain/gcc
./toolchain/build-binutils.sh
./toolchain/build-gcc.sh
export PATH="$PWD/toolchain/bin/bin:$PATH"
```

Rust is optional here; without it the build skips the Rust programs. To
build it, with cargo installed:

```sh
git submodule update --init toolchain/rust
./meta/build_rust.sh --std
```

## Building the OS

The Nix shell has everything this needs. Without Nix, install nasm,
grub-mkrescue, xorriso, mke2fs, clang-format, meson, ninja, pkg-config,
libffi, expat and curl.

```sh
git submodule update --init kernel/acpi/uACPI
./meta/build.sh
```

This produces `kernel/salsola.iso` and `meta/disk.img`. Later runs only
rebuild what changed; `./meta/build.sh clean` rebuilds everything.

The first build downloads libwayland and libffi and builds them into
`thirdparty/wayland/build/`. After editing `thirdparty/wayland/wayland.patch`,
delete `thirdparty/wayland/build/` so the patch is applied again.

## Running

Needs QEMU and access to KVM (`/dev/kvm`).

```sh
./meta/run.sh
```

The serial log goes to the terminal and to `logs/serial.log`. The
machine has a virtio GPU, a virtio network card and 2 GiB of memory.

Options:

| Option               | Effect                                          |
| -------------------- | ----------------------------------------------- |
| `--headless`         | No display window                               |
| `--cores=N`          | Number of CPU cores (default 4)                 |
| `--nic=DEVICE`       | QEMU network device (default `virtio-net`)      |
| `--tap=IFNAME`       | Use a tap interface instead of user networking  |
| `--iommu`            | q35 machine with an Intel IOMMU                 |
| `--audio[=FILE]`     | AC'97 sound card recorded to a WAV file         |
| `--audio-out[=DRV]`  | AC'97 sound card played on the host (`pipewire`)|

## Creating a USB image

```sh
./meta/make_usb_image.sh
```
