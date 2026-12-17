# SPDX-License-Identifier: AGPL-3.0-or-later
<#
    kaarne bootstrap installer (Windows) — the `irm | iex` one-liner:

        irm https://raw.githubusercontent.com/kaarneio/kaarne/main/install.ps1 | iex

    Deliberately thin: download,
    verify, unpack, add to PATH, exec `kaarne setup`. No state detection, no
    questions — that intelligence lives in the wizard subcommand itself
    (`kaarne setup`), not here. This script should almost
    never need to change once it's stable; batch/.bat was explicitly ruled
    out (no sane TLS download or JSON parsing), so this is the only
    Windows-native bootstrap path.

    VERIFY, PRECISELY: this checks the downloaded archive's SHA-256 against
    the .sha256 file package-release.ps1 published alongside it. That is
    integrity only — it catches a truncated/corrupted download or an
    accidentally-mismatched pair of files. It is NOT a cryptographic
    signature: whoever can replace the .zip on the server can replace the
    .sha256 next to it just as easily, so this does not protect against a
    compromised release host or a malicious mirror. Real authenticity
    (code signing / a detached signature checked against a pinned key) is
    unbuilt — flagged here rather than silently implied.

    LOCAL SOURCE (no network, no token): -Source <path> (or $env:KAARNE_SOURCE,
    which is what a piped `irm | iex` can use) installs from a release zip
    (kaarne-<version>-windows-<arch>.zip) or from an already-unpacked package
    directory instead of downloading. If <zip>.sha256 sits beside the zip it
    is verified; otherwise the local file is trusted as-is. The version
    directory is named by KAARNE_VERSION if set, else by the VERSION file the
    package carries, else by the zip's file name. Example, from a checkout:

        .\install.ps1 -Source C:\dist\kaarne-1.4.0-beta-windows-x64.zip

    Tags are the bare version string (1.4.0-beta, no leading "v"), so the
    download URL this script composes is
    releases/download/<tag>/kaarne-<tag>-windows-<arch>.zip.

    -DryRun (or $env:KAARNE_DRY_RUN=1) prints the artifact names and binary this run
    would use, and stops before anything is downloaded or written.

    Configuration is via environment variables (a piped `irm | iex` can't
    take script parameters) — set these before piping if you need to
    override anything:
      KAARNE_VERSION     version to install, e.g. "1.4.0-beta" — the release
                           tag, no leading "v" (default: "latest")
      KAARNE_BASE_URL     override the release download URL prefix — the
                           override point for testing against a local
                           file:// or http://localhost fixture instead of
                           a real GitHub release
      KAARNE_SOURCE        same as -Source (a local zip or unpacked directory)
      KAARNE_INSTALL_DIR  install root (default: $env:LOCALAPPDATA\Kaarne, or
                            $env:USERPROFILE\.kaarne\app - see REDIRECTED INSTALLS)
      KAARNE_ARCH          override detected arch ("x64"/"arm64")
      KAARNE_SKIP_PATH     "1" to leave the user PATH alone (used by the
                            self-test, scripts/selftest-install.ps1)
      KAARNE_SKIP_SETUP    "1" to stop after PATH setup, skip exec'ing
                            `kaarne setup` (used by this script's own test,
                            and useful for anyone who wants the files
                            without the wizard prompting immediately)

    REDIRECTED INSTALLS: PowerShell started inside an app packaged as MSIX (the
    Claude desktop app, for one) may have its %LOCALAPPDATA% writes redirected
    to Packages\<package>\LocalCache\Local\..., a store only that app sees, while
    every path still reads as %LOCALAPPDATA%. A probe file in the install root
    shows it (GetFinalPathNameByHandle names where the file really is). The
    default root then moves to %USERPROFILE%\.kaarne\app, which is not redirected,
    and later runs upgrade that install in place from inside or outside the app.
    A root named by KAARNE_INSTALL_DIR is never moved: a redirected one fails.

#>
param(
    [string]$Source = "",
    [switch]$DryRun
)

