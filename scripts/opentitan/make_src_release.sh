#!/bin/bash
# Copyright 2026 Google LLC
# Licensed under the Apache License, Version 2.0, see LICENSE for details.
# SPDX-License-Identifier: Apache-2.0
#
# Create a self-contained source tarball for OpenTitan QEMU with the Meson
# subprojects required for offline riscv32-softmmu builds pre-downloaded.
set -euo pipefail

if [ $# -lt 3 ] || [ $# -gt 4 ]; then
    echo "Usage: $0 <output_tarball> <git_src_dir> <top_dir_name> [meson_bin]" >&2
    exit 1
fi

OUT_TARBALL="$1"
QEMU_DIR="$2"
TOP_DIR="$3"
MESON="${4:-meson}"

if ! command -v "$MESON" >/dev/null 2>&1; then
    echo "Error: meson binary not found: $MESON" >&2
    exit 1
fi

# Meson wraps required for offline OpenTitan riscv32-softmmu builds
# (--without-default-features --enable-tcg --enable-fdt=internal).
SUBPROJECTS=(
    libtomcrypt
    bitflags
    paste
    ethnum-rs
    dtc
    keycodemapdb
    berkeley-softfloat-3
    berkeley-testfloat-3
)

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT
STAGE_DIR="${TMP_DIR}/${TOP_DIR}"
mkdir -p "$STAGE_DIR"

# Return the subproject directory declared in a .wrap file, falling back to the
# wrap name when no explicit directory key is present.
subproject_dir() {
    local name="$1"
    local wrap="${STAGE_DIR}/subprojects/${name}.wrap"
    local dir
    dir="$(awk -F= '/^[[:space:]]*directory[[:space:]]*=/ {
        sub(/^[[:space:]]+/, "", $2)
        sub(/[[:space:]]+$/, "", $2)
        print $2
        exit
    }' "$wrap")"
    echo "${dir:-$name}"
}

# Export a clean snapshot of HEAD without .git metadata or build artifacts.
git -C "$QEMU_DIR" archive --format=tar HEAD | tar -xf - -C "$STAGE_DIR"

# Download the required subprojects.
"$MESON" subprojects download --sourcedir "$STAGE_DIR" "${SUBPROJECTS[@]}"

# Match upstream scripts/make-release: keep subprojects/packagecache archives
# for [wrap-file] wraps (excluding their expanded trees so Meson verifies
# source_hash and applies diff_files offline at configure time), while keeping
# expanded [wrap-git] trees without their nested .git directories.
for sp in "${SUBPROJECTS[@]}"; do
    wrap="${STAGE_DIR}/subprojects/${sp}.wrap"
    if [ ! -f "$wrap" ]; then
        echo "Error: missing wrap file: $wrap" >&2
        exit 1
    fi
    if grep -xqF "[wrap-file]" "$wrap"; then
        rm -rf "${STAGE_DIR}/subprojects/$(subproject_dir "$sp")"
    fi
done

rm -f "${STAGE_DIR}/subprojects/.wraplock"
find "${STAGE_DIR}/subprojects" -mindepth 2 -maxdepth 2 -name '.git' -exec rm -rf {} +

XZ_OPT="${XZ_OPT:--T0}" tar --create --auto-compress --file="$OUT_TARBALL" \
    --directory="$TMP_DIR" "$TOP_DIR"
