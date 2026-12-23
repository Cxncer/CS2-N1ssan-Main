# n1ssan — Release Manifest Writer
#
# Called by release\n1ssan-release.bat after staging a temporary folder that is
# deleted once the archive exists. It records exactly what
# went into a build (main repository commit, every component commit, artifact
# hashes) and writes the versioned archive next to the staged folder.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\release.ps1 `
#       -Root <repo root> -Release <staged folder> -Version <x.y.z>

param(
    [Parameter(Mandatory = $true)][string]$Root,
    [Parameter(Mandatory = $true)][string]$Release,
    [Parameter(Mandatory = $true)][string]$Version,
    [switch]$SkipArchive
)

$ErrorActionPreference = 'Stop'

function Get-GitRevision([string]$Directory) {
    try {
        $value = & git -C $Directory rev-parse --short=12 HEAD 2>$null
        if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($value)) { return $null }
        return $value.Trim()
    }
    catch {
        return $null
    }
}

$components = [ordered]@{
    'main'         = $Root
    'dll'          = Join-Path $Root 'development\CS2-n1ssan'
    'injector'     = Join-Path $Root 'development\n1ssan-injectorv2'
    'launcher'     = Join-Path $Root 'development\n1ssan-launcher'
    'bridge'       = Join-Path $Root 'development\n1ssan-web-bridge'
    'gloves'       = Join-Path $Root 'supporting\n1ssan-gloves'
}

$revisions = [ordered]@{}
foreach ($name in $components.Keys) {
    $revisions[$name] = Get-GitRevision $components[$name]
}

$artifactNames = @(
    'n1ssan-launcher.exe',
    'data\offsets.json',
    'dll\n1ssan-dll.dll',
    'dll\MinHook.x64.dll',
    'dll\n1ssan-radar.dll',
    'injector\n1ssan-injector.exe',
    'runtime\node.exe',
    'runtime\bridge\server.js',
    'web\dist\index.html',
    'web\dist\obsidian.html'
)

$artifacts = @()
foreach ($relative in $artifactNames) {
    $path = Join-Path $Release $relative
    if (!(Test-Path $path)) {
        Write-Warning "Manifest: missing artifact $relative"
        continue
    }

    $file = Get-Item $path
    $hashStream = [System.IO.File]::OpenRead($path)
    $hashAlgorithm = [System.Security.Cryptography.SHA256]::Create()
    try {
        $hash = ([BitConverter]::ToString($hashAlgorithm.ComputeHash($hashStream)) -replace '-', '').ToLowerInvariant()
    }
    finally {
        $hashAlgorithm.Dispose()
        $hashStream.Dispose()
    }
    $artifacts += [ordered]@{
        path   = ($relative -replace '\\', '/')
        bytes  = $file.Length
        sha256 = $hash
    }
}

$manifest = [ordered]@{
    product     = 'n1ssan'
    version     = $Version
    platform    = 'win64'
    builtAtUtc  = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
    builtBy     = $env:USERNAME
    components  = $revisions
    contracts   = [ordered]@{
        statusProtocol      = 2
        armorySchema        = 1
        runtimeDocument     = 2
        integrationSnapshot = 3
        loadoutProfiles     = 1
        offsetsDataset      = 1
    }
    artifacts   = $artifacts
}

$manifestPath = Join-Path $Release 'data\manifest.json'
if (!(Test-Path (Split-Path -Parent $manifestPath))) {
    New-Item -ItemType Directory -Path (Split-Path -Parent $manifestPath) | Out-Null
}
$manifest | ConvertTo-Json -Depth 6 | Set-Content -Path $manifestPath -Encoding UTF8
Write-Host "Manifest: $manifestPath"

$archiveDirectory = Join-Path $Root 'release'
if (!(Test-Path $archiveDirectory)) { New-Item -ItemType Directory -Path $archiveDirectory | Out-Null }

$archive = Join-Path $archiveDirectory "n1ssan-$Version-win64.zip"