$ErrorActionPreference = "Stop"
if (-not $Source -and $env:KAARNE_SOURCE) { $Source = $env:KAARNE_SOURCE }
if ($env:KAARNE_DRY_RUN -eq "1") { $DryRun = $true }

function Write-Status($msg) { Write-Host "==> $msg" }
function Write-Warn($msg) { Write-Warning $msg }

# ---- configuration ---------------------------------------------------------
$Version = if ($env:KAARNE_VERSION) { $env:KAARNE_VERSION } else { "latest" }
$InstallDirIsExplicit = -not [string]::IsNullOrEmpty($env:KAARNE_INSTALL_DIR)
$DefaultInstallDir = if ($env:LOCALAPPDATA) { Join-Path $env:LOCALAPPDATA "Kaarne" } else { "" }
$RelocatedInstallDir = if ($env:USERPROFILE) { Join-Path $env:USERPROFILE ".kaarne\app" } else { "" }
function Test-KaarneInstallRoot([string]$Root) { return ($Root -and (Test-Path -LiteralPath (Join-Path $Root "versions"))) }
# An install that was relocated once stays there, so a machine has one install whichever shell upgrades it.
$InstallDir = if ($InstallDirIsExplicit) { $env:KAARNE_INSTALL_DIR }
    elseif (Test-KaarneInstallRoot $RelocatedInstallDir) { $RelocatedInstallDir }
    else { $DefaultInstallDir }
if (-not $InstallDir) { throw "Neither LOCALAPPDATA nor USERPROFILE is set; set KAARNE_INSTALL_DIR to the folder to install into." }
$BaseUrl = if ($env:KAARNE_BASE_URL) { $env:KAARNE_BASE_URL.TrimEnd('/') } else { "https://github.com/kaarneio/kaarne/releases/download" }

$Arch = if ($env:KAARNE_ARCH) {
    $env:KAARNE_ARCH
} else {
    switch ($env:PROCESSOR_ARCHITECTURE) {
        "AMD64" { "x64" }
        "ARM64" { "arm64" }
        default { $env:PROCESSOR_ARCHITECTURE.ToLowerInvariant() }
    }
}

# A local source never talks to the network, and its version is read from the
# package below unless KAARNE_VERSION names it.
if ($Source) {
    if (-not (Test-Path -LiteralPath $Source)) { throw "-Source not found: $Source" }
    $Source = (Resolve-Path -LiteralPath $Source).Path
    if ($Version -eq "latest") { $Version = "" }
} elseif ($Version -eq "latest" -and -not $DryRun) {
    Write-Status "Resolving latest release..."
    $api = "https://api.github.com/repos/kaarneio/kaarne/releases/latest"
    try {
        $release = Invoke-RestMethod -UseBasicParsing -Uri $api -Headers @{ "User-Agent" = "kaarne-install.ps1" }
        $Version = ($release.tag_name -replace '^v', '')
    } catch {
        throw ("Could not resolve the latest release from {0}. Set `$env:KAARNE_VERSION explicitly to skip this lookup. ({1})" -f $api, $_)
    }
}

# Tags are the bare version (1.4.0-beta): the composed URL carries no "v".
$ArtifactName = if ($Version) { "kaarne-$Version-windows-$Arch" } else { "" }
$ZipUrl = if ($Source) { "" } elseif ($env:KAARNE_BASE_URL) { "$BaseUrl/$ArtifactName.zip" } else { "$BaseUrl/$Version/$ArtifactName.zip" }
$ShaUrl = "$ZipUrl.sha256"

if ($DryRun) {
    if ($Source) { Write-Status "Dry run: would install from local source $Source" } else {
        Write-Status "Dry run: would download $ZipUrl"
    }
    Write-Status "Dry run: would install kaarne.exe and kaarne-agent-host.exe under $InstallDir"
    if (-not $InstallDirIsExplicit -and $InstallDir -ne $RelocatedInstallDir) {
        Write-Status "Dry run: or under $RelocatedInstallDir if writes to $InstallDir turn out to be redirected"
    }
    return
}

