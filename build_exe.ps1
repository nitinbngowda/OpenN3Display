param(
    [switch]$OneDir,
    [switch]$Console
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
Push-Location $Root
try {
    $ModeFlag = if ($OneDir) { "--onedir" } else { "--onefile" }
    $WinFlag  = if ($Console) { "--console" } else { "--windowed" }

    Write-Host "Building OpenN3Display.exe ($ModeFlag, $WinFlag)..."
    & python -m PyInstaller `
        --noconfirm `
        --clean `
        $ModeFlag `
        $WinFlag `
        --name "OpenN3Display" `
        --paths "src" `
        --add-data "device\prebuilt\mod_pc_display_exp.so;device\prebuilt" `
        --add-data "device\scripts\run_pcd_exp.sh;device\scripts" `
        --collect-all "customtkinter" `
        --collect-all "libusb_package" `
        --collect-all "usb" `
        --hidden-import "usb.core" `
        --hidden-import "usb.util" `
        --hidden-import "usb.backend.libusb1" `
        "src\openn3display\__main__.py"

    if ($LASTEXITCODE -ne 0) {
        throw "PyInstaller failed with exit code $LASTEXITCODE"
    }

    $OutPath = if ($OneDir) { Join-Path $Root "dist\OpenN3Display\OpenN3Display.exe" } else { Join-Path $Root "dist\OpenN3Display.exe" }
    if (-not (Test-Path $OutPath)) {
        throw "Expected executable not found: $OutPath"
    }
    $Item = Get-Item $OutPath
    Write-Host ("Build succeeded: {0} ({1:N0} bytes)" -f $Item.FullName, $Item.Length)
}
finally {
    Pop-Location
}
