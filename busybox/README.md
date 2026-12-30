<!-- SPDX-FileCopyrightText: 2026 Murus contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# BusyBox 1.36.1 configuration

`murus-busybox.config` is a **full** BusyBox `.config`, not a
`savedefconfig` fragment. BusyBox 1.36.1 does not provide a `savedefconfig`
target (it fails with a missing target), so the full configuration is kept
here; this is also why the file is longer than the kernel defconfig in
`guests/kernel/murus-defconfig`.

The config is licensed **GPL-2.0-only** because it is a build input for the
GPL-2.0-only BusyBox 1.36.1 whose source is downloaded at build time. Only
`scripts/`, the initramfs init and the README reserving `rootfs/usr/bin` are
Murus-owned Apache-2.0 work.

## How the profile was generated

From the unmodified upstream `busybox-1.36.1` tree:

```sh
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- defconfig
# Enable a fully static binary (the arm64 defconfig has PIE off already):
#   CONFIG_STATIC=y
#   CONFIG_STATIC_LIBGCC=y
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- oldconfig </dev/null
```

The resulting `.config` was copied here with the SPDX header prepended.
`oldconfig` is re-run by `scripts/build-busybox.sh` so new Kconfig prompts can
never silently change the profile. Required properties checked by the build:

- `CONFIG_STATIC=y` (single static `/bin/busybox`, no shared libraries);
- ash/sh, mount, mdev, ip, ifconfig, udhcpc, sleep, switch_root;
- 64-bit aarch64, no systemd dependency.

## Rebuilding

```sh
export PATH="$HOME/.local/aarch64-unknown-linux-gnu/bin:$HOME/.local/bin:$PATH"
service-vm/scripts/build-busybox.sh
```

The script verifies `busybox-1.36.1.sha256`, extracts the upstream tarball to
`tarball/build/busybox-1.36.1` if needed, copies the tracked config over
`.config`, runs `oldconfig` and `make`, and installs the static binary as
`tarball/artifacts/busybox`. The tarball and build tree are not tracked.
