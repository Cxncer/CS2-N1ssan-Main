# n1ssan — Packaged Release Verification
#
# Checks a staged release against what the launcher and injector expect: required
# files, x64 binaries, a manifest whose version matches VERSION, and artifact
# hashes that still match the files on disk.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\verify-package.ps1
#   powershell ... -Release <folder> -Root <repo root>

param(
    [string]$Root = (Split-Path -Parent $PSScriptRoot),
    [string]$Release = ''
)

$ErrorActionPreference = 'Stop'

if ([string]::IsNullOrWhiteSpace($Release)) {
    $Release = Join-Path $Root 'release\n1ssan'
}

# A release is written as an archive: release\ holds n1ssan-<version>-win64.zip
# and no staged folder. When there is no folder to check, unpack the newest
# archive into a temporary directory so this verifies exactly what ships, and
# delete that directory on the way out.
$temporaryRoot = $null

function Remove-TemporaryRoot {
    if ($script:temporaryRoot -and (Test-Path $script:temporaryRoot)) {
        Remove-Item $script:temporaryRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
}

if (!(Test-Path $Release)) {
    $archive = Get-ChildItem (Join-Path $Root 'release') -Filter 'n1ssan-*-win64.zip' -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime -Descending |
        Select-Object -First 1

    if ($archive) {
        $temporaryRoot = Join-Path ([System.IO.Path]::GetTempPath()) ('n1ssan-verify-' + [guid]::NewGuid().ToString('N'))
        Expand-Archive -Path $archive.FullName -DestinationPath $temporaryRoot -Force
        $Release = Join-Path $temporaryRoot 'n1ssan'
        Write-Host "Archive: $($archive.FullName) (unpacked for verification)"
    }
}

$failures = 0

function Check([string]$Name, [bool]$Passed, [string]$Detail = '') {
    if ($Passed) {
        Write-Host ("[PASS] " + $Name + $(if ($Detail) { " - $Detail" } else { '' }))
    }
    else {
        Write-Host ("[FAIL] " + $Name + $(if ($Detail) { " - $Detail" } else { '' }))
        $script:failures++
    }
}

function Get-PeMachine([string]$Path) {
    # Reads the COFF header machine field: 0x8664 = x64.
    $bytes = [System.IO.File]::ReadAllBytes($Path)
    if ($bytes.Length -lt 0x40) { return $null }
    $peOffset = [BitConverter]::ToInt32($bytes, 0x3C)
    if ($peOffset -le 0 -or $peOffset + 6 -ge $bytes.Length) { return $null }
    if ($bytes[$peOffset] -ne 0x50 -or $bytes[$peOffset + 1] -ne 0x45) { return $null }
    return [BitConverter]::ToUInt16($bytes, $peOffset + 4)
}

Write-Host "=== n1ssan packaged release verification ==="
Write-Host "Release: $Release"

Check 'release folder or archive available' (Test-Path $Release) $Release
if ($failures -gt 0) { Remove-TemporaryRoot; exit 1 }

$required = @(
    'n1ssan-launcher.exe',
    'n1ssan-apex.exe',
    'assets\icons\n1ssan-icon-white.png',
    'data\offsets.json',
    'data\manifest.json',
    'dll\n1ssan-dll.dll',
    'dll\MinHook.x64.dll',
    'dll\n1ssan-radar.dll',
    'injector\n1ssan-injector.exe',
    'runtime\node.exe',
    'runtime\bridge\server.js',
    'runtime\package.json',
    'web\dist\index.html',
    'web\dist\obsidian.html'
)

foreach ($relative in $required) {
    Check "present $relative" (Test-Path (Join-Path $Release $relative))
}

# The package root holds the two executables and nothing else: every support file
# lives in its own folder, so the archive is easy to navigate.
$expectedRootFiles = @('n1ssan-launcher.exe', 'n1ssan-apex.exe')
$expectedRootFolders = @('assets', 'data', 'dll', 'injector', 'runtime', 'web')

$rootFiles = @(Get-ChildItem $Release -File | Select-Object -ExpandProperty Name)
$unexpectedFiles = @($rootFiles | Where-Object { $expectedRootFiles -notcontains $_ })
Check 'package root holds only the two executables' ($unexpectedFiles.Count -eq 0) ($unexpectedFiles -join ', ')

$rootFolders = @(Get-ChildItem $Release -Directory | Select-Object -ExpandProperty Name)
$unexpectedFolders = @($rootFolders | Where-Object { $expectedRootFolders -notcontains $_ })
Check 'package root holds only known folders' ($unexpectedFolders.Count -eq 0) ($unexpectedFolders -join ', ')

# The offset dataset Apex reads and rewrites must travel with the release and
# stay parseable: the runtime, Apex, and the build all answer to this file.
$datasetPath = Join-Path $Release 'data\offsets.json'
if (Test-Path $datasetPath) {
    try {
        $dataset = Get-Content $datasetPath -Raw | ConvertFrom-Json
        Check 'offsets.json schema version' ($dataset.schemaVersion -eq 1) "schemaVersion=$($dataset.schemaVersion)"
        Check 'offsets.json dataset name' ($dataset.dataset -eq 'n1ssan-offsets') "dataset=$($dataset.dataset)"
        Check 'offsets.json has a version' (![string]::IsNullOrWhiteSpace($dataset.version)) "version=$($dataset.version)"
        $entryCount = @($dataset.entries).Count
        Check 'offsets.json has entries' ($entryCount -gt 0) "entries=$entryCount"
        $names = @($dataset.entries | ForEach-Object { $_.name })
        Check 'offsets.json entry names are unique' (($names | Select-Object -Unique).Count -eq $names.Count) ($names -join ', ')
        $badPatterns = @($dataset.entries | Where-Object { $_.pattern -notmatch '^[0-9A-F?\s]+$' } | ForEach-Object { $_.name })
        Check 'offsets.json patterns are hexadecimal' ($badPatterns.Count -eq 0) ($badPatterns -join ', ')

        # A release may not ship an unverified dataset: every entry must carry the
        # RVA Apex resolved against the live module, and no entry may be marked
        # low confidence. Apex refuses to apply low-confidence findings, so a low
        # value here means the file was edited outside Apex.
        $unresolved = @($dataset.entries | Where-Object { $null -eq $_.rva } | ForEach-Object { $_.name })
        Check 'offsets.json entries all carry a resolved RVA' ($unresolved.Count -eq 0) ($unresolved -join ', ')
        $lowConfidence = @($dataset.entries |
            Where-Object { $_.PSObject.Properties['confidence'] -and $_.confidence -eq 'low' } |
            ForEach-Object { $_.name })
        Check 'offsets.json has no low-confidence entries' ($lowConfidence.Count -eq 0) ($lowConfidence -join ', ')
    }
    catch {
        Check 'offsets.json parses' $false $_.Exception.Message
    }
}

# The DLL folder holds one runtime and the Rada observation component. A second copy
# hooking FrameStageNotify crashes the client, so any other n1ssan*.dll is a failure.
# n1ssan-radar.dll is exempted deliberately: it installs no hooks at all - n1ssan-dll.dll
# loads it into the game process only when an authenticated Bridge session wrote the
# Rada switch (development/CS2-n1ssan/src/rada/trigger.cpp) - so shipping it beside the
# runtime is expected, while a stale n1ssan-gloves / n1ssan-matchdetect copy still fails.
$knownComponents = @('n1ssan-dll.dll', 'n1ssan-radar.dll')
$extraDlls = @(Get-ChildItem (Join-Path $Release 'dll') -Filter 'n1ssan*.dll' -ErrorAction SilentlyContinue |
    Where-Object { $knownComponents -notcontains $_.Name })
Check 'dll folder holds only the runtime and known components' ($extraDlls.Count -eq 0) (($extraDlls | ForEach-Object { $_.Name }) -join ', ')

$runtimeDll = Join-Path $Release 'dll\n1ssan-dll.dll'
Check 'the runtime itself is present in dll\' (Test-Path $runtimeDll)

foreach ($relative in @('n1ssan-launcher.exe', 'n1ssan-apex.exe', 'injector\n1ssan-injector.exe', 'dll\n1ssan-dll.dll', 'dll\n1ssan-radar.dll', 'runtime\node.exe')) {
    $path = Join-Path $Release $relative
    if (!(Test-Path $path)) { continue }
    $machine = Get-PeMachine $path
    Check "x64 binary $relative" ($machine -eq 0x8664) ("machine=0x{0:X4}" -f [int]$machine)
}

$versionFile = Join-Path $Root 'VERSION'
Check 'VERSION file exists' (Test-Path $versionFile)
$expectedVersion = if (Test-Path $versionFile) { (Get-Content $versionFile -Raw).Trim() } else { '' }

$manifestPath = Join-Path $Release 'data\manifest.json'
Check 'manifest exists' (Test-Path $manifestPath)
if (Test-Path $manifestPath) {
    $manifest = Get-Content $manifestPath -Raw | ConvertFrom-Json
    Check 'manifest version matches VERSION' ($manifest.version -eq $expectedVersion) ("manifest=$($manifest.version) VERSION=$expectedVersion")
    Check 'manifest records every component commit' (
        $manifest.components -and $manifest.components.dll -and $manifest.components.injector -and
        $manifest.components.launcher -and $manifest.components.bridge) ($manifest.components | ConvertTo-Json -Compress)
    Check 'manifest records contract versions' (
        $manifest.contracts.statusProtocol -eq 2 -and
        $manifest.contracts.armorySchema -eq 1 -and
        $manifest.contracts.runtimeDocument -eq 2 -and
        $manifest.contracts.integrationSnapshot -eq 3)

    $mismatched = @()
    foreach ($artifact in $manifest.artifacts) {
        $path = Join-Path $Release ($artifact.path -replace '/', '\')
        if (!(Test-Path $path)) { $mismatched += "$($artifact.path) (missing)"; continue }
        $current = (Get-FileHash $path -Algorithm SHA256).Hash.ToLowerInvariant()
        if ($current -ne $artifact.sha256) { $mismatched += "$($artifact.path) (hash changed)" }
    }
    Check 'every recorded artifact hash matches the staged file' ($mismatched.Count -eq 0) ($mismatched -join ', ')
}

Write-Host ''
Remove-TemporaryRoot

if ($failures -gt 0) {
    Write-Host "PACKAGE VERIFY FAILED: $failures check(s) failed."
    exit 1
}

Write-Host "PACKAGE VERIFY OK - $expectedVersion archive layout matches the release contract."
exit 0
