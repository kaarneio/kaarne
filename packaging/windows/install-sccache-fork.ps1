# SPDX-License-Identifier: AGPL-3.0-or-later
<#
.SYNOPSIS
    Installs Kaarne's
    fixed sccache fork (branch d1trimfile) into the
    shared cache bin directory.

.DESCRIPTION
    OPERATOR-RUN. Administrator rights are NOT required — this only touches
    files under the cache root's own `bin` directory, which the operator
    already owns.

    This script does NOT restart any sccache server and does NOT merge or
    touch any git branch.
    Order: install the binary here first, verify it, THEN
    merge the Kaarne-side revert commit that switches provisioning back to
    the shared-empty `/d1trimfile` replacement, THEN redeploy. Doing the
    revert before this install re-opens the stale-deps hazard (a stale
    header served from the cache) that the worktree-unique mitigation was
    put in place to close.

    Steps, in order:
      1. Verify -Source's SHA-256 against -ExpectedSha256 (refuses to
         install anything that doesn't match — this is a shared,
         security-relevant binary every worktree on the machine will run).
      2. Idempotency check: if -Dest already has the same hash installed,
         this is a no-op (exit 0, nothing touched).
      3. Refuse (no changes made) if any `kaarne_tests.exe`, `cl.exe`, or
         `ninja.exe` process is currently running — a build or test gate in
         flight is almost certainly using the CURRENT binary via a live
         sccache client/server pair; installing underneath it is how a
         gate ends up "testing" a binary that was replaced mid-run. This
         only LISTS matching processes — it never kills anything (Kaarne's
         own standing rule: never kill a process by image name).
      4. Back up whatever is currently at -Dest to "<Dest>.previous"
         (overwriting any prior .previous — exactly one kept, not an
         accumulating pile of `.old-*`/`.replaced-*` files).
      5. Copy -Source to -Dest.
      6. Append one line to "<Dest's directory>\sccache-kaarne.PROVENANCE.txt"
         recording date, SHA-256, source commit, and who ran this.
      7. Print the exact instruction for restarting ONLY the port-4227
         server (never 4226) via kaarne-build.bat's own self-heal path, and
         a verification command.

