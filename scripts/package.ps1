[CmdletBinding()]
param(
    [ValidateSet('Debug', 'Release')]
    [string] $Configuration = 'Release',

    [ValidatePattern('^\d+\.\d+\.\d+(?:[-+][0-9A-Za-z.-]+)?$')]
    [string] $Version = '0.3.1',

    [switch] $SkipBuild,

    [switch] $RequireSigned
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$repoRoot = Split-Path -Parent $PSScriptRoot
$packageRoot = Join-Path $repoRoot 'out\package'
$packageName = "TimeTransle-$Version-win-x64-portable"
$stageRoot = Join-Path $packageRoot $packageName
$zipPath = Join-Path $packageRoot "$packageName.zip"
$x64Bin = Join-Path $repoRoot "out\build\windows-x64\bin\$Configuration"
$x86Bin = Join-Path $repoRoot "out\build\windows-x86\bin\$Configuration"
$uiRoot = Join-Path $repoRoot 'ui'
$uiDist = Join-Path $uiRoot 'dist'

function Write-Utf8File {
    param(
        [Parameter(Mandatory)]
        [string] $Path,

        [Parameter(Mandatory)]
        [AllowEmptyCollection()]
        [AllowEmptyString()]
        [string[]] $Lines
    )

    $encoding = [System.Text.UTF8Encoding]::new($false)
    [System.IO.File]::WriteAllLines($Path, $Lines, $encoding)
}

function Assert-File {
    param(
        [Parameter(Mandatory)]
        [string] $Path
    )

    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        throw "Required package input is missing: $Path"
    }
}

function Copy-PackageFile {
    param(
        [Parameter(Mandatory)]
        [string] $Source,

        [Parameter(Mandatory)]
        [string] $Destination
    )

    Assert-File -Path $Source
    $destinationDirectory = Split-Path -Parent $Destination
    New-Item -ItemType Directory -Path $destinationDirectory -Force | Out-Null
    Copy-Item -LiteralPath $Source -Destination $Destination -Force
}

if (-not $SkipBuild) {
    Push-Location $uiRoot
    try {
        npm.cmd ci
        if ($LASTEXITCODE) { throw 'npm ci failed.' }
    } finally { Pop-Location }

    & powershell.exe `
        -NoProfile `
        -ExecutionPolicy Bypass `
        -File (Join-Path $PSScriptRoot 'build-all.ps1') `
        -Configuration $Configuration
    if ($LASTEXITCODE -ne 0) {
        throw 'Native build failed.'
    }
}

New-Item -ItemType Directory -Path $packageRoot -Force | Out-Null
$resolvedPackageRoot = (Resolve-Path -LiteralPath $packageRoot).Path
if (-not $stageRoot.StartsWith(
        $resolvedPackageRoot + [System.IO.Path]::DirectorySeparatorChar,
        [System.StringComparison]::OrdinalIgnoreCase)) {
    throw 'Refusing to replace a package directory outside out\package.'
}
if (Test-Path -LiteralPath $stageRoot) {
    Remove-Item -LiteralPath $stageRoot -Recurse -Force
}
foreach ($artifact in @($zipPath)) {
    if (Test-Path -LiteralPath $artifact) {
        Remove-Item -LiteralPath $artifact -Force
    }
}

New-Item -ItemType Directory -Path $stageRoot -Force | Out-Null
Copy-PackageFile `
    -Source (Join-Path $x64Bin 'TimeTransleController.exe') `
    -Destination (Join-Path $stageRoot 'TimeTransleController.exe')
Copy-PackageFile `
    -Source (Join-Path $x64Bin 'TimeTransleHook64.dll') `
    -Destination (Join-Path $stageRoot 'TimeTransleHook64.dll')
Copy-PackageFile `
    -Source (Join-Path $x86Bin 'TimeTransleInjector32.exe') `
    -Destination (Join-Path $stageRoot 'TimeTransleInjector32.exe')
Copy-PackageFile `
    -Source (Join-Path $x86Bin 'TimeTransleHook32.dll') `
    -Destination (Join-Path $stageRoot 'TimeTransleHook32.dll')

$resourceDestination = Join-Path $stageRoot 'resources\ui'
New-Item -ItemType Directory -Path $resourceDestination -Force | Out-Null
Assert-File (Join-Path $uiDist 'index.html')
Copy-Item `
    -Path (Join-Path $uiDist '*') `
    -Destination $resourceDestination `
    -Recurse `
    -Force

