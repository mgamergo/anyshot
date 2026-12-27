# Installs the built installer silently, checks what it registers, and uninstalls it again.
$ErrorActionPreference = "Stop"
$setup = Get-ChildItem dist\anyshot-Setup-*-x64.exe | Select-Object -First 1
$dir = "$env:LOCALAPPDATA\Programs\anyshot"
$exe = "$dir\anyshot.exe"
$classes = "HKCU:\Software\Classes"
$types = "png", "jpg", "jpeg", "webp", "gif", "bmp", "anyshot"

Start-Process $setup.FullName -ArgumentList "/S" -Wait
if (-not (Test-Path $exe)) { throw "not installed at $exe" }
foreach ($ext in $types) {
    if ($null -eq (Get-ItemProperty "$classes\.$ext\OpenWithProgids")."anyshot.Image") { throw ".$ext is missing from OpenWithProgids" }
    if ((Get-ItemProperty "$classes\.$ext")."(default)" -eq "anyshot.Image") { throw ".$ext was made anyshot's by default" }
}
$command = (Get-ItemProperty "$classes\anyshot.Image\shell\open\command")."(default)"
if ($command -ne "`"$exe`" `"%1`"") { throw "unexpected command: $command" }
if (Get-Process anyshot -ErrorAction SilentlyContinue) { throw "a silent install must not start the app" }

Start-Process "$dir\Uninstall anyshot.exe" -ArgumentList "/S" -Wait
# The uninstaller copies itself to a temporary folder and returns at once.
for ($i = 0; $i -lt 60 -and (Test-Path $exe); $i++) { Start-Sleep 1 }
if (Test-Path $exe) { throw "$exe was left behind" }
if (Test-Path "$classes\anyshot.Image") { throw "the file type was left behind" }
Write-Host "Installer OK: $($setup.Name)"
