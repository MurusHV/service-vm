<!-- SPDX-FileCopyrightText: 2026 Murus contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Service-VM root filesystem inputs

- `init` — service-only init. It mounts proc, sysfs, devtmpfs and tmpfs; prints
  `[service] linux booted`; execs `/usr/bin/murus-service` if that file is
  executable; otherwise it stays in a sleep loop as PID 1. There is no
  systemd, no network login and no package manager.
- `usr/bin/murus-service` — the compiled blk/net/vsock backend daemon is
  overlaid here by the `guests` build from `tarball/artifacts/murus-service`; this
  tree does not vendor the binary.
- `usr/bin/README.md` — notes explaining the backend binary path.

The `guests` repository uses the `/usr` tree from this directory as an overlay
in the shared initramfs and in the ext2 rootfs image (`/bin/busybox`, the
common `/init` and the backend binary come from `guests` and its inputs). The service-only `/init` here is kept for
booting the service-VM root directly, for example from an ext2 `/dev/vda`; the
common init embedded in the Image switches to that rootfs when the kernel
command line contains `root=/dev/vda`.

The rootfs deliberately contains no startup-time downloads and no dependence
on host files: it is assembled from the pinned BusyBox binary and tracked
inputs plus scripts.
