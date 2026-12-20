# SPDX-License-Identifier: GPL-3.0-or-later
param(
    [switch]$OneDir,
    [switch]$Portable,
    [switch]$Console,
    [switch]$RebuildSender,
    [string]$OpenDjiRoot = "",
    # For a release: stop if OpenDJI, FFmpeg, ADB or Zadig would be missing from the portable package.
    [switch]$StrictRelease,
    # Expected SHA-256 of the ffmpeg.exe / adb.exe to bundle. Empty: the hash is only logged
    # (CI takes them from PATH, so their builds change). Set: any other file stops the build.
    [string]$FfmpegSha256 = $env:OPENN3_FFMPEG_SHA256,
    [string]$AdbSha256 = $env:OPENN3_ADB_SHA256
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$Utf8NoBom = New-Object System.Text.UTF8Encoding($false)

# FILES.sha256 lists every file of a package with its SHA-256 (LF, paths with "/"). The in-app
# updater (src/openn3display/update.py) checks each unpacked file against it.
function Write-FileList([string]$Dir) {
    $list = Join-Path $Dir "FILES.sha256"
    if (Test-Path -LiteralPath $list) { Remove-Item -LiteralPath $list -Force }
    $base = (Resolve-Path -LiteralPath $Dir).ProviderPath.TrimEnd('\') + '\'
    $lines = @(Get-ChildItem -LiteralPath $Dir -Recurse -File -Force | Sort-Object FullName | ForEach-Object {
        $rel = $_.FullName.Substring($base.Length).Replace('\', '/')
        "{0}  {1}" -f (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash.ToLowerInvariant(), $rel
    })
    [System.IO.File]::WriteAllText($list, (($lines -join "`n") + "`n"), $Utf8NoBom)
    Write-Host ("Wrote {0} ({1} files)" -f $list, $lines.Count)
}

# ffmpeg.exe and adb.exe are found in bin\, on PATH or under WinGet, so the copy that ends up in
# the package depends on the build machine. Log each one's SHA-256 and, when a pin is given,
# stop on any other file. Returns the hash so the copy in the package can be checked too.
function Test-ToolHash([string]$Name, [string]$Path, [string]$Expected) {
    $got = (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
    $want = "$Expected".Trim().ToLowerInvariant()
    if ($want) {
        if ($want -notmatch '^[0-9a-f]{64}$') { throw "The pinned SHA-256 for $Name is not 64 hex digits: $want" }
        if ($got -ne $want) { throw "$Name SHA-256 mismatch at $Path (expected $want, got $got)" }
        Write-Host "$Name SHA-256 matches the pin: $got"
    } else {
        Write-Host "$Name SHA-256 (not pinned): $got from $Path"
        if ($StrictRelease) { Write-Warning "-StrictRelease: $Name is not pinned; pass its SHA-256 to pin it." }
    }
    return $got
}

function Copy-CheckedTool([string]$Name, [string]$Src, [string]$Dst, [string]$Sha) {
    Copy-Item -LiteralPath $Src -Destination $Dst -Force
    $copied = (Get-FileHash -LiteralPath $Dst -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($copied -ne $Sha) { throw "$Name changed while it was copied into the package (expected $Sha, got $copied)" }
}

$BuildStart = Get-Date
Push-Location $Root
try {
    if ($Portable) { $OneDir = $true }
    $ModeFlag = if ($OneDir) { "--onedir" } else { "--onefile" }
    $WinFlag  = if ($Console) { "--console" } else { "--windowed" }

    $ExtraData = @()

    # Both installers need OpenDJI's two-domain helper to write the goggles
    # menu and /cache persistence through dji_services. Prefer the copy in this
    # checkout, then the environment override and the traditional sibling clone.
    if (-not $OpenDjiRoot) {
        $OpenDjiCandidates = @()
        if ($env:OPENDJI_ROOT) { $OpenDjiCandidates += $env:OPENDJI_ROOT }
        $OpenDjiCandidates += @(
            (Join-Path $Root "opendji"),
            (Join-Path $Root "OpenDJI"),
            (Join-Path (Split-Path -Parent $Root) "OpenDJI")
        )
        foreach ($candidate in $OpenDjiCandidates) {
            if (Test-Path (Join-Path $candidate "tools\root\vendor_push.py")) {
                $OpenDjiRoot = $candidate
                break
            }
        }
    }
    $OdjiRootSrc = if ($OpenDjiRoot) { Join-Path $OpenDjiRoot "tools\root\vendor_push.py" } else { "" }
    $OdjiDumlSrc = if ($OpenDjiRoot) { Join-Path $OpenDjiRoot "tools\duml\duml" } else { "" }
    $HasOpenDji = [bool]($OdjiRootSrc -and (Test-Path $OdjiRootSrc) -and (Test-Path $OdjiDumlSrc))
    if ($HasOpenDji) {
        Write-Host "Bundling OpenDJI dji_services helper from $OpenDjiRoot..."
        $ExtraData += @("--add-data", "$OdjiRootSrc;opendji\tools\root")
        $ExtraData += @("--add-data", "$OdjiDumlSrc;opendji\tools\duml\duml")
    } elseif ($StrictRelease) {
        throw "-StrictRelease: OpenDJI (tools\root\vendor_push.py and tools\duml\duml) was not found. Pass -OpenDjiRoot, set OPENDJI_ROOT, or place OpenDJI beside/in the project."
    } else {
        Write-Warning "OpenDJI helper was not found. This package can stream, but cannot install the goggles menu or Persistent Root."
    }
    $DxgiCpp = Join-Path $Root "host\dxgi-nvenc-sender\n3_dxgi_nvenc.cpp"
    $DxgiPre = Join-Path $Root "host\dxgi-nvenc-sender\n3_dxgi_nvenc.exe"
    $DxgiSums = Join-Path $Root "host\dxgi-nvenc-sender\SHA256SUMS.txt"
    if ($RebuildSender) {
        Write-Host "Rebuilding native DXGI->NVENC sender..."
        & (Join-Path $Root "host\dxgi-nvenc-sender\build.ps1")
        if ($LASTEXITCODE -ne 0) { throw "Failed rebuilding n3_dxgi_nvenc.exe" }
    }
    if (Test-Path $DxgiPre) {
        if ((Test-Path $DxgiCpp) -and ((Get-Item $DxgiCpp).LastWriteTimeUtc -gt (Get-Item $DxgiPre).LastWriteTimeUtc)) {
            Write-Warning "n3_dxgi_nvenc.cpp is newer than n3_dxgi_nvenc.exe; run with -RebuildSender to refresh."
        }
        if (Test-Path $DxgiSums) {
            $expSenderSha = ((Get-Content $DxgiSums -TotalCount 1).Trim() -split '\s+')[0].ToLowerInvariant()
            $gotSenderSha = (Get-FileHash -Path $DxgiPre -Algorithm SHA256).Hash.ToLowerInvariant()
            if ($expSenderSha -and ($gotSenderSha -ne $expSenderSha)) {
                throw "n3_dxgi_nvenc.exe SHA-256 mismatch (expected $expSenderSha, got $gotSenderSha). Rebuild with host\dxgi-nvenc-sender\build.ps1."
            }
        }
        $ExtraData += @("--add-data", "host\dxgi-nvenc-sender\n3_dxgi_nvenc.exe;bin")
    }

    $DistRoot = Join-Path $Root "dist"
    $StageDist = $DistRoot
    $UsedStage = $false
    $KeptLicenses = Join-Path $Root "build\licenses_kept"
    if ($OneDir) {
        $TargetDir = Join-Path $DistRoot "OpenN3Display"
        # The last package is deleted below, but its licence files may be needed again
        # (tools\copy_tool_licenses.ps1).
        $OldLicenses = Join-Path $TargetDir "licenses"
        if (Test-Path $OldLicenses) {
            if (Test-Path $KeptLicenses) { Remove-Item $KeptLicenses -Recurse -Force }
            New-Item -ItemType Directory -Force -Path (Split-Path -Parent $KeptLicenses) | Out-Null
            Copy-Item $OldLicenses $KeptLicenses -Recurse -Force
        }
        if (Test-Path $TargetDir) {
            Remove-Item $TargetDir -Recurse -Force -ErrorAction SilentlyContinue
            if (Test-Path $TargetDir) {
                # Folder handle held (e.g. open in File Explorer); build to temp stage and sync contents in.
                $StageDist = Join-Path $Root "build\dist_stage"
                if (Test-Path $StageDist) { Remove-Item $StageDist -Recurse -Force }
                $UsedStage = $true
            }
        }
    }

    Write-Host "Building OpenN3Display.exe ($ModeFlag, $WinFlag)..."
    & python -m PyInstaller `
        --noconfirm `
        --clean `
        --distpath $StageDist `
        $ModeFlag `
        $WinFlag `
        --name "OpenN3Display" `
        --paths "src" `
        --add-data "device\compatibility.json;device" `
        --add-data "device\prebuilt\mod_pc_display_exp.so;device\prebuilt" `
        --add-data "device\prebuilt\n3_video0_rx;device\prebuilt" `
        --add-data "device\prebuilt\SHA256SUMS.txt;device\prebuilt" `
        --add-data "device\prebuilt\analog;device\prebuilt\analog" `
        --add-data "device\scripts\run_pcd_exp.sh;device\scripts" `
        --add-data "src\openn3display\ui\assets;openn3display\ui\assets" `
        --add-data "src\openn3display\update_swap.ps1;openn3display" `
        @ExtraData `
        --collect-all "libusb_package" `
        --collect-all "usb" `
        --hidden-import "usb.core" `
        --hidden-import "usb.util" `
        --hidden-import "usb.backend.libusb1" `
        "src\openn3display\__main__.py"

    if ($LASTEXITCODE -ne 0) {
        throw "PyInstaller failed with exit code $LASTEXITCODE"
    }

    if ($UsedStage) {
        $TargetDir = Join-Path $DistRoot "OpenN3Display"
        $StageApp  = Join-Path $StageDist "OpenN3Display"
        Get-ChildItem $TargetDir -Force -ErrorAction SilentlyContinue | Remove-Item -Recurse -Force
        Copy-Item (Join-Path $StageApp "*") $TargetDir -Recurse -Force
        Remove-Item $StageDist -Recurse -Force -ErrorAction SilentlyContinue
    }

    $OutPath = if ($OneDir) { Join-Path $Root "dist\OpenN3Display\OpenN3Display.exe" } else { Join-Path $Root "dist\OpenN3Display.exe" }
    if (-not (Test-Path $OutPath)) {
        throw "Expected executable not found: $OutPath"
    }

    if ($Portable) {
        $DistDir = Join-Path $Root "dist\OpenN3Display"
        $BinDir  = Join-Path $DistDir "bin"
        New-Item -ItemType Directory -Force -Path $BinDir | Out-Null

        # Locate and bundle ffmpeg.exe + adb.exe (+ ADB DLLs)
        $ffPath = & python -c "import sys; sys.path.insert(0, 'src'); from openn3display.paths import find_ffmpeg; print(find_ffmpeg())"
        $adbPath = & python -c "import sys; sys.path.insert(0, 'src'); from openn3display.paths import find_adb; print(find_adb())"

        if (-not (Test-Path $ffPath)) { throw "ffmpeg.exe not found at: $ffPath" }
        if (-not (Test-Path $adbPath)) { throw "adb.exe not found at: $adbPath" }

        $ffSha = Test-ToolHash "ffmpeg.exe" $ffPath $FfmpegSha256
        $adbSha = Test-ToolHash "adb.exe" $adbPath $AdbSha256

        Write-Host "Bundling FFmpeg from $ffPath..."
        Copy-CheckedTool "ffmpeg.exe" $ffPath (Join-Path $BinDir "ffmpeg.exe") $ffSha

        $DxgiSrc = Join-Path $Root "host\dxgi-nvenc-sender\n3_dxgi_nvenc.exe"
        if (Test-Path $DxgiSrc) {
            Write-Host "Bundling native zero-copy DXGI->NVENC sender from $DxgiSrc..."
            Copy-Item $DxgiSrc (Join-Path $BinDir "n3_dxgi_nvenc.exe") -Force
        }

        $ZadigSrc = Join-Path $Root "host\tools\zadig-2.9.exe"
        if (Test-Path $ZadigSrc) {
            $ExpectedZadigSha = "4ECAA95DF3DA3621486A043AEF8B3050B8BAFE7C901402871E816229EF82039B"
            $GotZadigSha = (Get-FileHash -Path $ZadigSrc -Algorithm SHA256).Hash.ToUpperInvariant()
            if ($GotZadigSha -ne $ExpectedZadigSha) {
                throw "Zadig SHA-256 mismatch at $ZadigSrc (expected $ExpectedZadigSha, got $GotZadigSha)"
            }
            Write-Host "Bundling SHA-256-verified Zadig 2.9 (MI_04 WinUSB helper) from $ZadigSrc..."
            Copy-Item $ZadigSrc (Join-Path $BinDir "zadig-2.9.exe") -Force
        } elseif ($StrictRelease) {
            throw "-StrictRelease: Zadig 2.9 is missing at $ZadigSrc."
        }

        $Staged = @($KeptLicenses) + @(Get-Item (Join-Path $Root "build\dist_backup_*\licenses"),
            (Join-Path $Root "build\dist_backup_*\OpenN3Display\licenses") -ErrorAction SilentlyContinue | ForEach-Object { $_.FullName })
        & (Join-Path $Root "tools\copy_tool_licenses.ps1") -Ffmpeg $ffPath -Adb $adbPath `
            -Out (Join-Path $DistDir "licenses") -Staged $Staged

        $AdbDir = Split-Path -Parent $adbPath
        Write-Host "Bundling ADB + DLLs from $AdbDir..."
        Copy-CheckedTool "adb.exe" $adbPath (Join-Path $BinDir "adb.exe") $adbSha
        foreach ($f in @("AdbWinApi.dll", "AdbWinUsbApi.dll", "libwinpthread-1.dll")) {
            $srcFile = Join-Path $AdbDir $f
            if (Test-Path $srcFile) {
                Copy-Item $srcFile (Join-Path $BinDir $f) -Force
                Write-Host ("{0} SHA-256: {1}" -f $f, (Get-FileHash -LiteralPath $srcFile -Algorithm SHA256).Hash.ToLowerInvariant())
            }
        }

        # Also keep the MIT OpenDJI helper beside the portable executable, where
        # paths.py finds it without environment variables or a sibling checkout.
        if ($HasOpenDji) {
            $OdjiRootDst = Join-Path $DistDir "opendji\tools\root"
            $OdjiDumlDst = Join-Path $DistDir "opendji\tools\duml\duml"
            New-Item -ItemType Directory -Force -Path $OdjiRootDst, $OdjiDumlDst | Out-Null
            Copy-Item $OdjiRootSrc (Join-Path $OdjiRootDst "vendor_push.py") -Force
            Copy-Item (Join-Path $OdjiDumlSrc "*.py") $OdjiDumlDst -Force
        }

        # Copy README, LICENSE, and THIRD_PARTY_NOTICES into portable folder
        Copy-Item (Join-Path $Root "README.md") (Join-Path $DistDir "README.md") -Force
        New-Item -ItemType Directory -Force -Path (Join-Path $DistDir "docs") | Out-Null
        Copy-Item (Join-Path $Root "docs\images") (Join-Path $DistDir "docs\images") -Recurse -Force
        Copy-Item (Join-Path $Root "LICENSE") (Join-Path $DistDir "LICENSE") -Force
        Copy-Item (Join-Path $Root "LICENSE-MIT") (Join-Path $DistDir "LICENSE-MIT") -Force
        $NoticesSrc = Join-Path $Root "THIRD_PARTY_NOTICES.md"
        if (Test-Path $NoticesSrc) {
            Copy-Item $NoticesSrc (Join-Path $DistDir "THIRD_PARTY_NOTICES.md") -Force
        }
        # GPL-3.0: the package carries the source it was built from. That is every file git
        # tracks, as it is now in the working folder; local outputs and bench builds stay out.
        $SourceDir = Join-Path $DistDir "source"
        $Tracked = @(& git -c core.quotepath=off ls-files)
        if ($LASTEXITCODE -ne 0 -or $Tracked.Count -eq 0) {
            throw "The portable package must contain the source code (GPL-3.0). Build it from a git checkout."
        }
        foreach ($rel in $Tracked) {
            if (-not (Test-Path -LiteralPath $rel -PathType Leaf)) { throw "Source file missing: $rel" }
            $target = Join-Path $SourceDir $rel
            New-Item -ItemType Directory -Force -Path (Split-Path -Parent $target) | Out-Null
            Copy-Item -LiteralPath $rel -Destination $target -Force
        }

        Write-FileList $DistDir

        $ZipPath = Join-Path $Root "dist\OpenN3Display-Portable-Windows-x64.zip"
        if (Test-Path $ZipPath) { Remove-Item $ZipPath -Force }
        Start-Sleep -Seconds 2
        Write-Host "Creating portable archive: $ZipPath..."
        Compress-Archive -Path $DistDir -DestinationPath $ZipPath -CompressionLevel Optimal
        $ZipItem = Get-Item $ZipPath
        Write-Host ("Portable package ready: {0} ({1:N0} bytes)" -f $ZipItem.FullName, $ZipItem.Length)
    }

    $Version = (& python -c "import sys; sys.path.insert(0, 'src'); import openn3display; print(openn3display.__version__)").Trim()
    if ($LASTEXITCODE -ne 0 -or -not $Version) { throw "Could not read the app version from src\openn3display\__init__.py" }

    if (-not $OneDir) {
        # The single .exe as a ZIP for the in-app updater: OpenN3Display\OpenN3Display.exe and FILES.sha256.
        $SingleStage = Join-Path $Root "build\single_zip"
        if (Test-Path $SingleStage) { Remove-Item $SingleStage -Recurse -Force }
        $SingleDir = Join-Path $SingleStage "OpenN3Display"
        New-Item -ItemType Directory -Force -Path $SingleDir | Out-Null
        Copy-Item $OutPath (Join-Path $SingleDir "OpenN3Display.exe") -Force
        foreach ($name in @("LICENSE", "LICENSE-MIT", "THIRD_PARTY_NOTICES.md")) {
            $src = Join-Path $Root $name
            if (Test-Path $src) { Copy-Item $src (Join-Path $SingleDir $name) -Force }
        }
        $SourceNote = "OpenN3Display.exe and the goggles programs inside it are under GPL-3.0-or-later.`n" +
            "Corresponding source: https://github.com/nitinbngowda/OpenN3Display/tree/v$Version`n"
        [System.IO.File]::WriteAllText((Join-Path $SingleDir "SOURCE.txt"), $SourceNote, $Utf8NoBom)
        Write-FileList $SingleDir
        $SingleZip = Join-Path $Root "dist\OpenN3Display-SingleExe-Windows-x64.zip"
        if (Test-Path $SingleZip) { Remove-Item $SingleZip -Force }
        Compress-Archive -Path $SingleDir -DestinationPath $SingleZip -CompressionLevel Optimal
        Write-Host ("Single-exe package ready: {0} ({1:N0} bytes)" -f $SingleZip, (Get-Item $SingleZip).Length)
    }

    # SHA256SUMS.txt for the release: its first line names the version, so an old signed list can't
    # be passed off as a newer release. Sign it with tools\sign_release.ps1 -Sign.
    $SumsLines = @("# OpenN3Display $Version")
    foreach ($name in @("OpenN3Display-Portable-Windows-x64.zip", "OpenN3Display-SingleExe-Windows-x64.zip")) {
        $zip = Join-Path $DistRoot $name
        if (Test-Path -LiteralPath $zip) {
            if ((Get-Item -LiteralPath $zip).LastWriteTime -lt $BuildStart) {
                Write-Warning "$name is from an earlier build; it is listed in SHA256SUMS.txt as it is."
            }
            $SumsLines += ("{0}  {1}" -f (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash.ToLowerInvariant(), $name)
        }
    }
    $SumsPath = Join-Path $DistRoot "SHA256SUMS.txt"
    [System.IO.File]::WriteAllText($SumsPath, (($SumsLines -join "`n") + "`n"), $Utf8NoBom)
    $OldSig = Join-Path $DistRoot "SHA256SUMS.txt.sig"
    if (Test-Path -LiteralPath $OldSig) { Remove-Item -LiteralPath $OldSig -Force }  # it signed the last list
    Write-Host "Wrote $SumsPath for $Version ($($SumsLines.Count - 1) ZIP files). Sign it with tools\sign_release.ps1 -Sign."

    $Item = Get-Item $OutPath
    Write-Host ("Build succeeded: {0} ({1:N0} bytes)" -f $Item.FullName, $Item.Length)
}
finally {
    Pop-Location
}
