param([switch]$Tests)
$ErrorActionPreference = 'Stop'

function Resolve-CMakePath {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    $vsInstallPath = $null
    if (Test-Path -LiteralPath $vswhere -PathType Leaf) {
        $vsInstallPath = (& $vswhere -latest -products * -requires Microsoft.Component.MSBuild -property installationPath | Select-Object -First 1)
        if ($vsInstallPath) {
            $vsCmake = Join-Path $vsInstallPath 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
            if (Test-Path -LiteralPath $vsCmake -PathType Leaf) {
                return @{ CMake = $vsCmake; VsPath = $vsInstallPath }
            }
        }
    }
    $cmd = Get-Command cmake.exe -ErrorAction SilentlyContinue
    if ($cmd) {
        return @{ CMake = $cmd.Source; VsPath = $vsInstallPath }
    }
    throw "CMake was not found via Visual Studio Installer (vswhere) or PATH. Install Visual Studio with C++ CMake tools or add cmake.exe to PATH."
}

$resolved = Resolve-CMakePath
$cmake = $resolved.CMake
$hasVs2026 = $false
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (Test-Path -LiteralPath $vswhere -PathType Leaf) {
    $vs18 = (& $vswhere -products * -version '[18.0,19.0)' -property installationPath | Select-Object -First 1)
    $hasVs2026 = [bool]$vs18
}

Push-Location $PSScriptRoot
try {
    if ($hasVs2026) {
        $configurePreset = if ($Tests) { 'selftests' } else { 'vs2026' }
        $buildPreset = if ($Tests) { 'selftests' } else { 'release' }
        & $cmake --preset $configurePreset
        if ($LASTEXITCODE -ne 0) {
            exit $LASTEXITCODE
        }
        & $cmake --build --preset $buildPreset
        if ($LASTEXITCODE -ne 0) {
            exit $LASTEXITCODE
        }
    } else {
        $buildDir = if ($Tests) { 'build/selftests' } else { 'build' }
        $cmakeArgs = @(
            '-S', '.',
            '-B', $buildDir,
            '-A', 'x64',
            "-DUNLEASHED_ENABLE_TESTS=$(if ($Tests) { 'ON' } else { 'OFF' })",
            "-DUNLEASHED_TRACE_BENCH=$(if ($Tests) { 'ON' } else { 'OFF' })"
        )
        & $cmake @cmakeArgs
        if ($LASTEXITCODE -ne 0) {
            exit $LASTEXITCODE
        }
        & $cmake --build $buildDir --config Release --parallel
        if ($LASTEXITCODE -ne 0) {
            exit $LASTEXITCODE
        }
    }

    $native = Join-Path $PSScriptRoot $(if ($Tests) { 'build\selftests\Release\UNDMA_V3.exe' } else { 'build\Release\UNDMA_V3.exe' })
    if (-not (Test-Path -LiteralPath $native -PathType Leaf)) {
        throw "V3 native output is missing: $native"
    }
}
finally {
    Pop-Location
}