# ---------------------------------------------------------------- build marker
# A rebuilt release keeps the version number, so version-only comparison cannot
# see it. The launcher reads this marker from the release and offers the update
# when the published build number is larger than the one it was built with.
$launcherVersionFile = Join-Path $Root 'development\n1ssan-launcher\LauncherVersion.cs'
$buildNumber = 0
if (Test-Path $launcherVersionFile) {
    $launcherSource = Get-Content -Path $launcherVersionFile -Raw
    if ($launcherSource -match 'public\s+const\s+int\s+Build\s*=\s*(\d+)') {
        $buildNumber = [int]$matches[1]
    }
}
$markerPath = Join-Path $archiveDirectory 'n1ssan-build.json'
$marker = [ordered]@{
    product    = 'n1ssan'
    version    = $Version
    build      = $buildNumber
    builtAtUtc = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
} | ConvertTo-Json -Depth 4
Set-Content -Path $markerPath -Value $marker -Encoding UTF8
Write-Host "Marker:   $markerPath (build $buildNumber)"

# ---------------------------------------------------------------- release note
# One line per version in "Operation Roadmap.md", so the built artifact and the
# roadmap can never disagree about what shipped. Re-releasing a version replaces
# its line instead of appending a duplicate.
$roadmap = Join-Path $Root 'Operation Roadmap.md'
if (Test-Path $roadmap) {
    $entry = "- **$Version** - $($manifest.builtAtUtc.Substring(0, 10)) | archive ``$(Split-Path -Leaf $archive)`` | main ``$($revisions['main'])`` dll ``$($revisions['dll'])`` injector ``$($revisions['injector'])`` launcher ``$($revisions['launcher'])`` bridge ``$($revisions['bridge'])``"
    $lines = New-Object System.Collections.Generic.List[string]
    foreach ($line in (Get-Content $roadmap)) { $lines.Add($line) }

    $sectionIndex = $lines.IndexOf('## Release History')

    if ($sectionIndex -lt 0) {
        $lines.Add('')
        $lines.Add('## Release History')
        $lines.Add('')
        $lines.Add($entry)
    }
    else {
        # Replace a previous line for the same version instead of duplicating it.
        for ($i = $lines.Count - 1; $i -gt $sectionIndex; $i--) {
            if ($lines[$i].StartsWith("- **$Version**")) { $lines.RemoveAt($i) }
        }

        $insertAt = $sectionIndex + 1
        if ($insertAt -ge $lines.Count) { $lines.Add('') }
        if ($lines[$insertAt].Trim() -ne '') { $lines.Insert($insertAt, '') }
        $lines.Insert($insertAt + 1, $entry)
    }

    Set-Content -Path $roadmap -Value $lines -Encoding UTF8
    Write-Host "Roadmap:  $roadmap (release history updated)"
}

if ($SkipArchive) { return }

# ---------------------------------------------------------------- delta bundles
# Incremental updates: one delta archive per previous release archive still
# present in release\, containing only the files that changed plus a delta.json
# with the removed paths. The launcher downloads the matching delta when its
# installed version is fromVersion, otherwise it falls back to the full archive.
# Launchers older than v1.0.4 cannot read a delta bundle, so those archives are skipped.
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

function Get-ShortTag([string]$VersionText) {
    if ($VersionText -match '(\d+\.\d+\.\d+)') { return 'v' + $matches[1] }
    return $VersionText
}

function Get-VersionFromTag([string]$Tag) {
    if ($Tag -match '(\d+)\.(\d+)\.(\d+)') {
        return [version]("{0}.{1}.{2}" -f $matches[1], $matches[2], $matches[3])
    }
    return [version]'0.0.0'
}

function Get-FileHashHex([string]$Path) {
    $stream = [System.IO.File]::OpenRead($Path)
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $bytes = $sha.ComputeHash($stream)
        return ([BitConverter]::ToString($bytes) -replace '-', '').ToLowerInvariant()
    }
    finally {
        $sha.Dispose()
        $stream.Dispose()
    }
}

