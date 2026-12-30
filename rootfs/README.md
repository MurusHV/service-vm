<!-- SPDX-FileCopyrightText: 2026 Murus contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Service-VM root filesystem inputs

- `init` — service-only init used by the service role image. It mounts proc,
  sysfs, devtmpfs and tmpfs; switches to a `root=/dev/vd*` rootfs when
  requested; prints `murus-role: service` and `[service] linux booted`;
  supports `murus.console=shell`; and execs `/usr/bin/murus-service` only when
  the command line advertises virtio devices, otherwise it stays in a sleep
  loop as PID 1. There is no systemd, no network login and no package manager.
- `usr/bin/murus-service` — the compiled blk/net/vsock backend daemon is
  overlaid here by the `guests` build from `tarball/artifacts/murus-service`; this
  tree does not vendor the binary.
- `usr/bin/README.md` — notes explaining the backend binary path.

The `guests` repository uses the `/usr` tree from this directory as an overlay
only in the service role initramfs and service role ext2 rootfs image. BusyBox
and the backend binary come from `guests` and its inputs. The service role
image uses this service-only `/init`; guest1/guest2 images use
`guests/rootfs/init.guest` and contain neither this init nor the overlay. The
compatibility shared image remains separate as the transitional input for the
existing scenario set. The service init switches to a role rootfs when the
kernel command line contains `root=/dev/vda`.

The rootfs deliberately contains no startup-time downloads and no dependence
on host files: it is assembled from the pinned BusyBox binary and tracked
inputs plus scripts.
