# Builds PBZ Hook (dist\version.dll) and the trainer plugin (dist\plugins\PBZTrainer.dll) inside a
# Docker container (no compiler on the host).
# Usage: .\build.ps1             build
#        .\build.ps1 -Install    build, then install into the game folder:
#                                  dist\version.dll               -> <game>\version.dll
#                                  dist\plugins\PBZTrainer.dll    -> <game>\PBZHook\plugins\
#        .\build.ps1 -Tests      also build the standalone tests (dist\tests)
# The game folder (the one holding PBZ.exe) comes from -GameDir, else the PBZ_GAME_DIR environment
# variable, else the first line of gamedir.txt next to this script (not in git).
# Uninstall: delete <game>\version.dll and the <game>\PBZHook folder.
param([switch]$Install, [switch]$Tests, [string]$GameDir)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
if ($Install) {
    if (-not $GameDir) { $GameDir = $env:PBZ_GAME_DIR }
    $gameDirFile = Join-Path $root 'gamedir.txt'
    if (-not $GameDir -and (Test-Path $gameDirFile)) { $GameDir = (Get-Content $gameDirFile -TotalCount 1).Trim() }
    if (-not $GameDir -or -not (Test-Path (Join-Path $GameDir 'PBZ.exe'))) {
        throw 'Game folder not found. Pass -GameDir <folder with PBZ.exe>, set PBZ_GAME_DIR, or put the path in gamedir.txt.'
    }
}
$image = 'pbzoverlay-build:1'
$dockerBin = 'C:\Program Files\Docker\Docker\resources\bin'
if (-not (Get-Command docker -ErrorAction SilentlyContinue) -and (Test-Path $dockerBin)) { $env:Path += ";$dockerBin" }

docker build -t $image (Join-Path $root 'docker')
if ($LASTEXITCODE -ne 0) { throw "docker build failed ($LASTEXITCODE)" }

docker run --rm -v "${root}:/src" $image bash -c "tr -d '\r' < /src/docker/build.sh | bash"
if ($LASTEXITCODE -ne 0) { throw "compile failed ($LASTEXITCODE)" }
if ($Tests) {
    docker run --rm -v "${root}:/src" $image bash -c "tr -d '\r' < /src/tests/build_tests.sh | bash"
    if ($LASTEXITCODE -ne 0) { throw "test build failed ($LASTEXITCODE)" }
}
Write-Host "Built: $(Join-Path $root 'dist\version.dll') and $(Join-Path $root 'dist\plugins\PBZTrainer.dll')"

if ($Install) {
    $plugins = Join-Path $GameDir 'PBZHook\plugins'
    New-Item -ItemType Directory -Force $plugins | Out-Null
    # Plugins can be replaced while the game runs: PBZ Hook reloads a changed plugin within ~2 s.
    $trainer = Join-Path $plugins 'PBZTrainer.dll'
    $newTrainer = Join-Path $root 'dist\plugins\PBZTrainer.dll'
    if ((Test-Path $trainer) -and (Get-FileHash $trainer).Hash -eq (Get-FileHash $newTrainer).Hash) {
        Write-Host 'Trainer unchanged'
    } else {
        Copy-Item $newTrainer $plugins -Force
        Write-Host "Installed trainer: $trainer"
    }

    # version.dll is locked while the game runs. A loaded DLL can still be renamed, so the old one
    # is moved aside and the new one takes effect the next time the game starts.
    $engine = Join-Path $GameDir 'version.dll'
    $new = Join-Path $root 'dist\version.dll'
    Get-ChildItem $GameDir -Filter 'version.dll.old-*' | ForEach-Object {
        Remove-Item -LiteralPath $_.FullName -ErrorAction SilentlyContinue  # still in use: removed next time
    }
    if ((Test-Path $engine) -and (Get-FileHash $engine).Hash -eq (Get-FileHash $new).Hash) {
        Write-Host 'Engine unchanged'
    } else {
        try {
            Copy-Item $new $engine -Force
            Write-Host "Installed engine: $engine"
        } catch {
            $old = "$engine.old-$(Get-Date -Format yyyyMMddHHmmss)"
            Move-Item -LiteralPath $engine -Destination $old
            Copy-Item $new $engine
            Write-Host "The game is running: the new engine is used from its next start (old one moved to $old)"
        }
    }
}
