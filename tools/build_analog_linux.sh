#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build the N3 Analog userspace programs with the Android NDK.
#
# This is the POSIX counterpart of build_userspace.ps1. It only builds the
# userspace programs; the radio hooks stay untouched. With --out pointing at
# an existing prebuilt directory (one containing SHA256SUMS.txt), it also
# refreshes the scripts, analog.stamp and the manifest exactly as the
# PowerShell script does.
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: build_analog_linux.sh [--ndk DIR] [--out DIR]

  --ndk DIR  Android NDK 26.1.10909125 (default: $ANDROID_NDK_HOME,
             $ANDROID_NDK_ROOT, or $ANDROID_HOME/ndk/26.1.10909125)
  --out DIR  Output directory (default: build/analog). If it already contains
             SHA256SUMS.txt, it is treated as a prebuilt bundle and its
             scripts, analog.stamp and manifest are updated.
EOF
}

die() {
    echo "build_analog_linux.sh: $*" >&2
    exit 1
}

ndk="${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-${ANDROID_HOME:+$ANDROID_HOME/ndk/26.1.10909125}}}"
out="build/analog"

while [ "$#" -gt 0 ]; do
    case "$1" in
        --ndk)
            [ "$#" -ge 2 ] || die "--ndk needs a directory"
            ndk="$2"
            shift 2
            ;;
        --out)
            [ "$#" -ge 2 ] || die "--out needs a directory"
            out="$2"
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            usage >&2
            exit 2
            ;;
    esac
done

[ -n "$ndk" ] || die "NDK not set; use --ndk or ANDROID_NDK_HOME"
[ "$(uname -s)" = "Linux" ] || die "this script currently supports Linux hosts only"
host_tag="linux-x86_64"
bin="$ndk/toolchains/llvm/prebuilt/$host_tag/bin"
[ -x "$bin/clang" ] || die "NDK compiler not found at $bin/clang"
[ -x "$bin/aarch64-linux-android28-clang" ] || die "NDK API 28 compiler not found in $bin"

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "$script_dir/.." && pwd)"
cd "$repo"

d="device/analog-sdr"
c="$d/sdr/cvbs"

tmp="$(mktemp -d "${TMPDIR:-/tmp}/openn3-build.XXXXXX")"
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$out"
out="$(cd "$out" && pwd)"
manifest="$out/SHA256SUMS.txt"
sync_bundle=0
if [ -f "$manifest" ]; then
    sync_bundle=1
fi

# Only build the userspace programs. Never stage experimental hooks.
"$bin/clang" --target=aarch64-linux-gnu -mcpu=cortex-a53 -mtune=cortex-a55 -mno-outline-atomics \
    -O3 -Wall -Wextra -Werror=incompatible-pointer-types \
    -fno-stack-protector -ffreestanding -fno-builtin -nostdlib -static \
    '-Wl,--build-id=none' '-Wl,-z,noseparate-code' '-Wl,-z,max-page-size=4096' \
    -I "$d/sdr" -o "$tmp/daemon.elf" \
    "$d/s2_sdr_daemon_n3.c" "$c/cvbs.c" "$c/cvbs_sync.c" "$c/cvbs_line.c" "$c/cvbs_field.c" "$c/cvbs_yuv.c"
"$bin/aarch64-linux-android28-clang" -O3 -mcpu=cortex-a55 -mno-outline-atomics \
    -Wall -Wextra -Werror=incompatible-pointer-types \
    -I device/pc-display/include -Wno-cpp -o "$tmp/n3_analog_disp" "$d/n3_analog_disp.c" -ldl
"$bin/aarch64-linux-android28-clang" -shared -fPIC -O2 \
    -Wall -Wextra -Werror=incompatible-pointer-types \
    -o "$tmp/mod_n3_menu.so" "$d/mod_n3_menu.c" -ldl
"$bin/aarch64-linux-android28-clang" -O2 \
    -Wall -Wextra -Werror=incompatible-pointer-types \
    -o "$tmp/n3_lk_load" "$d/n3_lk_load.c"

"$bin/llvm-strip" -o "$tmp/s2_sdr_daemon" "$tmp/daemon.elf"
"$bin/llvm-strip" -o "$tmp/n3_analog_disp.out" "$tmp/n3_analog_disp"
"$bin/llvm-strip" -o "$tmp/mod_n3_menu.so.out" "$tmp/mod_n3_menu.so"
"$bin/llvm-strip" -o "$tmp/n3_lk_load.out" "$tmp/n3_lk_load"

install -m 0644 "$tmp/s2_sdr_daemon" "$out/s2_sdr_daemon"
install -m 0644 "$tmp/n3_analog_disp.out" "$out/n3_analog_disp"
install -m 0644 "$tmp/mod_n3_menu.so.out" "$out/mod_n3_menu.so"
install -m 0644 "$tmp/n3_lk_load.out" "$out/n3_lk_load"

if [ "$sync_bundle" -eq 0 ]; then
    echo "Stripped userspace programs ready in $out"
    exit 0
fi

for script in "$d"/*.sh; do
    if LC_ALL=C grep -q $'\r' "$script"; then
        die "expected LF line endings in $script"
    fi
    install -m 0644 "$script" "$out/$(basename "$script")"
done

# Bundle stamp: the binaries the native menu copies to /vendor, sorted by name.
# Must match analog_stamp_text() in src/openn3display/analog.py.
stamp_body=""
for name in die_probe mod_n3_menu.so n3_analog_disp n3_lk_load s2_sdr_daemon s2_usb3_ctl; do
    [ -f "$out/$name" ] || die "missing $out/$name for analog.stamp"
    sha="$(sha256sum "$out/$name" | awk '{print $1}')"
    stamp_body+="${name}=${sha}"$'\n'
done
stamp_set="$(printf '%s' "$stamp_body" | sha256sum | awk '{print $1}')"
printf 'format=1\nset=%s\n%s' "$stamp_set" "$stamp_body" > "$out/analog.stamp"

# Refresh the entries this script owns, copy every script's hash, and refuse an
# unexpected change to any file that was not rebuilt.
new_manifest="$tmp/SHA256SUMS.txt"
while IFS= read -r line || [ -n "$line" ]; do
    [ -n "$line" ] || continue
    name="$(printf '%s\n' "$line" | awk '{print $2}')"
    old_sha="$(printf '%s\n' "$line" | awk '{print $1}')"
    [ -f "$out/$name" ] || die "manifest names missing file $out/$name"
    sha="$(sha256sum "$out/$name" | awk '{print $1}')"
    owned=0
    case "$name" in
        *.sh|s2_sdr_daemon|n3_analog_disp|mod_n3_menu.so|n3_lk_load|analog.stamp)
            owned=1
            ;;
    esac
    if [ "$owned" -eq 0 ] && [ "$sha" != "$old_sha" ]; then
        die "unexpected change to $name (was $old_sha, now $sha)"
    fi
    printf '%s  %s\n' "$sha" "$name" >> "$new_manifest"
done < "$manifest"
mv "$new_manifest" "$manifest"

echo "Stripped userspace programs and prebuilt manifest updated in $out"
