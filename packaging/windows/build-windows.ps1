param(
    [string]$Version = "1.0.0",
    [string]$OutDir = "dist"
)

$ErrorActionPreference = "Stop"
if (-not (Select-String -Quiet -SimpleMatch "APP_VERSION: str = `"$Version`"" "$PSScriptRoot\..\..\crates\core\update.blood")) {
    throw "crates/core/update.blood has another version than $Version"
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

Write-Host "==> Building native Windows binary (D3D12 + DirectWrite + Win32)..."
blood pkg fetch
if ($LASTEXITCODE -ne 0) { throw "blood pkg fetch failed" }
blood build crates/app --release -o "$OutDir\anyshot.exe"
if ($LASTEXITCODE -ne 0) { throw "blood build failed" }

Write-Host "==> Patching PE subsystem to WINDOWS_GUI + embedding DPI manifest & icon..."
& "$PSScriptRoot\patch-pe.ps1" `
    -ExePath "$OutDir\anyshot.exe" `
    -IconPath "$PSScriptRoot\anyshot.ico" `
    -ManifestPath "$PSScriptRoot\anyshot.manifest"

$makensis = @(
    "C:\Program Files (x86)\NSIS\makensis.exe",
    "C:\Program Files\NSIS\makensis.exe"
) | Where-Object { Test-Path $_ } | Select-Object -First 1

if (-not $makensis) {
    $cmd = Get-Command makensis -ErrorAction SilentlyContinue
    if ($cmd) { $makensis = $cmd.Source }
}
if (-not $makensis) {
    throw "makensis.exe not found. Install NSIS (winget install NSIS.NSIS)."
}

Write-Host "==> Building Windows Setup installer with NSIS ($makensis)..."
& $makensis "/DAPP_VERSION=$Version" "$PSScriptRoot\installer.nsi"
if ($LASTEXITCODE -ne 0) { throw "makensis failed with exit code $LASTEXITCODE" }

Write-Host "==> Build outputs:"
Get-Item "$OutDir\anyshot.exe", "$OutDir\anyshot-Setup-$Version-x64.exe" | Select-Object Name, Length
