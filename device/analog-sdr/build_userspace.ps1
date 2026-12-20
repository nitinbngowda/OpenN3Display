# SPDX-License-Identifier: GPL-3.0-or-later
param(
    [string]$Ndk = "$env:USERPROFILE\AppData\Local\Android\Sdk\ndk\26.1.10909125"
)
$ErrorActionPreference = 'Stop'
$bin = Join-Path $Ndk 'toolchains\llvm\prebuilt\windows-x86_64\bin'
Push-Location (Join-Path $PSScriptRoot '..\..')
try {
    $d = 'device/analog-sdr'
    $c = "$d/sdr/cvbs"
    $out = 'device/prebuilt/analog'
    New-Item -ItemType Directory -Force build | Out-Null
    $syncBundle = Test-Path -LiteralPath "$out/SHA256SUMS.txt"
    if (-not $syncBundle) {
        # Source-only copies bundled with the portable executable.
        $out = 'build/analog'
        New-Item -ItemType Directory -Force $out | Out-Null
    }
    # Only build the userspace programs. Never stage experimental hooks.
    & "$bin\clang.exe" --target=aarch64-linux-gnu -mcpu=cortex-a53 -mtune=cortex-a55 -mno-outline-atomics -O3 -Wall -Wextra -Werror=incompatible-pointer-types `
        -fno-stack-protector -ffreestanding -fno-builtin -nostdlib -static '-Wl,--build-id=none' `
        '-Wl,-z,noseparate-code' '-Wl,-z,max-page-size=4096' -I "$d/sdr" -o build/daemon.elf `
        "$d/s2_sdr_daemon_n3.c" "$c/cvbs.c" "$c/cvbs_sync.c" "$c/cvbs_line.c" "$c/cvbs_field.c" "$c/cvbs_yuv.c"
    if ($LASTEXITCODE) { throw 'SDR daemon build failed' }
    & "$bin\aarch64-linux-android28-clang.cmd" -O3 -mcpu=cortex-a55 -mno-outline-atomics -Wall -Wextra -Werror=incompatible-pointer-types `
        -I device/pc-display/include -Wno-cpp -o build/n3_analog_disp "$d/n3_analog_disp.c" -ldl
    if ($LASTEXITCODE) { throw 'Renderer build failed' }
    & "$bin\aarch64-linux-android28-clang.cmd" -shared -fPIC -O2 -Wall -Wextra -Werror=incompatible-pointer-types `
        -o build/mod_n3_menu.so "$d/mod_n3_menu.c" -ldl
    if ($LASTEXITCODE) { throw 'Menu preload build failed' }
    & "$bin\aarch64-linux-android28-clang.cmd" -O2 -Wall -Wextra -Werror=incompatible-pointer-types -o build/n3_lk_load "$d/n3_lk_load.c"
    if ($LASTEXITCODE) { throw 'LK loader build failed' }
    & "$bin\llvm-strip.exe" -o "$out/s2_sdr_daemon" build/daemon.elf
    if ($LASTEXITCODE) { throw 'Daemon strip failed' }
    & "$bin\llvm-strip.exe" -o "$out/n3_analog_disp" build/n3_analog_disp
    if ($LASTEXITCODE) { throw 'Renderer strip failed' }
    & "$bin\llvm-strip.exe" -o "$out/mod_n3_menu.so" build/mod_n3_menu.so
    if ($LASTEXITCODE) { throw 'Menu preload strip failed' }
    & "$bin\llvm-strip.exe" -o "$out/n3_lk_load" build/n3_lk_load
    if ($LASTEXITCODE) { throw 'LK loader strip failed' }
    if (-not $syncBundle) {
        Write-Host "Stripped userspace programs ready in $out"
        return
    }
    Get-ChildItem "$d/*.sh" | ForEach-Object {
        if ([IO.File]::ReadAllText($_.FullName).Contains("`r")) { throw "Expected LF in $_" }
        Copy-Item -LiteralPath $_.FullName -Destination $out -Force
    }
    # Bundle stamp (audit P2-3): the binaries the native menu copies to /vendor,
    # sorted by name. Must match analog_stamp_text() in src/openn3display/analog.py.
    $stampBody = (@('die_probe', 'mod_n3_menu.so', 'n3_analog_disp', 'n3_lk_load', 'n3_openipc_rx', 'n3_wifilink_display', 'odji_libsodium.so', 's2_sdr_daemon', 's2_usb3_ctl') | ForEach-Object {
        "$_=" + (Get-FileHash "$out/$_" -Algorithm SHA256).Hash.ToLowerInvariant()
    }) -join "`n"
    $stampBody += "`n"
    $hasher = [Security.Cryptography.SHA256]::Create()
    $stampSet = -join ($hasher.ComputeHash([Text.Encoding]::ASCII.GetBytes($stampBody)) | ForEach-Object { $_.ToString('x2') })
    [IO.File]::WriteAllText((Join-Path (Resolve-Path $out).Path 'analog.stamp'), "format=1`nset=$stampSet`n$stampBody", [Text.Encoding]::ASCII)
    $manifest = (Resolve-Path "$out/SHA256SUMS.txt").Path
    $lines = foreach ($line in Get-Content $manifest) {
        $name = ($line -split '\s+')[1]
        $sha = (Get-FileHash "$out/$name" -Algorithm SHA256).Hash.ToLowerInvariant()
        if ($name -notmatch '\.sh$|^(s2_sdr_daemon|n3_analog_disp|mod_n3_menu\.so|n3_lk_load|n3_openipc_rx|n3_wifilink_display|odji_libsodium\.so|analog\.stamp)$' -and $sha -ne $line.Split(' ')[0]) {
            throw "Unexpected change to $name"
        }
        "$sha  $name"
    }
    [IO.File]::WriteAllText($manifest, ($lines -join "`n") + "`n", [Text.Encoding]::ASCII)
} finally {
    Pop-Location
}
