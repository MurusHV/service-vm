<!-- SPDX-FileCopyrightText: 2026 Murus contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Service-VM backend binary location

This directory holds the service-VM `/usr/bin` overlay and deliberately
ships no placeholder binary. The guest build overlays the compiled service-VM daemon
from `tarball/artifacts/murus-service` onto `/usr/bin/murus-service` in both the
service rootfs and the embedded initramfs; the common `/init` executes it
only when that file is executable, so the real daemon never replaces a stub.
