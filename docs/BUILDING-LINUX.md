<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Building the N3 userspace programs on Linux

The N3 Analog programs in `device/prebuilt/analog/` can be built from a Linux
container with the same Android NDK version the Windows build uses. This covers
the userspace programs only:

- `s2_sdr_daemon`
- `n3_analog_disp`
- `mod_n3_menu.so`
- `n3_lk_load`

The radio hooks (`s2_ap_hook.bin`, `s2_cp_hook_n3.bin`) still come from
`device/analog-sdr/build_hooks.ps1`. The Windows app, PC streaming sender and
portable executable are not built here; they remain on Windows.

## Container

The image in `containers/linux-build/Containerfile` contains a pinned Debian
base and Android NDK 26.1.10909125. The first build downloads the NDK, so it
needs network access and roughly 2 GiB of free disk space. Nothing from the
repository is copied into the image; the checkout is mounted when the container
runs.

With Podman (rootless):

```sh
podman build --tag openn3-linux-build \
  -f containers/linux-build/Containerfile containers/linux-build
```

With Docker:

```sh
docker build --tag openn3-linux-build \
  -f containers/linux-build/Containerfile containers/linux-build
```

### Compile without changing the checkout

The default `--out` is `build/analog`, so compiling does not overwrite the
committed binaries in `device/prebuilt/analog/`.

Podman:

```sh
mkdir -p build/linux-out
podman run --rm --userns=keep-id --security-opt label=disable \
  -v "$PWD:/src:ro" -v "$PWD/build/linux-out:/out" -w /src \
  openn3-linux-build --out /out
```

Docker:

```sh
mkdir -p build/linux-out
docker run --rm --user "$(id -u):$(id -g)" \
  -v "$PWD:/src:ro" -v "$PWD/build/linux-out:/out" -w /src \
  openn3-linux-build --out /out
```

The four stripped binaries are written to `build/linux-out/`. With the pinned
NDK they are byte-for-byte the same as the committed binaries; CI checks that.

### Update a prebuilt bundle deliberately

Point `--out` at a directory that already contains `SHA256SUMS.txt`. The script
then also copies the device shell scripts, rewrites `analog.stamp`, and
refreshes the manifest entries it owns. Other manifest entries are checked and
left alone.

Podman:

```sh
podman run --rm --userns=keep-id --security-opt label=disable \
  -v "$PWD:/src" -w /src \
  openn3-linux-build --out device/prebuilt/analog
```

Docker:

```sh
docker run --rm --user "$(id -u):$(id -g)" \
  -v "$PWD:/src" -w /src \
  openn3-linux-build --out device/prebuilt/analog
```

Verify afterwards:

```sh
(cd device/prebuilt/analog && sha256sum -c SHA256SUMS.txt)
pytest -q tests/test_wave4_lifecycle.py
```

## Without a container

On a Linux x86-64 host with Android NDK 26.1.10909125 unpacked:

```sh
bash tools/build_analog_linux.sh \
  --ndk "$HOME/Android/Sdk/ndk/26.1.10909125" \
  --out build/linux-out
```

`--ndk` also falls back to `ANDROID_NDK_HOME`, `ANDROID_NDK_ROOT`, or
`$ANDROID_HOME/ndk/26.1.10909125`.

## Keeping the build scripts in step

`tools/build_analog_linux.sh` is the POSIX counterpart of
`build_userspace.ps1`. Compiler flags, the sorted list of binaries in
`analog.stamp`, and the manifest ownership rules must match in both scripts.
`tests/test_linux_build.py` checks the stamp list and NDK version; CI in
`.github/workflows/linux-build.yml` builds with the container and checks the
outputs.

This build does not test on the goggles. USB audio, SELinux permissions,
display output, recording and sleep behaviour still need an N3 bench session.