# ---- is the install root real? ---------------------------------------------
# MSIX-REDIRECTED-LOCALAPPDATA: see REDIRECTED INSTALLS in the header. Get-Item and Test-Path show the redirected path
# under its unredirected name, so only the final path of an open handle tells them apart.

# The real location of an existing file or directory, or $null when it cannot be told. Defined only if not already
# there: scripts/selftest-release.ps1 supplies its own to simulate a redirection.
if (-not (Get-Command Resolve-KaarneRealPath -CommandType Function -ErrorAction SilentlyContinue)) {
    function Resolve-KaarneRealPath([string]$Path) {
        try {
            if (-not ('KaarneInstaller.FinalPath' -as [type])) {
                Add-Type -ErrorAction Stop -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;
namespace KaarneInstaller {
    public static class FinalPath {
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr security, uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern uint GetFinalPathNameByHandleW(SafeFileHandle file, StringBuilder path, uint size, uint flags);
        public static string Get(string path) {
            // FILE_READ_ATTRIBUTES, share everything, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS (opens directories too).
            using (SafeFileHandle handle = CreateFileW(path, 0x80, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero)) {
                if (handle.IsInvalid) return null;
                StringBuilder final = new StringBuilder(32768);
                uint length = GetFinalPathNameByHandleW(handle, final, (uint)final.Capacity, 0);
                return (length == 0 || length >= final.Capacity) ? null : final.ToString();
            }
        }
    }
}
'@
            }
            return ('KaarneInstaller.FinalPath' -as [type])::Get($Path)
        } catch {
            return $null
        }
    }
}

# Strips the \\?\ prefix a final path carries.
function ConvertTo-KaarnePlainPath([string]$Path) {
    return ($Path -replace '^\\\\\?\\UNC\\', '\\' -replace '^\\\\\?\\', '')
}

# True when $Real is in a package's private store and $Requested did not ask for that. Any other difference between the
# two (a junctioned profile, a subst drive, an 8.3 name) is a link every process sees, and is left alone.
function Test-KaarneRedirected([string]$Requested, [string]$Real) {
    $store = '\\Packages\\[^\\]+\\LocalCache\\'
    return (($Real -match $store) -and ($Requested -notmatch $store))
}

# Writes a new probe file in $Root, which is what gets redirected: a root that already exists for real keeps its new
# files real, a root the app creates does not. Returns the real location of $Root when redirected, else "". Leaves
# nothing behind that it created.
function Get-KaarneRedirectedRoot([string]$Root) {
    $created = @()
    $walk = $Root
    while ($walk -and -not (Test-Path -LiteralPath $walk)) { $created += $walk; $walk = Split-Path -Parent $walk }
    New-Item -ItemType Directory -Force -Path $Root | Out-Null
    $probe = Join-Path $Root (".kaarne-install-probe-" + [System.Guid]::NewGuid().ToString("N"))
    try {
        [System.IO.File]::WriteAllText($probe, "")
        $real = Resolve-KaarneRealPath $probe
        if (-not $real) {
            Write-Status "Could not resolve the real path of $Root; continuing (the check of the installed binary still applies)"
            return ""
        }
        $real = ConvertTo-KaarnePlainPath $real
        if (Test-KaarneRedirected $probe $real) { return (Split-Path -Parent $real) }
        return ""
    } finally {
        Remove-Item -LiteralPath $probe -Force -ErrorAction SilentlyContinue
        foreach ($dir in $created) { Remove-Item -LiteralPath $dir -ErrorAction SilentlyContinue }   # deepest first; only if empty
    }
}