function Get-FileHashMap([string]$RootDirectory) {
    $map = @{}
    foreach ($file in Get-ChildItem -Path $RootDirectory -Recurse -File) {
        $relative = $file.FullName.Substring($RootDirectory.Length).TrimStart('\', '/').Replace('\', '/')
        $map[$relative] = Get-FileHashHex $file.FullName
    }
    return $map
}

function Get-ZipHashMap([string]$ZipPath) {
    $map = @{}
    $zip = [System.IO.Compression.ZipFile]::OpenRead($ZipPath)
    try {
        foreach ($entry in $zip.Entries) {
            $name = $entry.FullName.Replace('\', '/')
            if ($name.EndsWith('/')) { continue }
            if ($name.StartsWith('n1ssan/')) { $name = $name.Substring(7) }
            $stream = $entry.Open()
            $sha = [System.Security.Cryptography.SHA256]::Create()
            try {
                $bytes = $sha.ComputeHash($stream)
                $map[$name] = ([BitConverter]::ToString($bytes) -replace '-', '').ToLowerInvariant()
            }
            finally {
                $sha.Dispose()
                $stream.Dispose()
            }
        }
    }
    finally {
        $zip.Dispose()
    }
    return $map
}

$newShort = Get-ShortTag $Version
$newMap = Get-FileHashMap $Release

$previousArchives = @()
if (Test-Path $archiveDirectory) {
    $previousArchives = @(Get-ChildItem -Path $archiveDirectory -Filter 'n1ssan-*-win64.zip' -File)
}

foreach ($oldArchive in $previousArchives) {
    if ($oldArchive.Name -notmatch '^n1ssan-(.+)-win64\.zip$') { continue }
    $oldShort = Get-ShortTag $matches[1]
    if ($oldShort -eq $newShort) { continue }
    if ((Get-VersionFromTag $oldShort) -lt [version]'1.0.4') { continue }

    $oldMap = Get-ZipHashMap $oldArchive.FullName
    $changed = New-Object System.Collections.Generic.List[string]
    $removed = New-Object System.Collections.Generic.List[string]

    foreach ($relative in ($newMap.Keys | Sort-Object)) {
        if (!$oldMap.ContainsKey($relative) -or $oldMap[$relative] -ne $newMap[$relative]) {
            $changed.Add($relative)
        }
    }
    foreach ($relative in ($oldMap.Keys | Sort-Object)) {
        if (!$newMap.ContainsKey($relative)) { $removed.Add($relative) }
    }

    $deltaPath = Join-Path $archiveDirectory "n1ssan-delta-from-$oldShort-to-$newShort.zip"
    if (Test-Path $deltaPath) { Remove-Item $deltaPath -Force }

    $deltaZip = [System.IO.Compression.ZipFile]::Open($deltaPath, [System.IO.Compression.ZipArchiveMode]::Create)
    try {
        foreach ($relative in $changed) {
            $sourcePath = Join-Path $Release ($relative.Replace('/', '\'))
            $entry = $deltaZip.CreateEntry($relative, [System.IO.Compression.CompressionLevel]::Optimal)
            $target = $entry.Open()
            $source = [System.IO.File]::OpenRead($sourcePath)
            try { $source.CopyTo($target) }
            finally {
                $source.Dispose()
                $target.Dispose()
            }
        }

        $deltaDocument = [ordered]@{
            fromVersion = $oldShort
            toVersion   = $newShort
            removed     = @($removed)
        } | ConvertTo-Json -Depth 4
        $deltaEntry = $deltaZip.CreateEntry('delta.json', [System.IO.Compression.CompressionLevel]::Optimal)
        $writer = New-Object System.IO.StreamWriter($deltaEntry.Open(), (New-Object System.Text.UTF8Encoding($false)))
        try { $writer.Write($deltaDocument) }
        finally { $writer.Dispose() }
    }
    finally {
        $deltaZip.Dispose()
    }

    $deltaSize = [math]::Round((Get-Item $deltaPath).Length / 1MB, 2)
    Write-Host "Delta:    $deltaPath ($deltaSize MB, $($changed.Count) changed, $($removed.Count) removed)"
}

if (Test-Path $archive) { Remove-Item $archive -Force }

# Compress the folder itself so the archive unpacks into a single `n1ssan\`
# directory instead of scattering the layout into the extraction target.
Compress-Archive -Path $Release -DestinationPath $archive -CompressionLevel Optimal
$size = [math]::Round((Get-Item $archive).Length / 1MB, 1)
Write-Host "Archive:  $archive ($size MB)"
