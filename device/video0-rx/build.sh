#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Reproducible Android NDK build script for device/prebuilt/n3_video0_rx
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PREBUILT_DIR="${SCRIPT_DIR}/../prebuilt"
OUT="${PREBUILT_DIR}/n3_video0_rx"
MANIFEST="${PREBUILT_DIR}/SHA256SUMS.txt"
CC="${NDK_CC:-aarch64-linux-android28-clang}"

"$CC" -O2 -Wall -Wextra -Wno-unused-function -fPIE -pie -Wl,--export-dynamic \
    "${SCRIPT_DIR}/n3_video0_rx.c" -o "$OUT" -ldl

ls -lh "$OUT"
HASH="$(sha256sum "$OUT" | awk '{print $1}')"
echo "${HASH}  n3_video0_rx"

if [ -f "$MANIFEST" ]; then
    TMP_MANIFEST="$(mktemp)"
    grep -v '  n3_video0_rx$' "$MANIFEST" > "$TMP_MANIFEST" || true
    echo "${HASH}  n3_video0_rx" >> "$TMP_MANIFEST"
    mv "$TMP_MANIFEST" "$MANIFEST"
    echo "Updated ${MANIFEST}"
fi
