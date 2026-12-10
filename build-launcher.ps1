param([switch]$SkipNative)
$ErrorActionPreference='Stop'
if (-not $SkipNative) { & (Join-Path $PSScriptRoot 'build-release.ps1'); if ($LASTEXITCODE) { exit $LASTEXITCODE } }
if (Test-Path -LiteralPath 'D:\DevCache') {
    if (-not $env:CARGO_HOME) { $env:CARGO_HOME='D:\DevCache\unleashed-cargo' }
    if (-not $env:CARGO_TARGET_DIR) { $env:CARGO_TARGET_DIR='D:\DevCache\unleashed-v3-cargo-target' }
    if (-not $env:npm_config_cache) { $env:npm_config_cache='D:\DevCache\npm-unleashed' }
}
Push-Location (Join-Path $PSScriptRoot 'launcher')
try {
    & npm.cmd ci --no-audit --no-fund
    if ($LASTEXITCODE) { throw 'Launcher dependency installation failed' }
    & npm.cmd run tauri -- build --no-bundle
    if ($LASTEXITCODE) { throw 'Launcher build failed' }
    $cargoTargetDir = if ($env:CARGO_TARGET_DIR) { $env:CARGO_TARGET_DIR } else { Join-Path $PSScriptRoot 'launcher\src-tauri\target' }
    $releaseDir = Join-Path $PSScriptRoot 'build\Release'
    New-Item -ItemType Directory -Force $releaseDir | Out-Null
    Copy-Item -LiteralPath (Join-Path $cargoTargetDir 'release\unleashed-launcher.exe') -Destination (Join-Path $releaseDir 'unleashed-launcher.exe')
} finally { Pop-Location }
