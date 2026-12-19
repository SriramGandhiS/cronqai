<#
.SYNOPSIS
  Builds Cronq in Release configuration and stages files into windows/dist/ for packaging.
#>
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$WindowsDir = Split-Path -Parent $ScriptDir
$BuildDir = Join-Path $WindowsDir "build"
$DistDir = Join-Path $WindowsDir "dist"
$PortableDir = Join-Path $WindowsDir "dist-portable"

Write-Host "=== Configuring Release build ==="
cmake -S $WindowsDir -B $BuildDir -A x64 -DCRONQ_WEBVIEW2=ON -DCRONQ_UIACCESS=ON
if ($LASTEXITCODE -ne 0) { throw "CMake configuration failed ($LASTEXITCODE)" }

Write-Host "=== Building Release targets ==="
cmake --build $BuildDir --config Release --target cronq cronqw cronqw_uia cronqsvc cronq_dx_hook CronqLauncher CronqLauncherPortable
if ($LASTEXITCODE -ne 0) { throw "CMake build failed ($LASTEXITCODE)" }

$ReleaseBin = Join-Path $BuildDir "Release"
if (-not (Test-Path $ReleaseBin)) {
    # MinGW or single-config build fallback
    $ReleaseBin = $BuildDir
}

$UiSrc = Join-Path $ReleaseBin "ui"
foreach ($name in @('cronq.exe', 'cronqw.exe', 'cronqw_uia.exe', 'cronqsvc.exe', 'cronq_dx_hook.dll', 'CronqLauncher.exe', 'CronqLauncherPortable.exe', 'WebView2Loader.dll', 'ui\index.html', 'ui\cronq.css', 'ui\cronq.js', 'ui\launcher.html')) {
    if (-not (Test-Path (Join-Path $ReleaseBin $name) -PathType Leaf)) { throw "Missing build payload: $name" }
}

Write-Host "=== Staging full distribution directory: $DistDir ==="
$StagingDir = Join-Path $BuildDir 'staging-dist'
if (Test-Path $StagingDir) { Remove-Item -Recurse -Force $StagingDir }
New-Item -ItemType Directory -Path $StagingDir | Out-Null
foreach ($name in @('cronq.exe', 'cronqw.exe', 'cronqw_uia.exe', 'cronqsvc.exe', 'cronq_dx_hook.dll', 'CronqLauncher.exe', 'WebView2Loader.dll')) {
    Copy-Item (Join-Path $ReleaseBin $name) -Destination $StagingDir -Force
}
Copy-Item -Path $UiSrc -Destination (Join-Path $StagingDir 'ui') -Recurse -Force
Get-ChildItem -Path $StagingDir -Recurse -Include '*.pdb','*CronqAdmin*' -Force -ErrorAction SilentlyContinue | Remove-Item -Recurse -Force
if (Test-Path $DistDir) { Remove-Item -Recurse -Force $DistDir }
Move-Item -Path $StagingDir -Destination $DistDir

Write-Host "=== Staging portable distribution directory: $PortableDir ==="
$PortStage = Join-Path $BuildDir 'staging-portable'
if (Test-Path $PortStage) { Remove-Item -Recurse -Force $PortStage }
New-Item -ItemType Directory -Path $PortStage | Out-Null
foreach ($name in @('cronq.exe', 'cronqw.exe', 'WebView2Loader.dll')) {
    Copy-Item (Join-Path $ReleaseBin $name) -Destination $PortStage -Force
}
Copy-Item (Join-Path $ReleaseBin 'CronqLauncherPortable.exe') -Destination (Join-Path $PortStage 'CronqLauncher.exe') -Force
Copy-Item -Path $UiSrc -Destination (Join-Path $PortStage 'ui') -Recurse -Force
New-Item -ItemType Directory -Path (Join-Path $PortStage 'data') | Out-Null
Set-Content -Path (Join-Path $PortStage 'portable.flag') -Value 'portable' -Encoding ascii
Get-ChildItem -Path $PortStage -Recurse -Include '*.pdb','*CronqAdmin*' -Force -ErrorAction SilentlyContinue | Remove-Item -Recurse -Force
if (Test-Path $PortableDir) { Remove-Item -Recurse -Force $PortableDir }
Move-Item -Path $PortStage -Destination $PortableDir

$FullZip = Join-Path $WindowsDir 'cronq-win64.zip'
$PortZip = Join-Path $WindowsDir 'cronq-portable-win64.zip'
if (Test-Path $FullZip) { Remove-Item -Force $FullZip }
if (Test-Path $PortZip) { Remove-Item -Force $PortZip }
Compress-Archive -Path (Join-Path $DistDir '*') -DestinationPath $FullZip -Force
Compress-Archive -Path (Join-Path $PortableDir '*') -DestinationPath $PortZip -Force
Write-Host "Full zip: $FullZip ($((Get-FileHash $FullZip -Algorithm SHA256).Hash.ToLowerInvariant()))"
Write-Host "Portable zip: $PortZip ($((Get-FileHash $PortZip -Algorithm SHA256).Hash.ToLowerInvariant()))"
Get-ChildItem -Path $DistDir
