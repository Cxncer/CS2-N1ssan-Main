# n1ssan — Publish Release
#
# Uploads release\n1ssan-<version>-win64.zip and its matching delta archives to
# the GitHub release for the version. It creates the release when it does not
# exist yet, or replaces the archives and notes when it does. Release notes are
# generated from the commits since the previous version tag when no notes file
# is supplied.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools/publish-release.ps1 `
#       -Root <repo root> -Version <Beta.Build.vX.Y.Z> [-NotesFile <path>] [-DryRun]

param(
    [Parameter(Mandatory = $true)][string]$Root,
    [Parameter(Mandatory = $true)][string]$Version,
    [string]$NotesFile = '',
    [switch]$DryRun
)

# External commands (gh, git) write normal notices to stderr, so only the
# explicit checks below decide a failure. Use Continue and inspect $LASTEXITCODE.
$ErrorActionPreference = 'Continue'

$archive = Join-Path $Root "release\n1ssan-$Version-win64.zip"
if (!(Test-Path $archive)) {
    Write-Error "Release archive not found: $archive. Run release\n1ssan-release.bat build first."
    exit 1
}

$tagMatch = [regex]::Match($Version, 'v(\d+\.\d+\.\d+)$')
if (!$tagMatch.Success) {
    Write-Error "Unexpected version format '$Version'. Expected <channel>.Build.vMAJOR.MINOR.PATCH."
    exit 1
}
$tag = 'v' + $tagMatch.Groups[1].Value

# The full archive plus every delta built for this version.
$releaseDirectory = Join-Path $Root 'release'
$uploadFiles = New-Object System.Collections.Generic.List[string]
$uploadFiles.Add($archive)
$markerFile = Join-Path $releaseDirectory 'n1ssan-build.json'
if (Test-Path $markerFile) { $uploadFiles.Add($markerFile) }
$deltaArchives = @(Get-ChildItem -Path $releaseDirectory -Filter "n1ssan-delta-from-*-to-$tag.zip" -File -ErrorAction SilentlyContinue | Sort-Object Name)
foreach ($delta in $deltaArchives) { $uploadFiles.Add($delta.FullName) }
$uploadNames = @($uploadFiles | ForEach-Object { Split-Path -Leaf $_ })

if (!(Get-Command gh -ErrorAction SilentlyContinue)) {
    Write-Error 'The GitHub CLI (gh) is not installed or not on PATH.'
    exit 1
}

# ---------------------------------------------------------------- release notes
if ([string]::IsNullOrWhiteSpace($NotesFile)) {
    $NotesFile = Join-Path $Root "release\release-notes-$Version.md"
}

if (!(Test-Path $NotesFile)) {
    $lines = New-Object System.Collections.Generic.List[string]
    $lines.Add("# $Version")
    $lines.Add('')

    $tags = @(& git -C $Root tag --list 'v*' --sort=-version:refname 2>$null |
        Where-Object { $_ -and $_ -ne $tag })
    $range = if ($tags.Count -gt 0) { "$($tags[0])..HEAD" } else { 'HEAD' }

    $commits = @(& git -C $Root log $range --no-merges --pretty=format:'- %s' 2>$null |
        Where-Object { $_.Trim() -ne '' })

    $lines.Add('## What changed')
    $lines.Add('')
    if ($commits.Count -gt 0) {
        foreach ($commit in $commits) { $lines.Add($commit.Trim()) }
    }
    else {
        $lines.Add("- Release build $Version")
    }

    $lines.Add('')
    $lines.Add('## Build')
    $lines.Add('')
    $lines.Add("- Version: ``$Version``")
    $lines.Add("- Archive: ``n1ssan-$Version-win64.zip``")
    foreach ($delta in $deltaArchives) {
        $lines.Add("- Delta: ``$($delta.Name)``")
    }
    $lines.Add('')
    $lines.Add('See `RELEASE.md` for the verification checklist and rollback steps.')

    Set-Content -Path $NotesFile -Value $lines -Encoding UTF8
    Write-Host "Notes:    $NotesFile (generated)"
}
else {
    Write-Host "Notes:    $NotesFile"
}

Write-Host "Version:  $Version"
Write-Host "Tag:      $tag"
Write-Host "Archive:  $archive"
Write-Host "Marker:   $markerFile"
foreach ($delta in $deltaArchives) {
    Write-Host "Delta:    $($delta.FullName)"
}

if ($DryRun) {
    Write-Host 'Dry run: nothing was uploaded to GitHub.'
    exit 0
}

Push-Location $Root
try {
    & gh release view $tag *> $null 2>$null
    $exists = ($LASTEXITCODE -eq 0)

    if ($exists) {
        Write-Host "Release $tag exists; uploading the archive and deltas, then removing old archives."
        & gh release upload $tag @uploadFiles --clobber
        if ($LASTEXITCODE -ne 0) { exit 1 }

        # Only the current win64 archive and current deltas belong on a release.
        $assets = & gh release view $tag --json assets --jq '.assets[].name' 2>$null
        foreach ($name in @($assets)) {
            if ([string]::IsNullOrWhiteSpace($name)) { continue }
            if ($uploadNames -contains $name) { continue }
            if ($name -like 'n1ssan-*-win64.zip' -or $name -like 'n1ssan-delta-*.zip') {
                & gh release delete-asset $tag $name --yes
            }
        }

        & gh release edit $tag --title $Version --notes-file $NotesFile
        if ($LASTEXITCODE -ne 0) { exit 1 }
    }
    else {
        Write-Host "Creating release $tag."
        & gh release create $tag @uploadFiles --title $Version --notes-file $NotesFile
        if ($LASTEXITCODE -ne 0) { exit 1 }
    }
}
finally {
    Pop-Location
}

Write-Host "Published $tag ($Version)."
