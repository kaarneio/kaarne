# SPDX-License-Identifier: AGPL-3.0-or-later
<#
    .SYNOPSIS
    Checks a kaarne Windows release archive (kaarne-<version>-windows-<arch>.zip,
    as written by package-release.ps1) for completeness. Exit 0 = pass,
    exit 1 = fail, with every problem named on stderr.

    .DESCRIPTION
    Lists the archive (nothing is extracted to disk) and fails naming each
    REQUIRED file that is missing. Then reads MANIFEST.json out of the archive
    and checks that every manifest entry exists in the archive with a matching
    sha256, and that the archive holds no file the manifest does not list.

    Then reads the PE import tables of every packaged .exe and .dll, out of the
    archive with no tool beyond PowerShell, and fails naming each Visual C++
    runtime DLL one of them needs that is not shipped beside it: without that
    DLL the binary exits 0xC0000135 on a machine with no VC++ redistributable,
    however well it runs on the build box. A file with those extensions that is
    no readable PE image fails too.

    Then extracts the archive to a temporary directory and runs `--version` on
    every packaged .exe from there: each must exit 0 and
    print the version in the archive's VERSION file (kaarne.exe prints
    "<name> <version> (<commit>, built <UTC>)", the version being the second word;
    the other binaries print the bare version). This is the smoke test a stranger's
    machine can repeat, and the run that finds a binary the build box could start
    but another machine cannot.

    The required list below must match what package-release.ps1 stages — if
    one changes, change the other. (Linux counterpart: verify-package.sh.)

    .PARAMETER Archive
    Path to the .zip to check.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true, Position = 0)]
    [string]$Archive,

    # Skip the `--version` run of the packaged .exe files: for a fixture archive whose .exe files are PE stand-ins that
    # cannot run (scripts/selftest-release.ps1). Never for a real release package.
    [switch]$SkipVersionSmoke
)

$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

# Keep in step with package-release.ps1's staging.
$Required = @(
    "kaarne.exe",
    "kaarne-index.exe",
    "kaarne-interrupt-helper.exe",
    "kaarne-agent-host.exe",
    "web/index.html",
    "hooks/kaarne-guard-git.ps1",
    "hooks/kaarne-guard-git.sh",
    "hooks/kaarne-guard-kill.ps1",
    "hooks/kaarne-guard-kill.py",
    "hooks/kaarne-guard-kill.sh",
    "hooks/kaarne-report-denial.sh",
    "codex/rules/kaarne-guard.rules",
    "charts/engineering-v1.json",
    "charts/marketing-v1.json",
    "service/README.md",
    "MANIFEST.json"
)

# Visual C++ runtime DLLs: never part of Windows, installed only by the VC++ redistributable (admin rights). The digit
# keeps out msvcrt.dll and msvcp_win.dll, which are Windows' own, as are ucrtbase.dll and api-ms-win-crt-*.dll.
$VcRuntimeImport = '^(vcruntime|msvcp[0-9]|msvcr[0-9]|vcomp[0-9]|vccorlib|concrt|ucrtbased)'

# The DLL names in a PE image's import and delay-import tables, as written there. Throws on anything malformed.
function Get-PeImports([byte[]]$Image) {
    if ($Image.Length -lt 64 -or $Image[0] -ne 0x4D -or $Image[1] -ne 0x5A) { throw "no MZ header" }
    $pe = [BitConverter]::ToInt32($Image, 0x3C)
    if ($pe -lt 0 -or [BitConverter]::ToUInt32($Image, $pe) -ne 0x00004550) { throw "no PE signature" }
    $sectionCount = [BitConverter]::ToUInt16($Image, $pe + 6)
    $optional = $pe + 24
    $sectionTable = $optional + [BitConverter]::ToUInt16($Image, $pe + 20)
    switch ([BitConverter]::ToUInt16($Image, $optional)) {
        0x10B { $countAt = $optional + 92 }
        0x20B { $countAt = $optional + 108 }
        default { throw "unknown optional header" }
    }
    $dirCount = [BitConverter]::ToUInt32($Image, $countAt)

    function RvaToOffset([long]$Rva) {
        for ($i = 0; $i -lt $sectionCount; $i++) {
            $s = $sectionTable + 40 * $i
            $va = [long][BitConverter]::ToUInt32($Image, $s + 12)
            $raw = [long][BitConverter]::ToUInt32($Image, $s + 16)
            if ($Rva -ge $va -and $Rva -lt $va + $raw) { return [int]($Rva - $va + [BitConverter]::ToUInt32($Image, $s + 20)) }
        }
        throw "RVA $Rva is in no section"
    }
    function DirectoryOffset([int]$Index) {
        if ($Index -ge $dirCount) { return -1 }
        $rva = [BitConverter]::ToUInt32($Image, $countAt + 4 + 8 * $Index)
        if ($rva -eq 0) { return -1 }
        return RvaToOffset $rva
    }
    function DllNameAt([long]$Rva) {
        $start = RvaToOffset $Rva
        $end = [Array]::IndexOf($Image, [byte]0, $start, [Math]::Min(260, $Image.Length - $start))
        if ($end -le $start) { throw "unterminated DLL name" }
        return [System.Text.Encoding]::ASCII.GetString($Image, $start, $end - $start)
    }

    $names = New-Object System.Collections.Generic.List[string]
    # IMAGE_IMPORT_DESCRIPTOR, 20 bytes: the Name RVA at +12; a zero Name ends the table.
    $at = DirectoryOffset 1
    if ($at -ge 0) {
        for (; ; $at += 20) {
            $name = [BitConverter]::ToUInt32($Image, $at + 12)
            if ($name -eq 0) { break }
            $names.Add((DllNameAt $name))
        }
    }
    # IMAGE_DELAYLOAD_DESCRIPTOR, 32 bytes: the DllNameRVA at +4; a zero name ends the table.
    $at = DirectoryOffset 13
    if ($at -ge 0) {
        for (; ; $at += 32) {
            $name = [BitConverter]::ToUInt32($Image, $at + 4)
            if ($name -eq 0) { break }
            $names.Add((DllNameAt $name))
        }
    }
    return $names.ToArray()
}

