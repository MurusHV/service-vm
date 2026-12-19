<!-- SPDX-FileCopyrightText: 2026 Murus contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Murus service VM

Inputs for the Murus service-VM user space: the static BusyBox configuration,
the service-only `/init`, and the M3 service-VM backend daemon. The actual
kernel, initramfs and image assembly scripts live in the sibling `guests`
repository; this repository supplies the BusyBox binary and the service-VM
`/usr` overlay used by that build.

BusyBox itself is consumed as the pinned upstream 1.36.1 tarball (no fork
repository). See [`busybox/README.md`](busybox/README.md) for the config
generation approach and [`rootfs/README.md`](rootfs/README.md) for the init.

## License map

| Path | License | Notes |
| --- | --- | --- |
| `scripts/`, `daemon/`, `rootfs/init`, `rootfs/usr/bin/README.md`, this README | Apache-2.0 | Murus-owned code/scripts |
| `busybox/murus-busybox.config` | GPL-2.0-only | Build configuration for GPL-2.0-only BusyBox 1.36.1 |
| BusyBox 1.36.1 source (not vendored) | GPL-2.0-only | Downloaded and SHA-256 verified at build time |
| `busybox/busybox-1.36.1.sha256` | Apache-2.0 | Provenance data for the upstream tarball |
| `LICENSES/Apache-2.0.txt`, `LICENSES/GPL-2.0-only.txt` | — | Full license texts |

Every source file carries an SPDX header; `REUSE.toml` annotates the files
that cannot (the top-level `LICENSE` and `artifacts.lock`, the latter in
`guests`). `LICENSE` is the aggregate Apache-2.0 license for Murus-owned work;
the BusyBox configuration and BusyBox itself remain GPL-2.0-only.

## Contents

- `busybox/murus-busybox.config` — full BusyBox 1.36.1 `.config` with
  `CONFIG_STATIC=y`, ash/sh, mount, mdev, ip, ifconfig, udhcpc, sleep,
  switch_root and the standard diagnostic applets.
- `busybox/busybox-1.36.1.sha256` — upstream URL, mirror, tag and SHA-256.
- `rootfs/init` — service-VM init. Mounts proc/sys/dev/tmpfs, prints
  `[service] linux booted`, execs `/usr/bin/murus-service` when present, and
  otherwise sleeps (PID 1 never exits; no systemd).
- `daemon/murus-service.c` — M3 service-VM backend. Maps the virtio-mmio
  register page and the peer ADAS RAM via `/dev/mem`, loads `/rootfs.ext2` into
  a 64 MiB RAM disk, and completes virtio-blk requests. Licensed Apache-2.0.
- `rootfs/usr/bin/README.md` — explains that `/usr/bin/murus-service` is the
  backend path. The compiled daemon is supplied as `tarball/m3/murus-service`
  and overlaid into both the rootfs and the initramfs by the `guests` build;
  no shell-script placeholder is shipped.
- `scripts/build-busybox.sh` — verifies/downloads the BusyBox tarball, installs
  the tracked config, builds static aarch64 BusyBox and writes
  `tarball/m3/busybox` in the workspace.

## Build

The script uses the workspace toolchain layout by default; set `PATH` as
described in `guests/README.md`.

```sh
export PATH="$HOME/.local/aarch64-unknown-linux-gnu/bin:$HOME/.local/bin:$PATH"
service-vm/scripts/build-busybox.sh
```

Environment overrides: `BUSYBOX_SRC`, `BUSYBOX_TARBALL`, `OUT_DIR`,
`BUILD_DIR`, `JOBS`, `CROSS_COMPILE`. The result is a statically linked
aarch64 ELF; confirm with `file tarball/m3/busybox` ("statically linked").

The backend daemon is compiled separately from `daemon/murus-service.c` with a
static aarch64 toolchain, for example:

```sh
mkdir -p tarball/m3
aarch64-linux-gnu-gcc -static -O2 -s \
  -o tarball/m3/murus-service daemon/murus-service.c
```

`guests/scripts/build-all.sh` consumes that prebuilt `tarball/m3/murus-service`
(override with `SERVICE_BINARY`); it does not compile the daemon itself.
The build currently uses the glibc-based `aarch64-linux-gnu-` toolchain
because an aarch64 musl cross toolchain is not installed on this host. Musl is
the intended long-term rootfs libc; switching toolchains only changes the
BusyBox binary, not the configuration or rootfs layout.

## Service-VM backend layout (M3)

The service role runs from the initramfs (no `root=`). Its rootfs contains:

```
/init                       role-aware or service-only shell init
/bin/busybox                static BusyBox; applet symlinks in /bin and /sbin
/usr/bin/murus-service      static M3 backend daemon
/rootfs.ext2                ext2 image loaded into the daemon's 64 MiB RAM disk
```

The same layout is present in the ext2 rootfs image produced by the `guests`
build. `/init` starts `/usr/bin/murus-service` after `[service] linux booted`
if it is executable; otherwise it sleeps. The daemon requires `/dev/mem`; the
kernel profile enables `CONFIG_DEVMEM=y` and disables
`CONFIG_STRICT_DEVMEM` (`# CONFIG_STRICT_DEVMEM is not set`).
