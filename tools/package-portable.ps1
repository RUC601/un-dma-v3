param([string]$OutputDirectory, [switch]$SkipBuild)
$ErrorActionPreference='Stop'
$repo=Split-Path $PSScriptRoot -Parent
if (-not $SkipBuild) { & (Join-Path $repo 'build-launcher.ps1'); if ($LASTEXITCODE) { throw 'Product build failed' } }
$config=Get-Content (Join-Path $repo 'launcher\src-tauri\tauri.conf.json') -Raw | ConvertFrom-Json
$version=$config.version
if ($version -notmatch '^\d+\.\d+\.\d+(-[0-9A-Za-z.-]+)?(\+[0-9A-Za-z.-]+)?$') { throw 'A SemVer version is required' }
$npmVersion=(Get-Content (Join-Path $repo 'launcher\package.json') -Raw | ConvertFrom-Json).version
$cargoVersion=[regex]::Match((Get-Content (Join-Path $repo 'launcher\src-tauri\Cargo.toml') -Raw),'(?m)^version = "([^"]+)"').Groups[1].Value
if ($npmVersion -ne $version -or $cargoVersion -ne $version) { throw 'Launcher package versions differ' }
$runtime=Join-Path $repo 'build\Release'
$native=Get-Item -LiteralPath (Join-Path $runtime 'UNDMA_V3.exe')
if ($native.VersionInfo.ProductVersion -ne $version) { throw 'Native and launcher versions differ' }
$launcher=Get-Item -LiteralPath (Join-Path $runtime 'unleashed-launcher.exe')
if ($launcher.VersionInfo.ProductVersion -ne $version -or $launcher.VersionInfo.ProductName -ne $config.productName) { throw 'Launcher and package identity differ' }
if (-not $OutputDirectory) { $OutputDirectory=Join-Path $repo ('dist\'+$version) }
$output=[IO.Path]::GetFullPath($OutputDirectory)
if ((Test-Path -LiteralPath $output) -and @(Get-ChildItem -LiteralPath $output -Force).Count) { throw 'Package output must be empty; choose a new directory' }
New-Item -ItemType Directory -Force $output | Out-Null
$requiredRuntimeFiles=@('UNDMA_V3.exe','unleashed-launcher.exe','info.db','unicorn.dll','embree4.dll','tbb12.dll','tbbmalloc.dll','FTD3XX.dll','FTD3XXWU.dll','Helper64.dll','leechcore.dll','vmm.dll','leechcore_device_rawtcp.dll','leechcore_device_hvsavedstate.dll','leechcore_driver.dll')
$optionalRuntimeFiles=@('FTD2XX.dll','vmsavedstatedumpprovider.dll','abcurves.dll')
foreach ($required in $requiredRuntimeFiles) {
    $sourcePath = Join-Path $runtime $required
    if (-not (Test-Path -LiteralPath $sourcePath -PathType Leaf)) {
        throw "Required V3 runtime file is missing: $required"
    }
    Copy-Item -LiteralPath $sourcePath -Destination $output
}
foreach ($optional in $optionalRuntimeFiles) {
    $sourcePath = Join-Path $runtime $optional
    if (Test-Path -LiteralPath $sourcePath -PathType Leaf) {
        Copy-Item -LiteralPath $sourcePath -Destination $output
    }
}
Copy-Item -LiteralPath (Join-Path $runtime 'assets') -Destination (Join-Path $output 'assets') -Recurse
$packagedMapsDir = Join-Path $output 'assets\maps'
if (Test-Path -LiteralPath $packagedMapsDir) {
    Get-ChildItem -LiteralPath $packagedMapsDir -File -ErrorAction SilentlyContinue |
        Where-Object { $_.Extension -in @('.tri', '.obj') } |
        Remove-Item -Force
} else {
    New-Item -ItemType Directory -Force $packagedMapsDir | Out-Null
}
$mapsReadme = Join-Path $repo 'assets\maps\README.md'
if (Test-Path -LiteralPath $mapsReadme -PathType Leaf) {
    Copy-Item -LiteralPath $mapsReadme -Destination (Join-Path $packagedMapsDir 'README.md') -Force
}
$voiceRoot=Join-Path $runtime 'alert-voice'
$voiceDestination=Join-Path $output 'alert-voice'
foreach($folder in @('kokoro-int8-multi-lang-v1_1','sherpa-onnx-v2.0.1-win-x64-shared-MD-Release')) {
    if(-not (Test-Path -LiteralPath (Join-Path $voiceRoot $folder))) { throw 'Offline Alert resources are missing; run tools/setup-alert-voice.ps1 first' }
    New-Item -ItemType Directory -Force $voiceDestination | Out-Null
    Copy-Item -LiteralPath (Join-Path $voiceRoot $folder) -Destination (Join-Path $voiceDestination $folder) -Recurse
}
foreach($license in @('ESPEAK-NG-DATA-LICENSE.txt','ONNX-RUNTIME-LICENSE.txt','SHERPA-ONNX-LICENSE.txt','SOURCES.txt')) {
    Copy-Item -LiteralPath (Join-Path $voiceRoot $license) -Destination (Join-Path $voiceDestination $license)
}
$manifestFiles=@(Get-ChildItem -LiteralPath $output -File -Recurse | Sort-Object FullName | ForEach-Object {
    @{ path=[IO.Path]::GetRelativePath($output,$_.FullName).Replace('\','/'); sha256=(Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash.ToLowerInvariant() }
})
foreach ($required in $requiredRuntimeFiles) {
    if (-not ($manifestFiles.path -contains $required)) {
        throw "Required V3 runtime file is missing from manifest: $required"
    }
}
@{ version=$version; files=$manifestFiles } | ConvertTo-Json -Depth 8 | Set-Content (Join-Path $output 'portable-manifest.json') -Encoding utf8NoBOM
$zip=Join-Path (Split-Path $output -Parent) ('Unleashed-V3-'+$version+'-windows-x86_64.zip')
if (Test-Path -LiteralPath $zip) { throw 'ZIP already exists; choose a new output directory' }
Add-Type -AssemblyName System.IO.Compression.FileSystem
[IO.Compression.ZipFile]::CreateFromDirectory($output,$zip,[IO.Compression.CompressionLevel]::Optimal,$false)
$signingFile=Join-Path ([Environment]::GetFolderPath('Desktop')) 'UnleashedV3-signing\unleashed-v3.key'
if (-not (Test-Path -LiteralPath $signingFile)) { throw 'The desktop signing key is missing' }
& (Join-Path $repo 'launcher\node_modules\.bin\tauri.cmd') signer sign -f $signingFile --app-version $version $zip
if ($LASTEXITCODE) { throw 'Package signing failed' }
$signature=(Get-Content -LiteralPath ($zip+'.sig') -Raw).Trim()
$manifest=@{version=$version;notes='UN V3';pub_date=[DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ');platforms=@{'windows-x86_64'=@{url=('https://github.com/RUC601/un-dma-v3/releases/download/v'+$version+'/'+[IO.Path]::GetFileName($zip));signature=$signature}}}
$manifest | ConvertTo-Json -Depth 8 | Set-Content (Join-Path (Split-Path $output -Parent) 'latest.json') -Encoding utf8NoBOM
Write-Output ('Local signed package: '+$zip)
Write-Output 'No GitHub Release was published.'
