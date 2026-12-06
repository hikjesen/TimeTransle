[CmdletBinding()]
param([ValidateSet('Debug', 'Release')][string] $Configuration = 'Debug')

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$cmake = Join-Path $root 'out\tools\python\Scripts\cmake.exe'
if (-not (Test-Path -LiteralPath $cmake)) { $cmake = 'cmake.exe' }

Push-Location (Join-Path $root 'ui')
try {
    npm.cmd run build
    if ($LASTEXITCODE) { throw 'UI build failed.' }
} finally { Pop-Location }

Push-Location $root
try {
    foreach ($preset in 'windows-x64', 'windows-x86') {
        & $cmake --preset $preset
        if ($LASTEXITCODE) { throw "Configure failed for $preset." }
        & $cmake --build --preset "$preset-$($Configuration.ToLowerInvariant())"
        if ($LASTEXITCODE) { throw "Build failed for $preset." }
    }
    $x86 = "out\build\windows-x86\bin\$Configuration"
    Copy-Item "$x86\TimeTransleInjector32.exe", "$x86\TimeTransleHook32.dll" "out\build\windows-x64\bin\$Configuration" -Force
} finally { Pop-Location }