$runtimeSource = Join-Path $repoRoot 'runtime'
if (Test-Path -LiteralPath $runtimeSource -PathType Container) {
    Copy-Item `
        -Path $runtimeSource `
        -Destination (Join-Path $stageRoot 'runtime') `
        -Recurse `
        -Force
}

$licenseRoot = Join-Path $stageRoot 'licenses'
$nativeLicenseRoot = Join-Path $licenseRoot 'native'
$npmLicenseRoot = Join-Path $licenseRoot 'npm'
New-Item -ItemType Directory -Path $nativeLicenseRoot -Force | Out-Null
New-Item -ItemType Directory -Path $npmLicenseRoot -Force | Out-Null

$deps = Join-Path $repoRoot 'out\build\windows-x64\_deps'
$jsonSource = Join-Path $deps 'nlohmann_json-src'
$override = Select-String -LiteralPath (Join-Path $deps '..\CMakeCache.txt') -Pattern '^FETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON:PATH=(.+)$'
if ($override) { $jsonSource = $override.Matches[0].Groups[1].Value }

$nativeLicenses = @(
    @{
        Name = 'MinHook'
        Version = '1.3.4'
        License = 'BSD-2-Clause'
        Files = @(
            (Join-Path $repoRoot 'out\build\windows-x64\_deps\minhook-src\LICENSE.txt')
        )
    },
    @{
        Name = 'nlohmann-json'
        Version = '3.12.0'
        License = 'MIT'
        Files = @(
            (Join-Path $jsonSource 'LICENSE.MIT')
        )
    },
    @{
        Name = 'Microsoft-WebView2-SDK'
        Version = '1.0.3856.49'
        License = 'Microsoft.WebView2'
        Files = @(
            (Join-Path $repoRoot 'out\build\windows-x64\_deps\webview2-src\LICENSE.txt'),
            (Join-Path $repoRoot 'out\build\windows-x64\_deps\webview2-src\NOTICE.txt')
        )
    },
    @{
        Name = 'miniaudio'
        Version = '0.11.25'
        License = 'MIT-0 / Public Domain'
        Files = @(
            (Join-Path $repoRoot 'third_party\miniaudio\LICENSE')
        )
    },
    @{
        Name = 'bcdec'
        Version = '0.985'
        License = 'MIT / The Unlicense'
        Files = @(
            (Join-Path $repoRoot 'third_party\bcdec\LICENSE')
        )
    }
)

$noticeRows = [System.Collections.Generic.List[string]]::new()
$noticeRows.Add('NanoOldSong-A v1.3 (Time Song subset) | resources/ui/fonts/Song-A-LICENSE.txt')
$noticeRows.Add('Noto Serif SC (Time Serif subset) | SIL OFL 1.1 | resources/ui/fonts/Serif-SC-OFL.txt')
$noticeRows.Add('EB Garamond (Time Garamond subset) | SIL OFL 1.1 | resources/ui/fonts/Garamond-OFL.txt')
if (Test-Path -LiteralPath $runtimeSource -PathType Container) {
    $noticeRows.Add('DXVK 2.7.1 | zlib | https://github.com/doitsujin/dxvk')
    $noticeRows.Add('Mesa3D (Lavapipe / llvmpipe) 26.3.1 | MIT | https://www.mesa3d.org/')
    $noticeRows.Add('DSOAL r699 | LGPL-2.1-or-later | runtime/dsoal/licenses/DSOAL-License.txt')
    $noticeRows.Add('OpenAL Soft 1.25.2 | LGPL-2.1-or-later | runtime/dsoal/licenses/OpenALSoft-License.txt')
}
foreach ($dependency in $nativeLicenses) {
    $copiedNames = [System.Collections.Generic.List[string]]::new()
    foreach ($licenseFile in $dependency.Files) {
        Assert-File -Path $licenseFile
        $leaf = Split-Path -Leaf $licenseFile
        $destinationName = "$($dependency.Name)-$leaf"
        Copy-PackageFile `
            -Source $licenseFile `
            -Destination (Join-Path $nativeLicenseRoot $destinationName)
        $copiedNames.Add("licenses/native/$destinationName")
    }
    $noticeRows.Add(
        "$($dependency.Name) $($dependency.Version) | " +
        "$($dependency.License) | " +
        ($copiedNames -join ', '))
}

