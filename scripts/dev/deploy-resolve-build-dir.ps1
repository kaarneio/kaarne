# SPDX-License-Identifier: AGPL-3.0-or-later
# Picks the NEWEST kaarne.exe among the candidate build dirs, by file timestamp
# only (LastWriteTime -- the linker's write; nothing inside the binaries is
# read, there's no version file to read either). Used by scripts/dev/deploy-build.bat.
#
# Candidates, in the order they're listed (ties keep the earlier one):
#   - the binaryDir of every configure preset in $PresetsPath whose name starts
#     with "kaarne-central-build" (the
#     daemon-generated CMakeUserPresets.json; since N9 no other family is read,
#     the older one named the same binaryDirs:
#     the central main tree and its twins -- whichever profile CLion is
#     currently building with)
#   - the main tree under the CONFIGURED build root, in case the presets file is
#     absent: <build root>\<repo>\<repo>-main, <repo> = the name of the folder
#     that holds $PresetsPath (Worktree.cpp write_build_presets_for_checkout).
#     The build root is read like the daemon reads it: KAARNE_BUILD_ROOT, else
#     "build_root" of config.json in the home folder, else <home>\build.
#     The home folder: KAARNE_HOME, else .kaarne under USERPROFILE.
#   - every -Candidates dir passed in (the legacy
#     cmake-build-debug-visual-studio\ CLion tree under the repo)
# Duplicates are collapsed. No build path is written in this file.
#
# Output, one line per candidate, pipe-separated for the .bat's `for /f`:
#   NEWEST|<dir>|<yyyy-MM-dd HH:mm:ss>     the winner (exactly one, if any)
#   OLDER|<dir>|<yyyy-MM-dd HH:mm:ss>      has a kaarne.exe, but not the newest
#   NOEXE|<dir>|                           dir exists but holds no kaarne.exe
#   MISSING|<dir>|                         dir doesn't exist
# Exit 1 (still printing the list) when no candidate has a kaarne.exe at all.
#
# Kept as a .ps1 (not an inline `powershell -Command`) for the same reason as
# deploy-list-kaarne-processes.ps1: nested quoting through cmd.exe is fragile,
# and cmd can't compare file timestamps portably at all.
param(
    [string]$PresetsPath,
    # ';'-separated list: `powershell -File` hands arguments over as literal
    # strings, so a [string[]] parameter would never get split by cmd.
    [string]$Candidates = ''
)
# Into a NEW variable: assigning an array back to the [string]-typed parameter
# would silently re-join it into one space-separated (and invalid) path.
$candidateList = @($Candidates -split ';' | Where-Object { $_ -ne '' })

$dirs = New-Object System.Collections.Generic.List[string]

if ($PresetsPath -and (Test-Path -LiteralPath $PresetsPath)) {
    try {
        $json = Get-Content -Raw -LiteralPath $PresetsPath | ConvertFrom-Json
        $sourceDir = Split-Path -Parent (Resolve-Path -LiteralPath $PresetsPath).Path
        foreach ($preset in @($json.configurePresets)) {
            if (-not $preset.name -or -not $preset.binaryDir) { continue }
            if (-not $preset.name.StartsWith('kaarne-central-build')) { continue }
            $d = ([string]$preset.binaryDir).Replace('${sourceDir}', $sourceDir) -replace '/', '\'
            if (-not [System.IO.Path]::IsPathRooted($d)) { $d = Join-Path $sourceDir $d }
            $dirs.Add($d)
        }
    } catch {
        # unreadable presets file: just fall through to the explicit candidates
    }
}

# The main tree under the configured build root (see the header).
$homeDir = $env:KAARNE_HOME
if ($homeDir) {
    $homeDir = $homeDir.TrimEnd('\', '/')
} else {
    $homeDir = Join-Path $env:USERPROFILE '.kaarne'
}
$buildRoot = $env:KAARNE_BUILD_ROOT
if (-not $buildRoot) {
    $configPath = Join-Path $homeDir 'config.json'
    if (Test-Path -LiteralPath $configPath) {
        try {
            $config = Get-Content -Raw -LiteralPath $configPath | ConvertFrom-Json
            $buildRoot = [string]$config.build_root
        } catch {
            # unreadable config file: fall through to the default below
        }
    }
}
if (-not $buildRoot) { $buildRoot = Join-Path $homeDir 'build' }
$repoName = ''
if ($PresetsPath) { $repoName = Split-Path -Leaf (Split-Path -Parent $PresetsPath) }
if ($repoName) {
    $dirs.Add([System.IO.Path]::Combine(($buildRoot -replace '/', '\'), $repoName, "$repoName-main"))
}

foreach ($c in $candidateList) { if ($c) { $dirs.Add($c) } }

# Normalize + dedupe (case-insensitive, trailing separator stripped).
$seen = @{}
$unique = @()
foreach ($d in $dirs) {
    $full = [System.IO.Path]::GetFullPath($d).TrimEnd('\')
    $key = $full.ToLowerInvariant()
    if ($seen.ContainsKey($key)) { continue }
    $seen[$key] = $true
    $unique += $full
}

$rows = @()
foreach ($d in $unique) {
    if (-not (Test-Path -LiteralPath $d -PathType Container)) {
        $rows += [pscustomobject]@{ Dir = $d; Exe = $null; Stamp = $null }
        continue
    }
    $exe = Join-Path $d 'kaarne.exe'
    if (Test-Path -LiteralPath $exe -PathType Leaf) {
        $rows += [pscustomobject]@{ Dir = $d; Exe = $exe; Stamp = (Get-Item -LiteralPath $exe).LastWriteTime }
    } else {
        $rows += [pscustomobject]@{ Dir = $d; Exe = ''; Stamp = $null }
    }
}

$winner = $null
foreach ($r in $rows) {
    if ($r.Exe -and ($null -eq $winner -or $r.Stamp -gt $winner.Stamp)) { $winner = $r }
}

foreach ($r in $rows) {
    if ($null -eq $r.Exe) {
        Write-Output "MISSING|$($r.Dir)|"
    } elseif ($r.Exe -eq '') {
        Write-Output "NOEXE|$($r.Dir)|"
    } else {
        $stamp = $r.Stamp.ToString('yyyy-MM-dd HH:mm:ss')
        $tag = if ($r -eq $winner) { 'NEWEST' } else { 'OLDER' }
        Write-Output "$tag|$($r.Dir)|$stamp"
    }
}

if ($null -eq $winner) { exit 1 }
exit 0
