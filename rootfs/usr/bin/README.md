<!-- SPDX-FileCopyrightText: 2026 Murus contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Service-VM backend binary location

This directory holds the service-VM `/usr/bin` overlay and deliberately
ships no placeholder binary. The guest build overlays the compiled service-VM
daemon from `tarball/artifacts/murus-service` onto `/usr/bin/murus-service`
only in the service role rootfs and its embedded initramfs. Guest role images
contain no service overlay or daemon; the service `/init` executes it only
when the command line advertises the virtio devices it serves, so the real
daemon never replaces a stub.
