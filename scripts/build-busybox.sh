#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Murus contributors
# SPDX-License-Identifier: Apache-2.0
#
# Build the static aarch64 BusyBox used by the Murus service-VM initramfs.
# BusyBox is consumed as the pinned upstream 1.36.1 tarball (no fork); only
# busybox/murus-busybox.config is maintained here. The config is a full
# BusyBox .config with CONFIG_STATIC=y (BusyBox 1.36.1 has no savedefconfig
# target); see busybox/README.md for how it was generated.
set -euo pipefail

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
WORKSPACE_ROOT=${WORKSPACE_ROOT:-$(CDPATH= cd -- "$REPO_ROOT/.." && pwd)}
TARBALL_DIR=${TARBALL_DIR:-$WORKSPACE_ROOT/tarball}
BUILD_DIR=${BUILD_DIR:-$TARBALL_DIR/build}
OUT_DIR=${OUT_DIR:-$TARBALL_DIR/artifacts}
SOURCE_DIR=${BUSYBOX_SRC:-$BUILD_DIR/busybox-1.36.1}
TARBALL=${BUSYBOX_TARBALL:-$TARBALL_DIR/busybox-1.36.1.tar.bz2}
CHECKSUM=${BUSYBOX_CHECKSUM:-$REPO_ROOT/busybox/busybox-1.36.1.sha256}
CONFIG=${BUSYBOX_CONFIG:-$REPO_ROOT/busybox/murus-busybox.config}
OUT=${OUT:-$OUT_DIR/busybox}
CROSS_COMPILE=${CROSS_COMPILE:-}
ARCH=arm64
PYTHON=${PYTHON:-python3}
export PYTHONDONTWRITEBYTECODE=1

for dir in "${TOOLCHAIN_BIN:-$HOME/.local/aarch64-unknown-linux-gnu/bin}" "${LOCAL_BIN:-$HOME/.local/bin}"; do
    if [ -d "$dir" ]; then
        PATH="$dir:$PATH"
    fi
done
export PATH
if [ -z "${CROSS_COMPILE:-}" ]; then
    if command -v aarch64-linux-musl-gcc >/dev/null 2>&1; then
        CROSS_COMPILE=aarch64-linux-musl-
    else
        CROSS_COMPILE=aarch64-linux-gnu-
    fi
fi

if ! command -v "${CROSS_COMPILE}gcc" >/dev/null 2>&1; then
    echo "build-busybox: ${CROSS_COMPILE}gcc not found; set PATH or CROSS_COMPILE" >&2
    exit 1
fi
if ! command -v make >/dev/null 2>&1; then
    echo "build-busybox: make not found" >&2
    exit 1
fi
if [ ! -f "$CONFIG" ]; then
    echo "build-busybox: config not found: $CONFIG" >&2
    exit 1
fi

read -r expected filename < <(awk '!/^#/ && NF >= 2 {print $1, $2; exit}' "$CHECKSUM")
url=$(sed -n 's/^# Upstream URL:[[:space:]]*//p' "$CHECKSUM" | head -n 1)
mirror=$(sed -n 's/^# Mirror URL:[[:space:]]*//p' "$CHECKSUM" | head -n 1)
: "${expected:?build-busybox: no checksum in $CHECKSUM}"
: "${filename:=busybox-1.36.1.tar.bz2}"
sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    else
        shasum -a 256 "$1" | awk '{print $1}'
    fi
}
verify_tarball() {
    [ -f "$TARBALL" ] || return 1
    [ "$(sha256_file "$TARBALL")" = "$expected" ] || return 2
}

if [ ! -f "$SOURCE_DIR/Makefile" ]; then
    if ! verify_tarball; then
        rc=$?
        if [ "$rc" -eq 2 ]; then
            echo "build-busybox: SHA-256 mismatch for $TARBALL" >&2
            exit 1
        fi
        mkdir -p "$TARBALL_DIR"
        tmp="$TARBALL.download.$$"
        rm -f "$tmp"
        got=0
        for candidate in "$url" "$mirror"; do
            [ -n "$candidate" ] || continue
            echo "build-busybox: downloading $candidate"
            if command -v curl >/dev/null 2>&1; then
                curl -fL --retry 3 --connect-timeout 20 -o "$tmp" "$candidate" || true
            elif command -v wget >/dev/null 2>&1; then
                wget -O "$tmp" "$candidate" || true
            else
                break
            fi
            if [ -f "$tmp" ] && [ "$(sha256_file "$tmp")" = "$expected" ]; then
                mv "$tmp" "$TARBALL"
                got=1
                break
            fi
            rm -f "$tmp"
        done
        if [ "$got" -ne 1 ]; then
            echo "build-busybox: could not obtain a verified BusyBox tarball" >&2
            exit 1
        fi
    fi
    echo "build-busybox: extracting $TARBALL"
    mkdir -p "$(dirname -- "$SOURCE_DIR")"
    tar -xf "$TARBALL" -C "$(dirname -- "$SOURCE_DIR")"
    if [ ! -d "$SOURCE_DIR" ]; then
        mv "$(dirname -- "$SOURCE_DIR")/busybox-1.36.1" "$SOURCE_DIR"
    fi
fi
verify_tarball

cp "$CONFIG" "$SOURCE_DIR/.config"
# Resolve any Kconfig defaults non-interactively. If new prompts appear, this
# fails instead of silently changing the service-VM rootfs configuration.
make -C "$SOURCE_DIR" ARCH="$ARCH" CROSS_COMPILE="$CROSS_COMPILE" oldconfig </dev/null
if [ -z "${JOBS:-}" ]; then
    JOBS=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)
fi
echo "build-busybox: building static BusyBox with -j$JOBS"
make -C "$SOURCE_DIR" ARCH="$ARCH" CROSS_COMPILE="$CROSS_COMPILE" -j"$JOBS"

if ! grep -q '^CONFIG_STATIC=y' "$SOURCE_DIR/.config"; then
    echo "build-busybox: CONFIG_STATIC is not enabled in the resolved .config" >&2
    exit 1
fi
mkdir -p "$(dirname -- "$OUT")"
install -m 0755 "$SOURCE_DIR/busybox" "$OUT"

if command -v file >/dev/null 2>&1; then
    file "$OUT"
fi
echo "build-busybox: $OUT"
echo "build-busybox: size $(wc -c < "$OUT") bytes sha256 $(sha256_file "$OUT")"
echo "build-busybox: source tarball sha256 $expected"