$RedirectedRoot = Get-KaarneRedirectedRoot $InstallDir
if ($RedirectedRoot) {
    $redirectedWhy = "Writes to $InstallDir are redirected to $RedirectedRoot, the private store of the packaged (MSIX) app this PowerShell runs inside. Programs outside that app cannot see them."
    if ($InstallDirIsExplicit) {
        throw "$redirectedWhy`nNot installing into the KAARNE_INSTALL_DIR you named. Run this from a PowerShell started outside the app, or set KAARNE_INSTALL_DIR to a folder outside AppData, for example $RelocatedInstallDir"
    }
    if (-not $RelocatedInstallDir) { throw "$redirectedWhy`nNot installing: USERPROFILE is not set, so there is no other default. Set KAARNE_INSTALL_DIR to a folder outside AppData." }
    $relocatedRedirectedTo = Get-KaarneRedirectedRoot $RelocatedInstallDir
    if ($relocatedRedirectedTo) {
        throw "$redirectedWhy`nNot installing: the fallback $RelocatedInstallDir is redirected too (to $relocatedRedirectedTo). Run this from a PowerShell started outside the app, or set KAARNE_INSTALL_DIR to a folder outside AppData."
    }
    Write-Warn "$redirectedWhy Installing into $RelocatedInstallDir instead; set KAARNE_INSTALL_DIR to choose another folder."
    if (Test-Path -LiteralPath (Join-Path $InstallDir "versions")) {
        Write-Status "An earlier install is stranded in $RedirectedRoot; nothing here uses it, and it can be deleted"
    }
    $InstallDir = $RelocatedInstallDir
}

if ($Source) {
    Write-Status "Installing kaarne from local source $Source into $InstallDir"
} else {
    Write-Status "Installing kaarne $Version ($Arch) into $InstallDir"
}

# Hash-check $ZipPath against the first token of $ShaPath (integrity only).
function Test-ArchiveChecksum($ZipPath, $ShaPath, $Label) {
    Write-Status "Verifying checksum"
    $expectedLine = (Get-Content -Path $ShaPath -TotalCount 1)
    $expectedHash = ($expectedLine -split '\s+')[0].ToLowerInvariant()
    if ([string]::IsNullOrWhiteSpace($expectedHash)) {
        throw "Could not parse an expected hash out of $ShaPath (contents: '$expectedLine')"
    }
    $actualHash = (Get-FileHash -Algorithm SHA256 -Path $ZipPath).Hash.ToLowerInvariant()
    if ($actualHash -ne $expectedHash) {
        throw "Checksum mismatch for $Label`n  expected: $expectedHash`n  actual:   $actualHash`nThe archive is corrupt or was tampered with. Not installing."
    }
    Write-Status "Checksum OK ($actualHash)"
}

# ---- verify the installed binary ------------------------------------------
# INSTALLER-VERIFIES-BINARY: an install is only reported as done once the binary we just installed has actually run.
# Runs `<Exe> <ProbeArgs>` and returns @{ Started; ExitCode; TimedOut; Out; Err; Error }. Never throws.
function Invoke-KaarneProbe([string]$Exe, [string[]]$ProbeArgs, [int]$TimeoutSec = 30) {
    $result = @{ Started = $false; ExitCode = $null; TimedOut = $false; Out = ""; Err = ""; Error = "" }
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $Exe
    $psi.Arguments = ($ProbeArgs -join " ")
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.CreateNoWindow = $true
    $proc = $null
    try {
        $proc = [System.Diagnostics.Process]::Start($psi)
        $result.Started = $true
        $outTask = $proc.StandardOutput.ReadToEndAsync()
        $errTask = $proc.StandardError.ReadToEndAsync()
        if (-not $proc.WaitForExit($TimeoutSec * 1000)) {
            $result.TimedOut = $true
            try { $proc.Kill() } catch { }   # the process this function just started, by object - never by name
            $proc.WaitForExit(5000) | Out-Null
        }
        $result.ExitCode = if ($result.TimedOut) { $null } else { $proc.ExitCode }
        if ($proc.HasExited) { $result.Out = $outTask.Result; $result.Err = $errTask.Result }
    } catch {
        $result.Error = "$_"
    } finally {
        if ($proc) { $proc.Dispose() }
    }
    return $result
}

