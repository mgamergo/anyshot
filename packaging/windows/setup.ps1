# Everything the Windows build needs on a GitHub runner, which already has LLVM, MSVC and the SDK.
$ErrorActionPreference = "Stop"
$blood = "0.0.25"
$sha = "5a1b0c39c73243f5371d05e60f9f9880255f1d8e3b5069a86c4c77f4bf81b914"

$dir = Join-Path ([IO.Path]::GetTempPath()) "blood-$blood"
New-Item -ItemType Directory -Force -Path $dir | Out-Null
$zip = "$dir.zip"
Invoke-WebRequest -Uri "https://github.com/anomalyco/blood/releases/download/v$blood/blood-$blood-windows-x86_64.zip" -OutFile $zip
if ((Get-FileHash $zip -Algorithm SHA256).Hash -ne $sha) { throw "blood-$blood has the wrong checksum" }
Expand-Archive $zip -DestinationPath $dir -Force
$exe = Get-ChildItem $dir -Recurse -Filter blood.exe | Select-Object -First 1
if (-not $exe) { throw "blood.exe is not in the archive" }

if (-not (Test-Path "C:\Program Files (x86)\NSIS\makensis.exe")) { choco install nsis -y --no-progress }

$paths = @($exe.DirectoryName, "C:\Program Files\LLVM\bin")
if ($env:GITHUB_PATH) { $paths | Out-File -FilePath $env:GITHUB_PATH -Append -Encoding utf8 }
& $exe.FullName --version
