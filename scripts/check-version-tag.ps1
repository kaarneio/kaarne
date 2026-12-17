# SPDX-License-Identifier: AGPL-3.0-or-later
<#
    .SYNOPSIS
    Fails unless -Tag is EXACTLY the release version string CMake builds.

    .DESCRIPTION
    The release string is "<project VERSION>-<KAARNE_VERSION_PRERELEASE
    default>" read from CMakeLists.txt (e.g. "1.4.0-beta"); an empty
    pre-release default means just "<project VERSION>". The tag is the bare
    string: no leading "v" (kaarne's tag convention is 1.x.0-beta), and
    "1.4.0" does not match "1.4.0-beta". Exit 0 = match, 1 = mismatch (both
    strings printed), 2 = unparsable CMakeLists.txt. The release workflow runs
    this before building so a tag can never ship a binary that reports a
    different version. POSIX counterpart: check-version-tag.sh (same parsing,
    same contract).

    .PARAMETER Tag
    The tag to check, e.g. 1.4.0-beta.

    .PARAMETER CMakeLists
    CMakeLists.txt to read (default: the repo's own; the self-test passes a fixture).
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true, Position = 0)][string]$Tag,
    [string]$CMakeLists = ""
)

$ErrorActionPreference = "Stop"
if (-not $CMakeLists) { $CMakeLists = Join-Path (Split-Path -Parent $PSScriptRoot) "CMakeLists.txt" }
if (-not (Test-Path -LiteralPath $CMakeLists)) {
    [Console]::Error.WriteLine("check-version-tag: not found: $CMakeLists")
    exit 2
}
$text = Get-Content -Raw -LiteralPath $CMakeLists
if ($text -notmatch 'project\(kaarne\s+VERSION\s+(?<ver>[0-9]+\.[0-9]+\.[0-9]+)') {
    [Console]::Error.WriteLine("check-version-tag: no project(kaarne VERSION x.y.z ...) in $CMakeLists")
    exit 2
}
$ver = $Matches['ver']
$pre = if ($text -match 'set\(KAARNE_VERSION_PRERELEASE\s+"(?<pre>[^"]*)"') { $Matches['pre'] } else { "" }
$expected = if ($pre) { "$ver-$pre" } else { $ver }

# -ceq: case-sensitive, exact. A tag is compared as a bare string, nothing stripped.
if ($Tag -ceq $expected) {
    Write-Host "check-version-tag: OK ($Tag)"
    exit 0
}
[Console]::Error.WriteLine("check-version-tag: MISMATCH")
[Console]::Error.WriteLine("  tag:    $Tag")
[Console]::Error.WriteLine("  CMake:  $expected  (from $CMakeLists)")
[Console]::Error.WriteLine("  The tag must be the bare release string (no leading 'v').")
exit 1
