# SPDX-License-Identifier: AGPL-3.0-or-later
<#
    .SYNOPSIS
    Builds a kaarne Windows release artifact: kaarne-<version>-windows-<arch>.zip
    plus a matching .sha256 checksum file, next to it under dist/.

    .DESCRIPTION
    Packaging shape, zipped, named
    kaarne-<version>-<os>-<arch>. This is the local release script. The version is
    the FULL release string (e.g. 1.4.0-beta: project() VERSION plus the
    KAARNE_VERSION_PRERELEASE default in CMakeLists.txt), never hardcoded
    here, so a bump in CMakeLists.txt is the only place that needs editing.
    It names the archive and is written to VERSION and MANIFEST.json.
    When -BuildDir holds a configured tree, its generated kaarne/Version.hpp
    must carry that same string (i.e. it was configured with
    -DKAARNE_RELEASE_BUILD=ON); otherwise the script refuses, because the
    archive would be named for a version its binaries do not report.
    -AllowVersionMismatch overrides that for a deliberate dev-build package.

    The archive carries everything a machine needs:
      kaarne.exe, kaarne-index.exe and kaarne-interrupt-helper.exe (a kaarne.exe
      without that helper beside it cannot interrupt sessions),
      kaarne-agent-host.exe (the per-session agent host;
      kaarne.exe resolves it as a sibling), web/, hooks/, profiles/, briefs/, charts/,
      codex/config.toml.example, codex/rules/kaarne-guard.rules, INSTALL.md, service/, VERSION (the full version string) and MANIFEST.json (artifact
      name, version, every other file with its sha256). No desktop shell by default; -IncludeDesktop adds an
      ALREADY-BUILT kaarne-desktop.exe (this script never builds Rust).
    scripts/verify-package.ps1 checks an archive against that list; its
    required list must match what is staged here.

    Normal use is to build through kaarne's `build` tool (shared cache) and
    run this with -SkipBuild -BuildDir <that build tree>. Without -SkipBuild
    the script configures and builds Release (ENABLE_TESTING=OFF) into its
    OWN private tree (build-release by default), which bypasses the shared
    cache — avoid that on a kaarne-provisioned machine.

    .PARAMETER SkipBuild
    Reuse whatever is already in -BuildDir instead of configuring/building
    again. Needs kaarne.exe, kaarne-index.exe, kaarne-interrupt-helper.exe and
    kaarne-agent-host.exe there.

    .PARAMETER IncludeDesktop
    Also stage an already-built kaarne-desktop.exe (from -DesktopExe, default
    desktop/src-tauri/target/release/kaarne-desktop.exe). Fails if it is
    absent; never builds it.
