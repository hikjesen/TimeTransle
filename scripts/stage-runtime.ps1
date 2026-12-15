[CmdletBinding()]
param(
    [string] $Destination = '',
    [string] $CacheDir = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$repoRoot = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($Destination)) {
    $Destination = Join-Path $repoRoot 'runtime'
}

$dxvkX86 = Join-Path $Destination 'dxvk\x86'
$dxvkX64 = Join-Path $Destination 'dxvk\x64'
$mesaX86 = Join-Path $Destination 'mesa\x86'
$mesaX64 = Join-Path $Destination 'mesa\x64'
$dsoalX86 = Join-Path $Destination 'dsoal\x86'
$dsoalX64 = Join-Path $Destination 'dsoal\x64'

foreach ($dir in $dxvkX86, $dxvkX64, $mesaX86, $mesaX64, $dsoalX86, $dsoalX64) {
    New-Item -ItemType Directory -Path $dir -Force | Out-Null
}

function Copy-IfPresent {
    param([string]$Src, [string]$Dst)
    if (Test-Path -LiteralPath $Src -PathType Leaf) {
        Copy-Item -LiteralPath $Src -Destination $Dst -Force
        return $true
    }
    return $false
}

$dxvkDlls = @('d3d8.dll', 'd3d9.dll', 'd3d10core.dll', 'd3d11.dll', 'dxgi.dll')

if (-not [string]::IsNullOrWhiteSpace($CacheDir) -and (Test-Path -LiteralPath $CacheDir)) {
    foreach ($dll in $dxvkDlls) {
        $x32 = Join-Path $CacheDir "dxvk-2.7.1\x32\$dll"
        $x64 = Join-Path $CacheDir "dxvk-2.7.1\x64\$dll"
        if (-not (Test-Path -LiteralPath $x32)) { $x32 = Join-Path $CacheDir "dxvk\dxvk-2.7.1\x32\$dll" }
        if (-not (Test-Path -LiteralPath $x64)) { $x64 = Join-Path $CacheDir "dxvk\dxvk-2.7.1\x64\$dll" }
        Copy-IfPresent $x32 (Join-Path $dxvkX86 $dll) | Out-Null
        Copy-IfPresent $x64 (Join-Path $dxvkX64 $dll) | Out-Null
    }
    Copy-IfPresent (Join-Path $CacheDir 'lavapipe\vulkan_lvp.dll') (Join-Path $mesaX86 'vulkan_lvp.dll') | Out-Null
    Copy-IfPresent (Join-Path $CacheDir 'lavapipe\lvp_icd.i686.json') (Join-Path $mesaX86 'lvp_icd.i686.json') | Out-Null
    Copy-IfPresent (Join-Path $CacheDir 'llvmpipe\opengl32.dll') (Join-Path $mesaX86 'opengl32.dll') | Out-Null
    Copy-IfPresent (Join-Path $CacheDir 'lavapipe64\vulkan_lvp.dll') (Join-Path $mesaX64 'vulkan_lvp.dll') | Out-Null
    Copy-IfPresent (Join-Path $CacheDir 'lavapipe64\lvp_icd.x86_64.json') (Join-Path $mesaX64 'lvp_icd.x86_64.json') | Out-Null
    foreach ($dll in @('dsound.dll', 'dsoal-aldrv.dll')) {
        Copy-IfPresent (Join-Path $CacheDir "dsoal\Win32\$dll") (Join-Path $dsoalX86 $dll) | Out-Null
        Copy-IfPresent (Join-Path $CacheDir "dsoal\Win64\$dll") (Join-Path $dsoalX64 $dll) | Out-Null
    }
}

$required = @(
    (Join-Path $dxvkX86 'd3d9.dll'),
    (Join-Path $dxvkX64 'd3d11.dll'),
    (Join-Path $mesaX86 'vulkan_lvp.dll'),
    (Join-Path $mesaX86 'lvp_icd.i686.json'),
    (Join-Path $mesaX64 'vulkan_lvp.dll'),
    (Join-Path $mesaX64 'lvp_icd.x86_64.json'),
    (Join-Path $dsoalX86 'dsound.dll'),
    (Join-Path $dsoalX86 'dsoal-aldrv.dll'),
    (Join-Path $dsoalX64 'dsound.dll'),
    (Join-Path $dsoalX64 'dsoal-aldrv.dll')
)

$missing = @($required | Where-Object { -not (Test-Path -LiteralPath $_ -PathType Leaf) })
if ($missing.Count -gt 0) {
    throw "Software renderer runtime files missing:`n$($missing -join "`n")`nProvide -CacheDir pointing to unpacked DXVK 2.7.1 + Mesa 26.3.1 binaries."
}

Write-Output "Staged software renderer runtime at: $Destination"
