#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Build a self-contained Linux executable of OpenN3Display with PyInstaller and
# pack it as dist/OpenN3Display-Portable-Linux-x64.tar.gz.
#
# This is the Linux counterpart of build_exe.ps1. The Windows-only pieces are
# left out on purpose: no Zadig (that is Windows WinUSB setup), no native
# DXGI->NVENC sender (Windows capture), and ffmpeg/adb are NOT bundled. On Linux
# the app uses the system ffmpeg, adb and wf-recorder from PATH (see
# docs/SETUP-LINUX.md), so the user installs those with their package manager.
#
# Usage:
#   ./build_exe.sh [--opendji-root DIR] [--strict-release] [--python PYEXE]
#
#   --opendji-root DIR  Root of a MIT OpenDJI checkout (tools/root/vendor_push.py)
#                       for the optional /vendor menu helper. Also $OPENDJI_ROOT,
#                       else a sibling ../OpenDJI is used if present.
#   --strict-release    Fail (instead of warn) if OpenDJI is missing.
#   --python PYEXE      Python to build with (default: python3).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT"

OPENDJI_ROOT_ARG=""
STRICT=0
PY="python3"
while [ $# -gt 0 ]; do
    case "$1" in
        --opendji-root) OPENDJI_ROOT_ARG="$2"; shift 2 ;;
        --strict-release) STRICT=1; shift ;;
        --python) PY="$2"; shift 2 ;;
        *) echo "Unknown argument: $1" >&2; exit 2 ;;
    esac
done

APP="OpenN3Display"
DIST="$ROOT/dist"
APPDIR="$DIST/$APP"

VERSION="$("$PY" -c 'import sys; sys.path.insert(0, "src"); import openn3display; print(openn3display.__version__)')"
[ -n "$VERSION" ] || { echo "Could not read openn3display.__version__" >&2; exit 1; }
TAG="${RELEASE_TAG:-v$VERSION}"
REPO_URL="${GITHUB_SERVER_URL:-https://github.com}/${GITHUB_REPOSITORY:-ArthusPVP/OpenN3Display}"

# Resolve the optional MIT OpenDJI /vendor-push helper.
OPENDJI_ROOT="$OPENDJI_ROOT_ARG"
[ -n "$OPENDJI_ROOT" ] || OPENDJI_ROOT="${OPENDJI_ROOT:-}"
[ -n "$OPENDJI_ROOT" ] || { [ -f "$ROOT/../OpenDJI/tools/root/vendor_push.py" ] && OPENDJI_ROOT="$ROOT/../OpenDJI"; }
HAS_OPENDJI=0
if [ -n "$OPENDJI_ROOT" ] && [ -f "$OPENDJI_ROOT/tools/root/vendor_push.py" ] && [ -d "$OPENDJI_ROOT/tools/duml/duml" ]; then
    HAS_OPENDJI=1
elif [ "$STRICT" = 1 ]; then
    echo "--strict-release: OpenDJI (tools/root/vendor_push.py + tools/duml/duml) not found; pass --opendji-root." >&2
    exit 1
else
    echo "Note: OpenDJI not found; skipping optional /vendor push helper."
fi

echo "Building $APP $VERSION (onedir) with $("$PY" --version)..."
rm -rf "$APPDIR" "$ROOT/build/$APP"
"$PY" -m PyInstaller \
    --noconfirm --clean \
    --distpath "$DIST" \
    --onedir \
    --name "$APP" \
    --paths src \
    --add-data "device/compatibility.json:device" \
    --add-data "device/prebuilt/mod_pc_display_exp.so:device/prebuilt" \
    --add-data "device/prebuilt/n3_video0_rx:device/prebuilt" \
    --add-data "device/prebuilt/SHA256SUMS.txt:device/prebuilt" \
    --add-data "device/prebuilt/analog:device/prebuilt/analog" \
    --add-data "device/scripts/run_pcd_exp.sh:device/scripts" \
    --add-data "src/openn3display/ui/assets:openn3display/ui/assets" \
    --collect-all libusb_package \
    --collect-all usb \
    --hidden-import usb.core \
    --hidden-import usb.util \
    --hidden-import usb.backend.libusb1 \
    "src/openn3display/__main__.py"

EXE="$APPDIR/$APP"
[ -x "$EXE" ] || { echo "Expected executable not found: $EXE" >&2; exit 1; }

# Optional MIT OpenDJI helper, next to the app (find_opendji_root looks in ./opendji).
if [ "$HAS_OPENDJI" = 1 ]; then
    mkdir -p "$APPDIR/opendji/tools/root" "$APPDIR/opendji/tools/duml/duml"
    cp "$OPENDJI_ROOT/tools/root/vendor_push.py" "$APPDIR/opendji/tools/root/"
    cp "$OPENDJI_ROOT"/tools/duml/duml/*.py "$APPDIR/opendji/tools/duml/duml/"
fi

# Docs and licences.
cp README.md LICENSE LICENSE-MIT "$APPDIR/"
[ -f THIRD_PARTY_NOTICES.md ] && cp THIRD_PARTY_NOTICES.md "$APPDIR/"
mkdir -p "$APPDIR/docs"
[ -d docs/images ] && cp -r docs/images "$APPDIR/docs/"
[ -f docs/SETUP-LINUX.md ] && cp docs/SETUP-LINUX.md "$APPDIR/docs/"

# GPL-3.0: ship the corresponding source. Every git-tracked file, as it stands in
# this checkout; local outputs and bench builds stay out.
mapfile -t TRACKED < <(git -c core.quotepath=off ls-files)
[ "${#TRACKED[@]}" -gt 0 ] || { echo "Build from a git checkout: the package must carry its GPL source." >&2; exit 1; }
for rel in "${TRACKED[@]}"; do
    [ -f "$rel" ] || { echo "Source file missing: $rel" >&2; exit 1; }
    mkdir -p "$APPDIR/source/$(dirname "$rel")"
    cp "$rel" "$APPDIR/source/$rel"
done
printf '%s and the goggles programs inside it are under GPL-3.0-or-later.\nCorresponding source: %s/tree/%s\nA copy is in this package under source/.\n' \
    "$APP" "$REPO_URL" "$TAG" > "$APPDIR/SOURCE.txt"

# FILES.sha256: every file with its SHA-256 (LF, "/" paths) for integrity checks.
( cd "$APPDIR" && find . -type f ! -name FILES.sha256 -printf '%P\0' | sort -z \
    | xargs -0 sha256sum > FILES.sha256 )

TARBALL="$DIST/$APP-Portable-Linux-x64.tar.gz"
rm -f "$TARBALL"
echo "Creating portable archive: $TARBALL..."
tar -C "$DIST" -czf "$TARBALL" "$APP"

# Smoke test: the frozen binary must report its version (no Tk, no hardware).
GOT="$("$EXE" --version 2>&1 || true)"
case "$GOT" in
    *"$VERSION"*) echo "Smoke test OK: $GOT" ;;
    *) echo "Smoke test FAILED: '$EXE --version' said: $GOT" >&2; exit 1 ;;
esac

SUM="$(sha256sum "$TARBALL" | cut -d' ' -f1)"
echo "Portable package ready: $TARBALL ($(stat -c%s "$TARBALL") bytes)"
echo "$SUM  $(basename "$TARBALL")"
