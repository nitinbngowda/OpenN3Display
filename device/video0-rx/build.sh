#!/usr/bin/env bash
# Reproducible Android NDK build script for device/prebuilt/n3_video0_rx
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
OUT="${SCRIPT_DIR}/../prebuilt/n3_video0_rx"
CC="${NDK_CC:-aarch64-linux-android28-clang}"

"$CC" -O2 -Wall -Wextra -fPIE -pie -Wl,--export-dynamic \
    "${SCRIPT_DIR}/n3_video0_rx.c" -o "$OUT" -ldl

ls -lh "$OUT"
sha256sum "$OUT"
