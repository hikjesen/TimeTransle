[CmdletBinding()]
param([ValidateSet('Debug', 'Release')][string] $Configuration = 'Debug')

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$ctest = Join-Path $root 'out\tools\python\Scripts\ctest.exe'
if (-not (Test-Path -LiteralPath $ctest)) { $ctest = 'ctest.exe' }

Push-Location $root
try {
    foreach ($preset in 'windows-x64', 'windows-x86') {
        & $ctest --preset "$preset-$($Configuration.ToLowerInvariant())"
        if ($LASTEXITCODE) { throw "CTest failed for $preset." }
    }
    $x64 = "out\build\windows-x64\bin\$Configuration"
    $x86 = "out\build\windows-x86\bin\$Configuration"
    Copy-Item "$x86\TimeTransleInjector32.exe", "$x86\TimeTransleHook32.dll" $x64 -Force
    & "$x64\TimeTransleE2ETest64.exe" "$x86\SpeedTarget32.exe" x86
    if ($LASTEXITCODE) { throw 'Cross-architecture speed test failed.' }
    Set-Location ui
    npm.cmd run check
    if ($LASTEXITCODE) { throw 'UI check failed.' }
} finally { Pop-Location }