#>
[CmdletBinding()]
param(
    [string]$Configuration = "Release",
    [string]$BuildDir = "build-release",
    [string]$OutDir = "dist",
    [switch]$SkipBuild,
    [switch]$IncludeDesktop,
    [string]$DesktopExe = "desktop/src-tauri/target/release/kaarne-desktop.exe",
    [switch]$AllowVersionMismatch,
    # CMakeLists.txt to read the version from (default: the repo's own; the
    # self-test passes a fixture).
    [string]$CMakeLists = ""
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
Set-Location $RepoRoot

# ---- version -------------------------------------------------------------
# Read straight from CMakeLists.txt — the one place the version is ultimately
# configured from (Version.hpp.in -> Version.hpp): project() VERSION plus the
# KAARNE_VERSION_PRERELEASE default, composed the way CMake composes a release
# build ("1.4.0-beta"; an empty pre-release means just "1.4.0"). Not reading
# the generated header instead: that would require a configured build tree to
# exist before we even know the name of the artifact we're about to build.
# The tree's own header is cross-checked below, once the build step is done.
$cmakeListsPath = if ($CMakeLists) { $CMakeLists } else { Join-Path $RepoRoot "CMakeLists.txt" }
$cmakeListsText = Get-Content -Raw -Path $cmakeListsPath
if ($cmakeListsText -notmatch 'project\(kaarne\s+VERSION\s+(?<ver>[0-9]+\.[0-9]+\.[0-9]+)') {
    throw "Could not find project(kaarne VERSION x.y.z ...) in $cmakeListsPath"
}
$Version = $Matches['ver']
if ($cmakeListsText -match 'set\(KAARNE_VERSION_PRERELEASE\s+"(?<pre>[^"]+)"') {
    $Version = "$Version-$($Matches['pre'])"
}

# ---- os/arch ---------------------------------------------------------------
$Os = "windows"
$Arch = switch ($env:PROCESSOR_ARCHITECTURE) {
    "AMD64"   { "x64" }
    "ARM64"   { "arm64" }
    "x86"     { "x86" }
    default   { $env:PROCESSOR_ARCHITECTURE.ToLowerInvariant() }
}
$ArtifactName = "kaarne-$Version-$Os-$Arch"
Write-Host "==> Packaging $ArtifactName"

# ---- build -----------------------------------------------------------------
if (-not $SkipBuild) {
    $vcvars = "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
    if (-not (Test-Path $vcvars)) {
        throw "vcvars64.bat not found at expected path: $vcvars"
    }

    Write-Host "==> Configuring $BuildDir ($Configuration, ENABLE_TESTING=OFF, KAARNE_RELEASE_BUILD=ON)"
    $configureCmd = "call `"$vcvars`" >nul 2>&1 && cmake -S . -B $BuildDir -G Ninja -DCMAKE_BUILD_TYPE=$Configuration -DENABLE_TESTING=OFF -DKAARNE_RELEASE_BUILD=ON -DKAARNE_ENABLE_DEBUG_TOOLS=OFF"
    cmd /c $configureCmd
    if ($LASTEXITCODE -ne 0) { throw "cmake configure failed (exit $LASTEXITCODE)" }

    Write-Host "==> Building kaarne kaarne-index kaarne-interrupt-helper kaarne-agent-host"
    $buildCmd = "call `"$vcvars`" >nul 2>&1 && cmake --build $BuildDir --target kaarne kaarne-index kaarne-interrupt-helper kaarne-agent-host"
    cmd /c $buildCmd
    if ($LASTEXITCODE -ne 0) { throw "cmake build failed (exit $LASTEXITCODE)" }
} else {
    Write-Host "==> -SkipBuild: reusing existing $BuildDir"
}

$KaarneExe = Join-Path $BuildDir "kaarne.exe"
$IndexExe = Join-Path $BuildDir "kaarne-index.exe"
$HelperExe = Join-Path $BuildDir "kaarne-interrupt-helper.exe"
$AgentHostExe = Join-Path $BuildDir "kaarne-agent-host.exe"
$requiredBuildOutputs = @($KaarneExe, $IndexExe, $HelperExe, $AgentHostExe)
if ($IncludeDesktop) {
    $DesktopPath = if ([System.IO.Path]::IsPathRooted($DesktopExe)) { $DesktopExe } else { Join-Path $RepoRoot $DesktopExe }
    $requiredBuildOutputs += $DesktopPath
}
foreach ($f in $requiredBuildOutputs) {
    if (-not (Test-Path $f)) {
        throw "Expected build output missing: $f (did the build actually produce it?)"
    }
}

# A configured tree carries the version its binaries report; the archive name
# must say the same thing. (A bare stub tree with no generated header, as the
# packaging self-test uses, has nothing to compare and is accepted.)
$generatedHeader = Join-Path $BuildDir "generated/kaarne/Version.hpp"
if (Test-Path $generatedHeader) {
    if ((Get-Content -Raw -Path $generatedHeader) -match 'kVersion\s*=\s*"(?<built>[^"]*)"') {
        if ($Matches['built'] -ne $Version) {
            $msg = "$BuildDir was built as version '$($Matches['built'])' but this package is '$Version'. Configure with -DKAARNE_RELEASE_BUILD=ON (this script does so when it builds) or pass -AllowVersionMismatch."
            if ($AllowVersionMismatch) { Write-Warning $msg } else { throw $msg }
        }
    }
}

# ---- stage -------------------------------------------------------------
$StageRoot = Join-Path $OutDir $ArtifactName
if (Test-Path $StageRoot) { Remove-Item -Recurse -Force $StageRoot }
New-Item -ItemType Directory -Force -Path $StageRoot | Out-Null

# One name per program -- no copy under the old program names and no old-named zip any more.
Copy-Item $KaarneExe $StageRoot
Copy-Item $IndexExe $StageRoot
# AgentProcess::interrupt() spawns this as a sibling of kaarne.exe
# (interrupt_helper_path(), ProcessSupervisor.cpp); without it session
# interrupts fail on Windows.
Copy-Item $HelperExe $StageRoot
# The per-session agent host: resolved as a sibling of kaarne.exe like the
# helper above, so it must ship beside it. Unlike the helper it is long-lived - a RUNNING host holds its image
# file open - which is why the redeploy script (scripts/dev/deploy-build.bat) renames-then-copies it.
Copy-Item $AgentHostExe $StageRoot
if ($IncludeDesktop) { Copy-Item $DesktopPath $StageRoot }

# Whole web/ tree, unpruned — HttpServer.cpp mounts it verbatim at "/" and
# web/mock is genuinely part of the shipped SPA today (there's no build
# step that strips it), so it ships as is.
Copy-Item -Recurse (Join-Path $RepoRoot "web") (Join-Path $StageRoot "web")

# Service/unit templates. Windows-only artifact
# gets the Windows notes; the systemd unit is Linux-only and lives in
# package-release.sh's own staging instead.
$ServiceDir = Join-Path $StageRoot "service"
New-Item -ItemType Directory -Force -Path $ServiceDir | Out-Null
Copy-Item (Join-Path $RepoRoot "packaging\windows\README.md") $ServiceDir
# Guard hook scripts: shipped from the installed package so kaarne init
# registers `bash "<install dir>/hooks/<script>"` (KaarneInitHooks.cpp guard_hook_command) instead of the
# per-project ${CLAUDE_PROJECT_DIR}/packaging/hooks path. Whole directory: the .sh twins read their .py/.ps1 siblings.
# The hooks are kaarne-*.
Copy-Item -Recurse (Join-Path $RepoRoot "packaging\hooks") (Join-Path $StageRoot "hooks")

# Shipped role profiles (+ roster.json, suggested-models.txt) and the generic worker/verifier briefs:
# `kaarne setup --seed-profiles/--seed-briefs` and `kaarne --import-profiles` read them from the installed package.
Copy-Item -Recurse (Join-Path $RepoRoot "packaging\profiles") (Join-Path $StageRoot "profiles")
Copy-Item -Recurse (Join-Path $RepoRoot "packaging\briefs") (Join-Path $StageRoot "briefs")

# Shipped org charts: engineering-v1.json and marketing-v1.json, importable files only.
# The install selects none of them; a user imports one (docs/org-chart.md) and picks it as the default if they want it.
Copy-Item -Recurse (Join-Path $RepoRoot "packaging\charts") (Join-Path $StageRoot "charts")

# The agent-followable install instructions: docs/install.md ships as INSTALL.md at the package root.
Copy-Item (Join-Path $RepoRoot "docs\install.md") (Join-Path $StageRoot "INSTALL.md")

# The Codex project-config template: INSTALL.md's Codex step merges it into <project>/.codex/config.toml.
New-Item -ItemType Directory -Force -Path (Join-Path $StageRoot "codex") | Out-Null
Copy-Item (Join-Path $RepoRoot "packaging\codex\config.toml.example") (Join-Path $StageRoot "codex\config.toml.example")
# The Codex guard rules: not tracked under .codex in the repository; kaarne installs this file into <project>\.codex\rules\
# when it provisions a Codex worktree or scratch directory (src/kaarne/KaarneInitMcpJson.cpp, provision_codex_rules).
New-Item -ItemType Directory -Force -Path (Join-Path $StageRoot "codex\rules") | Out-Null
Copy-Item (Join-Path $RepoRoot "packaging\codex\rules\kaarne-guard.rules") (Join-Path $StageRoot "codex\rules\kaarne-guard.rules")

# VERSION: the full version string, one line — written before the manifest so
# MANIFEST.json lists it like every other staged file.
[System.IO.File]::WriteAllText((Join-Path $StageRoot "VERSION"), "$Version`n", (New-Object System.Text.UTF8Encoding($false)))

# ---- manifest ----------------------------------------------------------
# MANIFEST.json: artifact name, version, and every other staged file with its
# sha256 (relative forward-slash paths, ordinal order). verify-package.ps1
# re-checks these against the archive.
$StageFull = (Resolve-Path $StageRoot).Path.TrimEnd([char]92)
$stagedFiles = Get-ChildItem -Recurse -File -Path $StageFull | ForEach-Object {
    [pscustomobject]@{ Full = $_.FullName; Rel = $_.FullName.Substring($StageFull.Length + 1).Replace([string][char]92, '/') }
} | Sort-Object -Property Rel -CaseSensitive
# One file per line, same shape package-release.sh writes, so verify-package.sh
# can read either platform's manifest with plain sed.
function ConvertTo-JsonString([string]$Text) { '"' + $Text.Replace([string][char]92, [string][char]92 + [string][char]92).Replace('"', [string][char]92 + '"') + '"' }
$fileLines = @($stagedFiles | ForEach-Object {
    $h = (Get-FileHash -Algorithm SHA256 -Path $_.Full).Hash.ToLowerInvariant()
    $n = (Get-Item -LiteralPath $_.Full).Length
    '    {"path": ' + (ConvertTo-JsonString $_.Rel) + ', "sha256": "' + $h + '", "size": ' + $n + '}'
} | Where-Object { $_ -notmatch '"path": "MANIFEST\.json"' })
$manifestText = "{`n  `"artifact`": $(ConvertTo-JsonString $ArtifactName),`n  `"version`": $(ConvertTo-JsonString $Version),`n  `"os`": $(ConvertTo-JsonString $Os),`n  `"arch`": $(ConvertTo-JsonString $Arch),`n  `"files`": [`n" + ($fileLines -join ",`n") + "`n  ]`n}`n"
[System.IO.File]::WriteAllText((Join-Path $StageFull "MANIFEST.json"), $manifestText, (New-Object System.Text.UTF8Encoding($false)))

