param(
    [switch]$OneDir,
    [switch]$Portable,
    [switch]$Console,
    [string]$OpenDjiRoot = "C:\Development\OpenDJI"
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
Push-Location $Root
try {
    if ($Portable) { $OneDir = $true }
    $ModeFlag = if ($OneDir) { "--onedir" } else { "--onefile" }
    $WinFlag  = if ($Console) { "--console" } else { "--windowed" }

    $ExtraData = @()
    $DxgiPre = Join-Path $Root "host\dxgi-nvenc-sender\n3_dxgi_nvenc.exe"
    if (Test-Path $DxgiPre) {
        $ExtraData += @("--add-data", "host\dxgi-nvenc-sender\n3_dxgi_nvenc.exe;bin")
    }

    $DistRoot = Join-Path $Root "dist"
    $StageDist = $DistRoot
    $UsedStage = $false
    if ($OneDir) {
        $TargetDir = Join-Path $DistRoot "OpenN3Display"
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
        --add-data "device\prebuilt\mod_pc_display_exp.so;device\prebuilt" `
        --add-data "device\prebuilt\n3_video0_rx;device\prebuilt" `
        --add-data "device\prebuilt\SHA256SUMS.txt;device\prebuilt" `
        --add-data "device\scripts\run_pcd_exp.sh;device\scripts" `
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

        Write-Host "Bundling FFmpeg from $ffPath..."
        Copy-Item $ffPath (Join-Path $BinDir "ffmpeg.exe") -Force

        $DxgiSrc = Join-Path $Root "host\dxgi-nvenc-sender\n3_dxgi_nvenc.exe"
        if (Test-Path $DxgiSrc) {
            Write-Host "Bundling native zero-copy DXGI->NVENC sender from $DxgiSrc..."
            Copy-Item $DxgiSrc (Join-Path $BinDir "n3_dxgi_nvenc.exe") -Force
        }

        $ZadigSrc = Join-Path $Root "host\tools\zadig-2.9.exe"
        if (Test-Path $ZadigSrc) {
            Write-Host "Bundling Zadig 2.9 (MI_04 WinUSB helper) from $ZadigSrc..."
            Copy-Item $ZadigSrc (Join-Path $BinDir "zadig-2.9.exe") -Force
        }

        $AdbDir = Split-Path -Parent $adbPath
        Write-Host "Bundling ADB + DLLs from $AdbDir..."
        foreach ($f in @("adb.exe", "AdbWinApi.dll", "AdbWinUsbApi.dll", "libwinpthread-1.dll")) {
            $srcFile = Join-Path $AdbDir $f
            if (Test-Path $srcFile) {
                Copy-Item $srcFile (Join-Path $BinDir $f) -Force
            }
        }

        # Bundle MIT OpenDJI vendor_push.py + duml package so zero external repo is needed
        $OdjiRootSrc = Join-Path $OpenDjiRoot "tools\root\vendor_push.py"
        $OdjiDumlSrc = Join-Path $OpenDjiRoot "tools\duml\duml"
        if (-not (Test-Path $OdjiRootSrc)) { throw "OpenDJI vendor_push.py not found at: $OdjiRootSrc" }
        if (-not (Test-Path $OdjiDumlSrc)) { throw "OpenDJI duml package not found at: $OdjiDumlSrc" }

        $OdjiRootDst = Join-Path $DistDir "opendji\tools\root"
        $OdjiDumlDst = Join-Path $DistDir "opendji\tools\duml\duml"
        New-Item -ItemType Directory -Force -Path $OdjiRootDst, $OdjiDumlDst | Out-Null
        Copy-Item $OdjiRootSrc (Join-Path $OdjiRootDst "vendor_push.py") -Force
        Copy-Item (Join-Path $OdjiDumlSrc "*.py") $OdjiDumlDst -Force

        # Copy README & LICENSE into portable folder
        Copy-Item (Join-Path $Root "README.md") (Join-Path $DistDir "README.md") -Force
        Copy-Item (Join-Path $Root "LICENSE") (Join-Path $DistDir "LICENSE") -Force

        $ZipPath = Join-Path $Root "dist\OpenN3Display-Portable-Windows-x64.zip"
        if (Test-Path $ZipPath) { Remove-Item $ZipPath -Force }
        Start-Sleep -Seconds 2
        Write-Host "Creating portable archive: $ZipPath..."
        Compress-Archive -Path $DistDir -DestinationPath $ZipPath -CompressionLevel Optimal
        $ZipItem = Get-Item $ZipPath
        Write-Host ("Portable package ready: {0} ({1:N0} bytes)" -f $ZipItem.FullName, $ZipItem.Length)
    }

    $Item = Get-Item $OutPath
    Write-Host ("Build succeeded: {0} ({1:N0} bytes)" -f $Item.FullName, $Item.Length)
}
finally {
    Pop-Location
}
