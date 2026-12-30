# Packages the built DLLs (run .\build.ps1 first) as dist\release\pbz-hook-v<version>.zip, laid out
# like the game folder so it can be extracted next to PBZ.exe:
#   version.dll
#   PBZHook\plugins\PBZTrainer.dll
#   PBZHook\README.txt, LICENSE.txt, THIRD-PARTY-NOTICES.txt
# Usage: .\release.ps1 -Version 1.0.0
param([Parameter(Mandatory)][ValidatePattern('^\d+\.\d+\.\d+$')][string]$Version)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$image = 'pbzoverlay-build:1'
$dockerBin = 'C:\Program Files\Docker\Docker\resources\bin'
if (-not (Get-Command docker -ErrorAction SilentlyContinue) -and (Test-Path $dockerBin)) { $env:Path += ";$dockerBin" }

$engine = Join-Path $root 'dist\version.dll'
$trainer = Join-Path $root 'dist\plugins\PBZTrainer.dll'
foreach ($f in $engine, $trainer) { if (-not (Test-Path $f)) { throw "Missing ${f}: run .\build.ps1 first" } }

$out = Join-Path $root 'dist\release'
$stage = Join-Path $out "pbz-hook-v$Version"
$zip = Join-Path $out "pbz-hook-v$Version.zip"
if (Test-Path $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
$hookDir = Join-Path $stage 'PBZHook'
New-Item -ItemType Directory -Force (Join-Path $hookDir 'plugins') | Out-Null

Copy-Item $engine $stage
Copy-Item $trainer (Join-Path $hookDir 'plugins')
Copy-Item (Join-Path $root 'LICENSE') (Join-Path $hookDir 'LICENSE.txt')

# Third-party notices, from the license files inside the build image.
$notices = docker run --rm -v "${root}:/src" $image bash -c "tr -d '\r' < /src/docker/notices.sh | bash -s $Version"
if ($LASTEXITCODE -ne 0) { throw "notices.sh failed ($LASTEXITCODE)" }
Set-Content -LiteralPath (Join-Path $hookDir 'THIRD-PARTY-NOTICES.txt') -Value $notices -Encoding utf8

Set-Content -LiteralPath (Join-Path $hookDir 'README.txt') -Encoding utf8 -Value @"
PBZ Hook v$Version + PBZ Trainer
Unofficial in-game overlay and trainer for Phantom Blade Zero (PC, DirectX 12).
https://github.com/kaixenberg/pbz-hook

Install    Extract the zip into the game folder, the one that holds PBZ.exe: version.dll goes
           next to PBZ.exe, PBZTrainer.dll into PBZHook\plugins\.
Use        Start the game and load a save, then press Insert for the menu. Trainer hotkeys
           need NumLock on; Ctrl+Shift+Home turns them all off and on.
Settings   PBZHook\PBZHook.ini (menu, HDR) and PBZHook\plugins\PBZTrainer.ini (trainer).
           Log: PBZHook\PBZHook.log.
Uninstall  Delete version.dll and the PBZHook folder.

For single-player use. Not affiliated with or endorsed by S-GAME. Use at your own risk and keep a
backup of your saves. Don't run another trainer that patches the same game code at the same time.

License: GNU General Public License v3.0 (LICENSE.txt); the source code is at the address above.
Third-party licenses: THIRD-PARTY-NOTICES.txt.
"@

if (Test-Path $zip) { Remove-Item -LiteralPath $zip -Force }
# ZipFile writes "/" separators (Compress-Archive in older PowerShell wrote "\", which some tools reject).
Add-Type -AssemblyName System.IO.Compression.FileSystem
[IO.Compression.ZipFile]::CreateFromDirectory($stage, $zip, [IO.Compression.CompressionLevel]::Optimal, $false)
Write-Host "Release: $zip"
foreach ($f in $engine, $trainer, $zip) {
    Write-Host ("  {0}  {1}" -f (Get-FileHash $f -Algorithm SHA256).Hash, (Split-Path $f -Leaf))
}