.PARAMETER Source
    Path to the built fork binary to install. Defaults to the fork build's
    release output (sccache-fork\target\release\sccache.exe, under the build
    root resolved as -Dest's cache root is).

.PARAMETER Dest
    Path to install to: <cache root>\bin\sccache.exe, the cache root by
    the daemon's own rule (Orchestrator::RootsConfig): $env:KAARNE_CACHE_ROOT,
    else the `cache_root` value read (read-only) from
    config.json in $env:KAARNE_HOME, with no home named in
    $env:USERPROFILE\.kaarne; else $env:USERPROFILE\.kaarne\cache. The new
    name only, as the daemon, so the same file kaarne_sccache_fork_path() in
    Worktree.cpp names. No path is built in.

.PARAMETER ExpectedSha256
    SHA-256 the -Source binary must match before anything is installed.
    Defaults to the SHA-256 of the proven fork build:
    08787caf28607f0711709f1273ae9a37360c07e875dbdfed1463b33fcf79db03

.EXAMPLE
    # Dry run against the real shared path -- shows exactly what would
    # happen without touching anything.
    .\install-sccache-fork.ps1 -WhatIf

.EXAMPLE
    # Real install once the Verifier's PASS and a review of this script are
    # both in hand.
    .\install-sccache-fork.ps1

.EXAMPLE
    # Test harness usage (NEVER against the real <cache root>\bin):
    .\install-sccache-fork.ps1 -Dest 'C:\temp\fake-cache\bin\sccache.exe' -WhatIf
#>
[CmdletBinding(SupportsShouldProcess = $true, ConfirmImpact = 'Medium')]
param(
    [string]$Source,

    [string]$Dest,

    [string]$ExpectedSha256 = '08787caf28607f0711709f1273ae9a37360c07e875dbdfed1463b33fcf79db03'
)

$ErrorActionPreference = 'Stop'

# KAARNE_X only.
function Get-BrandEnv
{
    param([string]$Name)
    return [Environment]::GetEnvironmentVariable("KAARNE_$Name")
}

# One root, by the daemon's rule (RootsConfig.cpp resolve_root_with_source, root_default_value). -Leaf: 'build' or 'cache'.
function Resolve-KaarneRoot
{
    param([string]$Leaf)
    $value = Get-BrandEnv ('{0}_ROOT' -f $Leaf.ToUpperInvariant())
    if ($value)
    {
        return $value
    }

    # The home by the daemon's rule (RootsConfig.cpp: roots_config_path, root_default_value).
    $kaarneHome = Join-Path $env:USERPROFILE '.kaarne'
    $named = Get-BrandEnv 'HOME'
    foreach ($dir in $(if ($named) { @($named) } else { @($kaarneHome) }))
    {
        $configPath = Join-Path $dir 'config.json'
        if (-not (Test-Path -LiteralPath $configPath))
        {
            continue
        }
        try
        {
            # Read-only -- this script never writes to config.json (Kaarne's
            # own standing rule: never write to a user's config.json).
            $config = Get-Content -LiteralPath $configPath -Raw | ConvertFrom-Json
            if ($config."${Leaf}_root")
            {
                return [string]$config."${Leaf}_root"
            }
        }
        catch
        {
            Write-Warning "install-sccache-fork: could not parse $configPath ($($_.Exception.Message)) -- going on without it"
        }
    }

    return (Join-Path $kaarneHome $Leaf)
}

if (-not $Source)
{
    $Source = [IO.Path]::Combine((Resolve-KaarneRoot -Leaf 'build'), 'Kaarne\session-4b8c720f3d9d\sccache-fork\target\release\sccache.exe')
}
if (-not $Dest)
{
    $Dest = [IO.Path]::Combine((Resolve-KaarneRoot -Leaf 'cache'), 'bin\sccache.exe')
}

Write-Host "[install-sccache-fork] Source:          $Source"
Write-Host "[install-sccache-fork] Dest:            $Dest"
Write-Host "[install-sccache-fork] ExpectedSha256:  $ExpectedSha256"

# --- Step 1: verify the source binary's hash before touching anything ---
if (-not (Test-Path -LiteralPath $Source -PathType Leaf))
{
    throw "install-sccache-fork: -Source '$Source' does not exist or is not a file -- refusing to install"
}

$sourceHash = (Get-FileHash -LiteralPath $Source -Algorithm SHA256).Hash
if ($sourceHash -ne $ExpectedSha256)
{
    throw "install-sccache-fork: -Source hash mismatch`n  expected: $ExpectedSha256`n  actual:   $sourceHash`nRefusing to install an unverified binary into a shared cache path every worktree on this machine trusts."
}
Write-Host "[install-sccache-fork] Source hash verified: $sourceHash"

# --- Step 2: idempotency -- same hash already installed is a true no-op ---
if (Test-Path -LiteralPath $Dest -PathType Leaf)
{
    $destHash = (Get-FileHash -LiteralPath $Dest -Algorithm SHA256).Hash
    if ($destHash -eq $ExpectedSha256)
    {
        Write-Host "[install-sccache-fork] Dest already has this exact binary installed (hash matches) -- nothing to do."
        exit 0
    }
    Write-Host "[install-sccache-fork] Dest currently has a different binary (hash $destHash) -- will back it up and replace it."
}
else
{
    Write-Host "[install-sccache-fork] Dest does not exist yet -- this will be a fresh install (no .previous backup to make)."
}

# --- Step 3: refuse if a build or test gate looks like it's in flight ---
# Listing only -- NEVER kills anything (Kaarne's own standing rule: never
# kill a process by image/name, only a PID captured at spawn, and even
# then only for a process this script itself started, which is none).
$watchedNames = @('kaarne_tests', 'cl', 'ninja')
$runningWatched = foreach ($name in $watchedNames)
{
    Get-Process -Name $name -ErrorAction SilentlyContinue
}
if ($runningWatched)
{
    Write-Host "[install-sccache-fork] REFUSING to install -- the following build/test processes are currently running:"
    $runningWatched | ForEach-Object { Write-Host ("    PID {0,-8} {1}" -f $_.Id, $_.ProcessName) }
    Write-Host "[install-sccache-fork] Wait for the build/gate to finish (or confirm these are stale) and re-run. No files were changed."
    exit 1
}
Write-Host "[install-sccache-fork] No kaarne_tests.exe / cl.exe / ninja.exe currently running -- safe to proceed."

# --- Step 4: back up whatever is currently at Dest (exactly one .previous) ---
$destDir = Split-Path -Parent $Dest
$previousPath = "$Dest.previous"
if (Test-Path -LiteralPath $Dest -PathType Leaf)
{
    if ($PSCmdlet.ShouldProcess($previousPath, "Back up current $Dest to .previous (overwriting any prior .previous)"))
    {
        Copy-Item -LiteralPath $Dest -Destination $previousPath -Force
        Write-Host "[install-sccache-fork] Backed up current binary to $previousPath"
    }
}

# --- Step 5: install the new binary ---
if ($PSCmdlet.ShouldProcess($Dest, "Install verified fork binary from $Source"))
{
    if (-not (Test-Path -LiteralPath $destDir))
    {
        New-Item -ItemType Directory -Path $destDir -Force | Out-Null
    }
    Copy-Item -LiteralPath $Source -Destination $Dest -Force
    Write-Host "[install-sccache-fork] Installed $Dest (SHA-256 $sourceHash)"
}

# --- Step 6: append a provenance line (never overwrites prior entries) ---
$provenancePath = Join-Path $destDir 'sccache-kaarne.PROVENANCE.txt'
$who = "$env:USERDOMAIN\$env:USERNAME"
$provenanceLine = "$(Get-Date -Format 'yyyy-MM-dd HH:mm:ssK')  SHA-256=$sourceHash  source_commit=e08e881  source_path=$Source  installed_by=$who  script=install-sccache-fork.ps1"
if ($PSCmdlet.ShouldProcess($provenancePath, "Append provenance line"))
{
    Add-Content -LiteralPath $provenancePath -Value $provenanceLine
    Write-Host "[install-sccache-fork] Appended provenance line to $provenancePath"
    Write-Host "    $provenanceLine"
}

# --- Step 7: operator instructions ---
Write-Host ""
Write-Host "[install-sccache-fork] Install step done. Two things left for the operator, BOTH manual:"
Write-Host ""
Write-Host "  1. Restart ONLY the port-4227 server (never 4226 -- that may be your own"
Write-Host "     IDE's or a manual build's server) via kaarne-build.bat's own self-heal"
Write-Host "     command:"
Write-Host ""
Write-Host '       set "SCCACHE_SERVER_PORT=4227"'
Write-Host "       ""$Dest"" --stop-server"
Write-Host ""
Write-Host "     (the next build''s compiler-launcher invocation auto-spawns a fresh"
Write-Host "     server from the binary just installed -- no explicit ""start"" step"
Write-Host "     exists or is needed). Do NOT run --stop-server without"
Write-Host "     SCCACHE_SERVER_PORT=4227 set -- an unset/default env targets 4226."
Write-Host ""
Write-Host "  2. Verify the install:"
Write-Host ""
Write-Host "       & '$Dest' --version"
Write-Host "       Get-FileHash '$Dest' -Algorithm SHA256"
Write-Host ""
Write-Host "     Expected hash: $ExpectedSha256"
Write-Host ""
Write-Host "  Only after both of the above should the Kaarne-side revert commit"
Write-Host "  be merged and the daemon redeployed."