Push-Location $uiRoot
try {
    $npmPaths = @(& npm.cmd ls --omit=dev --all --parseable)
    if ($LASTEXITCODE -ne 0) {
        throw 'Unable to enumerate installed production npm dependencies.'
    }
}
finally {
    Pop-Location
}

$seenPackages = [System.Collections.Generic.HashSet[string]]::new(
    [System.StringComparer]::OrdinalIgnoreCase)
foreach ($npmPath in $npmPaths) {
    if ([string]::IsNullOrWhiteSpace($npmPath) -or
        $npmPath -eq $uiRoot) {
        continue
    }
    $packageJsonPath = Join-Path $npmPath 'package.json'
    Assert-File -Path $packageJsonPath
    $packageJson = Get-Content `
        -Raw `
        -LiteralPath $packageJsonPath `
        -Encoding utf8 |
        ConvertFrom-Json
    $identity = "$($packageJson.name)@$($packageJson.version)"
    if (-not $seenPackages.Add($identity)) {
        continue
    }

    $licenseFiles = @(
        Get-ChildItem -LiteralPath $npmPath -File |
        Where-Object {
            $_.Name -match '^(LICENSE|LICENCE|COPYING|NOTICE)(?:[._-].*)?$'
        } |
        Sort-Object Name
    )
    if ($licenseFiles.Count -eq 0) {
        throw "Production npm dependency '$identity' has no license text."
    }

    $safeIdentity = $identity -replace '[^0-9A-Za-z._-]', '_'
    $copiedNames = [System.Collections.Generic.List[string]]::new()
    foreach ($licenseFile in $licenseFiles) {
        $safeLeaf = $licenseFile.Name -replace '[^0-9A-Za-z._-]', '_'
        $destinationName = "$safeIdentity-$safeLeaf"
        Copy-PackageFile `
            -Source $licenseFile.FullName `
            -Destination (Join-Path $npmLicenseRoot $destinationName)
        $copiedNames.Add("licenses/npm/$destinationName")
    }
    $licenseId = if ($packageJson.license) {
        [string] $packageJson.license
    } else {
        'SEE-LICENSE-FILES'
    }
    $noticeRows.Add(
        "$identity | $licenseId | " +
        ($copiedNames -join ', '))
}

$noticeLines = @(
    'TimeTransle third-party notices',
    '',
    'This portable package contains the following runtime dependencies.',
    'Exact license and notice texts are stored at the listed relative paths.',
    ''
) + ($noticeRows | Sort-Object)
Write-Utf8File `
    -Path (Join-Path $stageRoot 'THIRD-PARTY-NOTICES.txt') `
    -Lines $noticeLines

$portableReadme = @(
    "TimeTransle $Version",
    '',
    'Run TimeTransleController.exe on x64 Windows with the Edge WebView2 Runtime installed.',
    'Keep the controller, 32-bit helper, both hook DLLs and resources together.',
    '',
    'Select a running x64 or x86 desktop program to adjust speed (0.05x to 8x), pause or step.',
    'Unity Mono and IL2CPP use the game time scale. Generic targets use six Win32 clocks:',
    'QPC, GetTickCount64, GetTickCount, timeGetTime and both system FILETIME APIs.',
    'Sleep and SleepEx scaling for generic targets is optional and defaults to OFF.',
    '',
    'Customizable global shortcuts (hold the backtick key):',
    '  F1 / F2 / F3   Apply presets (default 1x / 0.4x / 2.5x)',
    '  F4             Pause or resume',
    '  F5             Save state (software-renderer mode)',
    '  F6             Step while paused',
    '  F9             Load state (software-renderer mode)',
    '  Esc            Show or hide the controller'
)
Write-Utf8File -Path (Join-Path $stageRoot 'README.txt') -Lines $portableReadme

if ($RequireSigned) {
    foreach ($binary in Get-ChildItem -LiteralPath $stageRoot -File | Where-Object Extension -in '.exe', '.dll') {
        if ((Get-AuthenticodeSignature -LiteralPath $binary.FullName).Status -ne 'Valid') {
            throw "Required signature is invalid: $($binary.Name)"
        }
    }
}

Compress-Archive `
    -Path (Join-Path $stageRoot '*') `
    -DestinationPath $zipPath `
    -CompressionLevel Optimal
Write-Output "Portable package: $zipPath"