# Throws (with the reason) unless `<Exe> --version` exits 0 and prints $ExpectedVersion as a whole word. Returns the
# first line it printed. $ExpectedVersion comes from the package's VERSION file, so a binary that starts but is the
# wrong build is refused too. Written to be called again by any later step that needs to re-check an install.
function Test-InstalledBinary([string]$Exe, [string]$ExpectedVersion) {
    Write-Status "Verifying the installed binary: $Exe --version"
    $r = Invoke-KaarneProbe $Exe @("--version")
    if (-not $r.Started) {
        throw "kaarne was unpacked but its binary could not be started: $Exe`n  $($r.Error)`nThe install is NOT usable. Nothing was marked installed."
    }
    if ($r.TimedOut) {
        throw "kaarne was unpacked but '$Exe --version' did not exit within 30 seconds (killed).`nThe install is NOT usable. Nothing was marked installed."
    }
    $code = [int]$r.ExitCode
    if ($code -ne 0) {
        $hex = '0x{0:X8}' -f ([uint32]([int64]$code -band 0xFFFFFFFFL))
        if ($code -eq -1073741515) {
            # STATUS_DLL_NOT_FOUND: the loader could not find a DLL the binary imports, and prints nothing.
            throw "kaarne was unpacked but its binary will not start: it exited $hex (STATUS_DLL_NOT_FOUND) - a required runtime DLL is missing (VCRUNTIME140.dll, from the Microsoft Visual C++ Redistributable) - see the README requirements.`n  binary: $Exe`nThe install is NOT usable. Nothing was marked installed."
        }
        $errLines = @(($r.Err -split "\r?\n") | Where-Object { $_.Trim() } | Select-Object -First 3)
        $detail = if ($errLines.Count) { "`n  stderr: " + ($errLines -join "`n          ") } else { "`n  (it printed nothing on stderr)" }
        throw "kaarne was unpacked but '$Exe --version' failed with exit code $code ($hex).$detail`nThe install is NOT usable. Nothing was marked installed."
    }
    $firstLine = (($r.Out -split "\r?\n") | Where-Object { $_.Trim() } | Select-Object -First 1)
    $words = @(("$firstLine" -split '[\s(),]+') | Where-Object { $_ })
    if (-not $ExpectedVersion -or ($words -cnotcontains $ExpectedVersion)) {
        throw "kaarne was unpacked but '$Exe --version' does not report version '$ExpectedVersion' (the package's VERSION).`n  it printed: $firstLine`nThe install is NOT usable. Nothing was marked installed."
    }
    return "$firstLine"
}

