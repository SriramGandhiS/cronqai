# Run explicitly on an interactive desktop with Cronq already running.
param([string]$BinDir = (Join-Path $PSScriptRoot '../build/Release'))
$ErrorActionPreference='Stop'
$cli=Join-Path $BinDir 'cronq.exe'
$keys=Join-Path $BinDir 'sendkeys.exe'
function Mode {
    $status=& $cli status
    if ($status -notmatch 'APPEARANCE=(\d)') { throw "Missing appearance status: $status" }
    return [int]$Matches[1]
}
$cfgPath=Join-Path $env:APPDATA 'cronq\config.ini'
$camoKey='alt+x'
if ((Test-Path $cfgPath) -and ((Get-Content $cfgPath -Raw) -match 'toggle_key\s*=\s*x')) { $camoKey='alt+c' }
& $keys alt+k+x
$initial=Mode
try {
    if ($initial -ge 2) { & $keys $camoKey }
    $normal=Mode
    & $keys $camoKey
    $camouflage=if($normal -eq 0){3}else{2}
    if ((Mode) -ne $camouflage) { throw "$camoKey did not enable camouflage" }
    & $keys alt+t
    if ((Mode) -ne (5-$camouflage)) { throw 'Alt+T did not invert transparent text color' }
    & $keys alt+t
    if ((Mode) -ne $camouflage) { throw 'Alt+T did not restore transparent text color' }
    & $keys $camoKey
    if ((Mode) -ne $normal) { throw "$camoKey did not restore previous appearance" }
    & $keys alt+k $camoKey alt+t
    if ((Mode) -ne $normal) { throw "$camoKey bypassed the temporary lock" }
    & $keys alt+k+x
    & $keys $camoKey
    if ((Mode) -ne $camouflage) { throw "$camoKey did not work after unlock" }
    & $keys $camoKey
    Write-Output 'camouflage_hotkey_runtime_test: all checks passed'
} finally {
    & $keys alt+k+x
    if ((Mode) -ne $initial) { & $keys $camoKey }
    & $cli show
}