# Adds one problem per Visual C++ runtime import no package file satisfies, and prints what each binary does import.
# $Entries maps a forward-slash archive path to its zip entry (@{} keys are case-insensitive, as DLL names are).
function Test-RuntimeImports($Entries, $Problems) {
    foreach ($name in @($Entries.Keys | Sort-Object)) {
        if ($name -notmatch '\.(exe|dll)$') { continue }
        $buffer = New-Object System.IO.MemoryStream
        $stream = $Entries[$name].Open()
        try { $stream.CopyTo($buffer) } finally { $stream.Dispose() }
        try {
            $imports = @(Get-PeImports $buffer.ToArray())
        } catch {
            $Problems.Add("${name} is not a readable PE image: $($_.Exception.Message)")
            continue
        }
        Write-Host "verify-package: $name imports: $($imports -join ', ')"
        $slash = $name.LastIndexOf('/')
        $dir = if ($slash -ge 0) { $name.Substring(0, $slash + 1) } else { "" }
        foreach ($dll in $imports) {
            if ($dll -match $VcRuntimeImport -and -not $Entries.ContainsKey($dir + $dll)) {
                $Problems.Add("$name imports $dll, a Visual C++ runtime DLL the package does not ship beside it: it exits 0xC0000135 on a machine without the VC++ redistributable")
            }
        }
    }
}

# Runs every packaged .exe with --version from a fresh extraction of $ArchivePath and adds one problem per binary that
# does not exit 0 with the archive's VERSION string. The kaarne.exe family prints
# "<name> <version> (<commit>, built <UTC>)" (<name> is kaarne; only the second word is read); every other binary
# prints the bare version.
function Test-VersionFlag([string]$ArchivePath, $Problems) {
    if ($PSVersionTable.PSVersion.Major -ge 6 -and -not $IsWindows) {
        Write-Host "verify-package: --version smoke skipped: the packaged .exe files do not run on this host"
        return
    }
    $dir = Join-Path ([System.IO.Path]::GetTempPath()) ("kaarne-verify-" + [System.Guid]::NewGuid().ToString("N"))
    try {
        [System.IO.Compression.ZipFile]::ExtractToDirectory($ArchivePath, $dir)
        $versionFile = Join-Path $dir "VERSION"
        if (-not (Test-Path -LiteralPath $versionFile -PathType Leaf)) { $Problems.Add("VERSION file missing: the --version output has nothing to be compared with"); return }
        $want = (Get-Content -LiteralPath $versionFile -TotalCount 1).Trim()
        foreach ($exe in @(Get-ChildItem -LiteralPath $dir -Filter *.exe -File | Sort-Object Name)) {
            $psi = New-Object System.Diagnostics.ProcessStartInfo
            $psi.FileName = $exe.FullName
            $psi.Arguments = "--version"
            $psi.UseShellExecute = $false
            $psi.RedirectStandardOutput = $true
            $psi.RedirectStandardError = $true
            $psi.RedirectStandardInput = $true
            $psi.CreateNoWindow = $true
            $process = $null
            try {
                $process = [System.Diagnostics.Process]::Start($psi)
                $process.StandardInput.Close()
                $stdoutTask = $process.StandardOutput.ReadToEndAsync()
                $stderrTask = $process.StandardError.ReadToEndAsync()
                if (-not $process.WaitForExit(30000)) {
                    # The process this function started a moment ago, by its own object.
                    try { $process.Kill() } catch { }
                    $Problems.Add("$($exe.Name) --version did not exit within 30 s")
                    continue
                }
                $process.WaitForExit()
                $out = $stdoutTask.Result.Trim()
                $err = $stderrTask.Result.Trim()
                $code = $process.ExitCode
            } catch {
                $Problems.Add("$($exe.Name) --version could not run: $($_.Exception.Message)")
                continue
            } finally {
                if ($null -ne $process) { $process.Dispose() }
            }
            $got = $out
            if ($exe.Name -match '^kaarne\.exe$') { $got = if ($out -match '^\S+ (\S+) \(') { $Matches[1] } else { $out } }
            Write-Host "verify-package: $($exe.Name) --version -> exit $code, '$out'"
            if ($code -ne 0) { $Problems.Add("$($exe.Name) --version exited $code (stdout '$out', stderr '$err'), expected 0") }
            elseif ($got -cne $want) { $Problems.Add("$($exe.Name) --version printed '$out', expected the VERSION file's '$want'") }
        }
    } finally {
        if (Test-Path -LiteralPath $dir) { Remove-Item -LiteralPath $dir -Recurse -Force -ErrorAction SilentlyContinue }
    }
}