# ---- archive -------------------------------------------------------------
# Built entry by entry so names always use forward slashes (Windows
# PowerShell 5.1's Compress-Archive writes backslashes, which other unzip
# tools mis-read).
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$ZipPath = Join-Path $OutDir "$ArtifactName.zip"
if (Test-Path $ZipPath) { Remove-Item $ZipPath }
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
$zipFull = Join-Path (Resolve-Path $OutDir).Path "$ArtifactName.zip"
$zipArchive = [System.IO.Compression.ZipFile]::Open($zipFull, [System.IO.Compression.ZipArchiveMode]::Create)
try {
    $allFiles = Get-ChildItem -Recurse -File -Path $StageFull | ForEach-Object {
        [pscustomobject]@{ Full = $_.FullName; Rel = $_.FullName.Substring($StageFull.Length + 1).Replace([string][char]92, '/') }
    } | Sort-Object -Property Rel -CaseSensitive
    foreach ($f in $allFiles) {
        [void][System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zipArchive, $f.Full, $f.Rel, [System.IO.Compression.CompressionLevel]::Optimal)
    }
} finally {
    $zipArchive.Dispose()
}

# ---- checksum ------------------------------------------------------------
# SHA-256 of the archive only — integrity (corruption/truncation in
# transit), not a signature. See install.ps1's own header comment for what
# this does and does not protect against.
$hash = (Get-FileHash -Algorithm SHA256 -Path $ZipPath).Hash.ToLowerInvariant()
$shaLine = "$hash  $ArtifactName.zip"
Set-Content -Path "$ZipPath.sha256" -Value $shaLine -Encoding ascii -NoNewline
Add-Content -Path "$ZipPath.sha256" -Value "" -Encoding ascii

Write-Host "==> Built $ZipPath"
Write-Host "==> $shaLine"