# ---- the user PATH ---------------------------------------------------------
# $Value with $Add appended and every $Remove taken out, whole entries compared; $null when that changes nothing.
function Get-KaarneUpdatedPath([string]$Value, [string]$Add, [string[]]$Remove = @()) {
    $wanted = $Add.TrimEnd('\')
    $gone = @($Remove | ForEach-Object { $_.TrimEnd('\') })
    $entries = @(($Value -split ';') | Where-Object { $_ })
    $kept = @($entries | Where-Object { $gone -inotcontains $_.TrimEnd('\') })
    $hasAdd = @($kept | Where-Object { $_.TrimEnd('\') -ieq $wanted }).Count -gt 0
    if ($hasAdd -and $kept.Count -eq $entries.Count) { return $null }
    if (-not $hasAdd) { $kept += $Add }
    return ($kept -join ';')
}
# Defined only if not already there: scripts/selftest-release.ps1 supplies its own, so it never touches the real PATH.
if (-not (Get-Command Read-KaarneUserPath -CommandType Function -ErrorAction SilentlyContinue)) {
    function Read-KaarneUserPath { return [Environment]::GetEnvironmentVariable("Path", "User") }
}
if (-not (Get-Command Write-KaarneUserPath -CommandType Function -ErrorAction SilentlyContinue)) {
    function Write-KaarneUserPath([string]$Value) { [Environment]::SetEnvironmentVariable("Path", $Value, "User") }
}

# ---- obtain + verify the package -------------------------------------------
$TempDir = Join-Path ([System.IO.Path]::GetTempPath()) ("kaarne-install-" + [System.Guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Force -Path $TempDir | Out-Null
$UnpackDir = Join-Path $TempDir "unpacked"

try {
    if (-not $Source) {
        $ZipPath = Join-Path $TempDir "$ArtifactName.zip"
        $ShaPath = Join-Path $TempDir "$ArtifactName.zip.sha256"
        Write-Status "Downloading $ZipUrl"
        Invoke-WebRequest -UseBasicParsing -Uri $ZipUrl -OutFile $ZipPath

        Write-Status "Downloading $ShaUrl"
        Invoke-WebRequest -UseBasicParsing -Uri $ShaUrl -OutFile $ShaPath

        # ---- verify (checksum only — see header comment) -----------------
        Test-ArchiveChecksum $ZipPath $ShaPath "$ArtifactName.zip"
        Write-Status "Unpacking"
        Expand-Archive -Path $ZipPath -DestinationPath $UnpackDir -Force
    } elseif (Test-Path -LiteralPath $Source -PathType Leaf) {
        # Local zip. A <zip>.sha256 beside it is honoured; none = trusted as-is.
        if (Test-Path -LiteralPath "$Source.sha256") {
            Test-ArchiveChecksum $Source "$Source.sha256" (Split-Path -Leaf $Source)
        } else {
            Write-Status "No $(Split-Path -Leaf $Source).sha256 beside the local zip - installing it unverified"
        }
        Write-Status "Unpacking $Source"
        Expand-Archive -Path $Source -DestinationPath $UnpackDir -Force
    } else {
        # Local directory: an unpacked package (kaarne.exe at its root), or a directory holding exactly one such package.
        New-Item -ItemType Directory -Force -Path $UnpackDir | Out-Null
        $root = $Source
        function Test-PackageRoot($dir) { Test-Path -LiteralPath (Join-Path $dir "kaarne.exe") }
        if (-not (Test-PackageRoot $root)) {
            $kids = @(Get-ChildItem -LiteralPath $root -Directory | Where-Object { Test-PackageRoot $_.FullName })
            if ($kids.Count -ne 1) { throw "-Source directory $Source has no kaarne.exe (and not exactly one package directory inside it)" }
            $root = $kids[0].FullName
        }
        Write-Status "Copying $root"
        Copy-Item -Path (Join-Path $root "*") -Destination $UnpackDir -Recurse -Force
    }

    if (-not (Test-Path -LiteralPath (Join-Path $UnpackDir "kaarne.exe"))) {
        throw "The package did not contain kaarne.exe at its root"
    }

    # Local source: name the version dir by KAARNE_VERSION, else the package's
    # own VERSION file, else the zip's file name (kaarne-<ver>-windows-<arch>).
    if (-not $Version) {
        $versionFile = Join-Path $UnpackDir "VERSION"
        if (Test-Path -LiteralPath $versionFile) {
            $Version = (Get-Content -Path $versionFile -TotalCount 1).Trim()
        } elseif ((Split-Path -Leaf $Source) -match '^kaarne-(?<v>.+)-windows-[^-]+\.zip$') {
            $Version = $Matches['v']
        }
        if (-not $Version -or $Version -notmatch '^[0-9A-Za-z][0-9A-Za-z._+-]*$') {
            throw "Could not determine the package version (no usable VERSION file); set KAARNE_VERSION"
        }
    }

    # ---- install -------------------------------------------------------
    $VersionDir = Join-Path $InstallDir "versions\$Version"
    if (Test-Path $VersionDir) { Remove-Item -Recurse -Force $VersionDir }
    New-Item -ItemType Directory -Force -Path $VersionDir | Out-Null
    Write-Status "Installing into $VersionDir"
    Copy-Item -Path (Join-Path $UnpackDir "*") -Destination $VersionDir -Recurse -Force

    # ---- point "current" at this version (junction — no admin needed) --
    $CurrentDir = Join-Path $InstallDir "current"
    if (Test-Path $CurrentDir) {
        (Get-Item $CurrentDir).Delete()
    }
    New-Item -ItemType Junction -Path $CurrentDir -Target $VersionDir | Out-Null

    # ---- run what we installed (exit code + version), through the PATH entry -----
    # $CurrentDir is the one directory the user PATH gets below, so this runs what a new shell will run, and PATH is
    # written only once that has worked. The real-path check catches what running it cannot: a redirected binary with
    # no junction in the way starts and answers normally inside the app.
    # The binary is built as `kaarne.exe` (CMakeLists.txt's add_executable target name). Nothing below says "Installed"
    # unless it started and reported this package's version.
    $KaarneExe = Join-Path $CurrentDir "kaarne.exe"
    if (-not (Test-Path $KaarneExe)) {
        throw "Unpacked archive did not contain kaarne.exe at the expected path: $KaarneExe"
    }
    $realExe = Resolve-KaarneRealPath $KaarneExe
    if ($realExe -and (Test-KaarneRedirected $KaarneExe (ConvertTo-KaarnePlainPath $realExe))) {
        throw "kaarne was unpacked but the PATH entry's binary $KaarneExe really is $(ConvertTo-KaarnePlainPath $realExe), the private store of the packaged (MSIX) app this PowerShell runs inside. Programs outside that app cannot run it.`nThe install is NOT usable. Nothing was marked installed. Run this from a PowerShell started outside the app, or set KAARNE_INSTALL_DIR to a folder outside AppData."
    }
    $expectedVersion = $Version
    $packageVersionFile = Join-Path $UnpackDir "VERSION"
    if (Test-Path -LiteralPath $packageVersionFile) { $expectedVersion = (Get-Content -Path $packageVersionFile -TotalCount 1).Trim() }
    $versionLine = Test-InstalledBinary $KaarneExe $expectedVersion
    Write-Status "Verified: $versionLine"

    # ---- PATH ----------------------------------------------------------
    # An install not named by KAARNE_INSTALL_DIR also takes the default root's entry off the user PATH when this install went
    # elsewhere (the redirected fallback): left there, an earlier install would keep answering `kaarne` ahead of this one.
    $PathEntry = $CurrentDir
    $supersededEntries = @()
    if (-not $InstallDirIsExplicit) {
        $supersededEntries = @($DefaultInstallDir | Where-Object { $_ -and ($_ -ne $InstallDir) } | ForEach-Object { Join-Path $_ "current" })
    }
    if ($env:KAARNE_SKIP_PATH -eq "1") {
        Write-Status "KAARNE_SKIP_PATH=1 set - leaving the user PATH alone"
    } else {
        $userPath = Read-KaarneUserPath
        $newPath = Get-KaarneUpdatedPath $userPath $PathEntry $supersededEntries
        if ($null -eq $newPath) {
            Write-Status "$PathEntry already on PATH"
        } else {
            Write-Status "Adding $PathEntry to your user PATH"
            $userEntries = @(($userPath -split ';') | ForEach-Object { $_.TrimEnd('\') })
            foreach ($entry in $supersededEntries) { if ($userEntries -icontains $entry) { Write-Status "Taking $entry off your user PATH" } }
            Write-KaarneUserPath $newPath
        }
        # Make it usable in *this* session too, without requiring a new shell.
        $sessionPath = Get-KaarneUpdatedPath $env:Path $PathEntry $supersededEntries
        if ($null -ne $sessionPath) { $env:Path = $sessionPath }
    }

    Write-Status "Installed kaarne $Version to $CurrentDir"

    if ($env:KAARNE_SKIP_SETUP -eq "1") {
        Write-Status "KAARNE_SKIP_SETUP=1 set - skipping kaarne setup. Run it yourself with: kaarne.exe setup"
        return
    }

    # ---- hand off to the wizard -----------------------------------------
    # Everything past this point is `kaarne setup`'s job, not this script's (no logic beyond delivery) - except
    # that its exit code decides whether the install succeeded.
    Write-Status "Launching kaarne setup"
    & $KaarneExe setup
    $setupExit = $LASTEXITCODE
    if ($setupExit -ne 0) {
        throw "'$KaarneExe setup' failed with exit code $setupExit. kaarne is unpacked under $CurrentDir but setup did not complete; fix the cause shown above and run it again: $KaarneExe setup"
    }
} finally {
    Remove-Item -Recurse -Force $TempDir -ErrorAction SilentlyContinue
}
