<!-- SPDX-FileCopyrightText: 2026 Murus contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Murus service VM

## Workspace checkout

The complete Phase 1 / Phase 1.5 workspace (six repositories) is described by the
[`manifest`](https://github.com/MurusHV/manifest) repository:

```sh
repo init -u https://gitee.com/murus/manifest.git -b develop
repo sync -j4
```

This repository is checked out as the sibling `service-vm/` of `murus/` and
`guests/`. The end-to-end build order and toolchain requirements are in
[`manifest/README.md`](https://github.com/MurusHV/manifest/blob/develop/README.md)
and `docs/murus-archive/design/toolchain-setup.md`.


Inputs for the Murus service-VM user space: the static BusyBox configuration,
the service-only `/init`, and the service-VM backend daemon. The actual
kernel, initramfs and image assembly scripts live in the sibling `guests`
repository; this repository supplies the BusyBox binary, the service-only
`/init` and the service-VM `/usr` overlay used only by the service role
image. Guest1/guest2 images consume no service overlay or daemon. The
service-role image (`Image.service` / `service-linux.img`) is complete for the
QEMU form under the Phase 1.5 role split (ADR-019 / M7); real-board integration
and image signing remain Phase 2.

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
that cannot (the top-level `LICENSE`). `LICENSE` is the aggregate Apache-2.0 license for Murus-owned work;
the BusyBox configuration and BusyBox itself remain GPL-2.0-only.

## Contents

- `busybox/murus-busybox.config` — full BusyBox 1.36.1 `.config` with
  `CONFIG_STATIC=y`, ash/sh, mount, mdev, ip, ifconfig, udhcpc, sleep,
  switch_root and the standard utility applets.
- `busybox/busybox-1.36.1.sha256` — upstream URL, mirror, tag and SHA-256.
- `rootfs/init` — service-VM-only init used by the service role image. Mounts
  proc/sys/dev/tmpfs, switches to a `root=/dev/vd*` rootfs when present,
  reads `/etc/murus-role`, prints `murus-role: service` and `[service] linux
  booted`, supports `murus.console=shell`, and execs
  `/usr/bin/murus-service` only when the command line advertises `murus.virtio=`;
  otherwise it stays alive as PID 1 (no systemd). It does not run guest tests.
- `daemon/murus-service.c` — service-VM backend. Maps the three virtio-mmio
  register pages (`blk`, `net`, `vsock`) and the peer ADAS RAM via `/dev/mem`,
  loads `/rootfs.ext2` into a 64 MiB RAM disk, and serves virtio-blk,
  virtio-net (ARP and ICMP echo for internal peer `10.0.2.2`) and virtio-vsock
  (CID 2 echo server on port 1234). With the explicit test-only boot token
  `murus.sa004_test=halt`, the daemon also exposes vsock control port 1235
  after backend initialization; a `halt` request there prints
  `isolation-2 halt requested` and initiates the deliberate service-VM
  poweroff for the fault-isolation test. No fixed timer schedules that halt.
  The owner has a read-only mapping of the
  register page (reads are direct); every owner write traps in Murus and is
  forwarded as a raw event to this daemon through a mailbox at `0x800`. The
  daemon implements feature words, per-queue configuration and the
  selected-queue view exposed in the shared page (`service_show_queue`).
  Completions interrupt the owner by writing `InterruptStatus` through the
  read-only notification alias. Murus passes one generic
  `murus.virtio=<base>` / `murus.virtio_notify=<alias>` bootarg pair per device
  in configuration order (`blk`, `net`, `vsock`), with the alias at
  `reg_base+0x01000000`; the daemon maps both and also accepts named
  `murus.virtio_blk/net/vsock=` and
  `murus.virtio_notify_blk/net/vsock=` tokens, which take precedence. The
  canonical page is read-write for the service VM; the owner is read-only and
  the alias is used for interrupts. Peer RAM is mapped through
  `/dev/mem` as Device memory in this guest, so descriptor payloads are copied
  with byte-wise volatile loads/stores; a wide unaligned access would raise
  SIGBUS even when the address is backed by Normal memory at stage 2. The daemon installs
  SIGBUS/SIGSEGV diagnostics (fault address, PC, current step and whether the
  address is in peer RAM or an MMIO/notify page). Licensed Apache-2.0.
- `rootfs/usr/bin/README.md` — explains that `/usr/bin/murus-service` is the
  backend path. The compiled daemon is supplied as
  `tarball/artifacts/murus-service` and overlaid only into the service role
  rootfs and initramfs by the `guests` build; guest role images contain no
  service overlay or daemon, and no shell-script placeholder is shipped.
- `scripts/build-busybox.sh` — verifies/downloads the BusyBox tarball, installs
  the tracked config, builds static aarch64 BusyBox and writes
  `tarball/artifacts/busybox` in the workspace.
- `scripts/build-service.sh` — compiles the static backend daemon to
  `tarball/artifacts/murus-service`.

## Build

The script uses the workspace toolchain layout by default; set `PATH` as
described in `guests/README.md`.

```sh
export PATH="$HOME/.local/aarch64-unknown-linux-gnu/bin:$HOME/.local/bin:$PATH"
service-vm/scripts/build-busybox.sh
service-vm/scripts/build-service.sh
```

Environment overrides: `BUSYBOX_SRC`, `BUSYBOX_TARBALL`, `OUT_DIR`,
`BUILD_DIR`, `JOBS`, `CROSS_COMPILE`. The result is a statically linked
aarch64 ELF; confirm with `file tarball/artifacts/busybox` ("statically linked").

The backend daemon is compiled from `daemon/murus-service.c` with a static
aarch64 toolchain. `service-vm/scripts/build-service.sh` does this and writes
`tarball/artifacts/murus-service`; `guests/scripts/build-all.sh` invokes it by default
(use `SKIP_SERVICE=1` and `SERVICE_BINARY` to supply a prebuilt binary).
The service-VM userspace is **musl** static (`busybox` and `murus-service`),
not the glibc sysroot. Provide an aarch64 musl cross toolchain and point
`CROSS_COMPILE` at it, for example:

```sh
export CROSS_COMPILE=/opt/musl/bin/aarch64-linux-musl-
service-vm/scripts/build-busybox.sh
service-vm/scripts/build-service.sh
```

The scripts prefer a musl `CROSS_COMPILE` when it is on `PATH`; the workspace
artifacts and the untracked `tarball/artifacts/SHA256SUMS` record the resulting musl binaries. The
CI and this workspace can install a minimal Alpine v3.20 musl 1.2.5 sysroot
with `guests/scripts/install-musl-toolchain.sh`, which creates the
`aarch64-linux-musl-gcc` wrapper used by these scripts.

## Service-VM backend layout

The service role runs from its own initramfs (`initramfs.service.cpio.gz`,
embedded in `Image.service`) and has no `root=` in the normal service-VM
configuration. Its root contains:

```
/etc/murus-role             text `service`
/init                       service-only shell init (service-vm/rootfs/init)
/bin/busybox                static BusyBox; applet symlinks in /bin and /sbin
/usr/bin/murus-service      static service-VM backend daemon (blk/net/vsock)
/rootfs.ext2                service rootfs.ext2 loaded into the daemon's 64 MiB RAM disk
```

The matching `rootfs.service.ext2` contains the same userspace payload and the
`service` marker, but no guest test binaries. Guest1/guest2 images separately
carry their own `/init`, tests and rootfs, so the old single rootfs mixing is
removed. `/init` starts `/usr/bin/murus-service` only after the role marker,
`[service] linux booted`, and a `murus.virtio=` command-line check; otherwise
it stays alive. The daemon requires `/dev/mem`; the kernel profile enables
`CONFIG_DEVMEM=y` and disables `CONFIG_STRICT_DEVMEM`
(`# CONFIG_STRICT_DEVMEM is not set`).