if (-not (Test-Path -LiteralPath $Archive -PathType Leaf)) {
    [Console]::Error.WriteLine("verify-package: archive not found: $Archive")
    exit 1
}

$problems = New-Object System.Collections.Generic.List[string]
$zip = [System.IO.Compression.ZipFile]::OpenRead((Resolve-Path -LiteralPath $Archive).Path)
try {
    # Entry names normalised to forward slashes (older Compress-Archive wrote
    # backslashes); directory entries (trailing slash) skipped.
    $entries = @{}
    foreach ($e in $zip.Entries) {
        $name = $e.FullName.Replace('\', '/')
        if ($name.EndsWith('/')) { continue }
        $entries[$name] = $e
    }

    foreach ($req in $Required) {
        if (-not $entries.ContainsKey($req)) { $problems.Add("missing required file: $req") }
    }

    # One name per program. The zip root holds the kaarne programs (kaarne.exe, kaarne-<x>.exe), runtime
    # DLLs, VERSION, MANIFEST.json and INSTALL.md, and nothing else: a program under any other name (an older product name
    # included) fails the archive. hooks/ and the other folders are not the root.
    foreach ($name in @($entries.Keys | Sort-Object)) {
        if ($name -notmatch '/' -and $name -notmatch '^(kaarne(-.*)?\.exe|kaarne-.*|kaarne|.*\.dll|VERSION|MANIFEST\.json|INSTALL\.md)$') { $problems.Add("unexpected file at the package root: $name (every program is kaarne-named; one name per program since N9)") }
    }

    if ($entries.ContainsKey("MANIFEST.json")) {
        $reader = New-Object System.IO.StreamReader($entries["MANIFEST.json"].Open())
        try { $manifestText = $reader.ReadToEnd() } finally { $reader.Dispose() }
        try { $manifest = $manifestText | ConvertFrom-Json } catch { $manifest = $null; $problems.Add("MANIFEST.json is not valid JSON: $($_.Exception.Message)") }

        if ($null -ne $manifest) {
            if (-not $manifest.artifact -or -not $manifest.version -or $null -eq $manifest.files) {
                $problems.Add("MANIFEST.json lacks artifact/version/files")
            } else {
                $listed = @{}
                $sha = [System.Security.Cryptography.SHA256]::Create()
                foreach ($f in @($manifest.files)) {
                    $p = ([string]$f.path).Replace('\', '/')
                    $listed[$p] = $true
                    if (-not $entries.ContainsKey($p)) { $problems.Add("manifest lists $p but the archive does not contain it"); continue }
                    $stream = $entries[$p].Open()
                    try { $actual = ([BitConverter]::ToString($sha.ComputeHash($stream)) -replace '-', '').ToLowerInvariant() } finally { $stream.Dispose() }
                    if ($actual -ne ([string]$f.sha256).ToLowerInvariant()) { $problems.Add("sha256 mismatch for ${p}: manifest $($f.sha256), archive $actual") }
                }
                foreach ($name in $entries.Keys) {
                    if ($name -ne "MANIFEST.json" -and -not $listed.ContainsKey($name)) { $problems.Add("archive file not listed in manifest: $name") }
                }
            }
        }
    }
    Test-RuntimeImports $entries $problems
    $count = $entries.Count
} finally {
    $zip.Dispose()
}
if (-not $SkipVersionSmoke) { Test-VersionFlag (Resolve-Path -LiteralPath $Archive).Path $problems }

if ($problems.Count -gt 0) {
    [Console]::Error.WriteLine("verify-package: FAIL $Archive")
    foreach ($p in $problems) { [Console]::Error.WriteLine("  - $p") }
    exit 1
}
Write-Host "verify-package: PASS $Archive ($count files, $($Required.Count) required present, manifest hashes match, no unshipped VC++ runtime import$(if ($SkipVersionSmoke) { '' } else { ', --version smoke ok' }))"
exit 0
