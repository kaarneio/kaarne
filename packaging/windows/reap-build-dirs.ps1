# SPDX-License-Identifier: AGPL-3.0-or-later
<#
.SYNOPSIS
    Operator-run, no-admin reclaim of stale folders under Kaarne's build root, driven by the
    per-folder manifests (.kaarne-dir.json) and the folder census. Default: -WhatIf (lists, deletes nothing).

.DESCRIPTION
    This is an OPERATOR script: a human runs it from their own
    terminal. An agent never runs it with -Execute (real runs on the real roots are the operator's).

    WHAT IT LOOKS AT. Every top-level folder of the build root and of the worktrees root (where they come
    from: -BuildRoot and -WorktreesRoot below) at the census granularity (t\, tmp\, scratch\, evidence\, each repo slot and
    jobs\<repo>\ are expanded one level; everything else is one entry), plus the database backups dir when
    census.json lists it. It never reads the database. It reads:
      * census.json (<BuildRoot>\census.json, key `folders`, written by the daemon's folder census):
        the entry list with kind / owner / keepUntil / size / newest write / unmanifested + reason. Used when
        it is there, readable, and not older than -MaxCensusAgeMinutes (or -CensusFile names one explicitly).
      * otherwise (an older daemon writes no `folders`; or -Rescan) its own read-only walk of the
        two roots, built to the SAME granularity and the SAME manifest rules, so the listing is complete
        either way. The walk never enters a junction or symlink.
      * each folder's own .kaarne-dir.json is re-read at removal time, never trusted from the listing alone.
      * the protected slugs: parsed AT RUN TIME from the body of is_hardcoded_protected_build_dir_slug in
        src\kaarne\Orchestrator\Worktree.cpp (the function is only declared in Worktree.hpp). No copy of the
        list lives in this script; if the source is not found the script stops (see -SourceRoot).

    WHAT IT PRINTS. EVERY entry, sorted REFUSE, then RECLAIM (in removal order: manifested/expired first,
    unmanifested LAST), then KEEP: action, kind, owner, size, path, and the REASON. Then totals per area, the
    remainder check (root total minus the sum of the listed entries; zero means every byte is accounted for)
    and, for a census-sourced run, the drift per folder (gone or new since the census).

    HOW IT LEARNS "LIVE" WITHOUT THE DATABASE (any hit -> REFUSE, nothing is removed):
      1. Processes. Win32_Process command line and image path, AND each process's real working directory (read
         from its PEB; needs 64-bit PowerShell, otherwise a real run refuses to start). A process whose cwd is
         inside the folder, or whose command line / image names the folder or its owning worktree, keeps it.
         "Live session" = a session's own processes (claude.exe, its shells, its builds) run in its worktree.
      2. Locks. <folder>\.ninja_lock and debug\.cargo-lock / release\.cargo-lock held open (same test the
         daemon's budget uses); and the gate lock <BuildRoot>\.gate-lock\owner.txt: any folder whose name, owner
         session or owning worktree that the text of owner.txt names is refused (held or stale: doubt = keep).
      3. Age. A folder written to less than its retention ago is kept (a running job keeps writing).
      4. The manifest: keepUntil in the future keeps it; the owning worktree (ownerWorkingDir, joined by path,
         never by folder name) still existing keeps a session-build.
    Any doubt (an unreadable subtree, unknown write time, odd characters in the name) = KEEP with a reason.

    RETENTION (every number is a parameter). Manifest keepUntil wins where set.
      session-build  : no process in its owning worktree and idle 24 h (the worktree itself is never touched)
      extra-build    : owner terminal + 24 h (no process, idle 24 h)
      test-scratch   : terminal + 24 h; hard cap 7 days from createdAt (still never with a live reference)
      job-logs       : whole folder when its worktree is gone AND idle 14 d (the daemon keeps 20 logs per worktree)
      job-temp       : no process / gate owner naming the job, and idle 24 h
      scratch        : terminal + 7 d
      legacy         : keepUntil passed and idle 24 h
      evidence       : never
      unmanifested   : listed with the reason, reclaimed LAST, only after the retention
                       its place implies AND at least -UnmanifestedIdleHours (48) idle
      always kept    : protected slugs (and their -suffix siblings), <repo>-main, cargo-target-*, desktop,
                       dot-dirs (.gate-lock), loose files, worktree checkouts, db backups, links

    HOW IT DELETES. Only with -Execute (and not -WhatIf), and only after ShouldProcess (-Confirm asks once per
    -BatchSize folders; -Confirm:$false skips the question). Each folder is re-checked right before removal
    (still there, not a link, manifest unchanged, process snapshot refreshed, nothing written since the
    listing). Junctions/symlinks inside are unlinked first (the link only, never the target), then the folder
    goes with `cmd /c rd /s /q` (which does not follow a junction). Nothing else deletes: the only removal
    code is Remove-ReapFolder, reachable only from the -Execute branch.

.PARAMETER BuildRoot
    The build root itself (not the repo slot under it). Default, as the daemon resolves it: $env:KAARNE_BUILD_ROOT,
    else the `build_root` key of config.json in $env:KAARNE_HOME, with no
    home named in %USERPROFILE%\.kaarne; else %USERPROFILE%\.kaarne\build. The new name only, as the daemon: this is
    a DELETION script and it never picks a folder by guessing. A build or worktrees root under the old home
    (stored data an older binary left) is not a default; to reap it the operator names it with -BuildRoot and
    -WorktreesRoot (dry run first). No path is built in.
.PARAMETER WorktreesRoot
    Same for KAARNE_WORKTREES_ROOT / `worktrees_root` / the leaf `worktrees`: new name only; a
    worktrees folder under the old home is named with -WorktreesRoot, never picked by default.
.PARAMETER Execute
    Really remove the RECLAIM folders. Without it the run is a dry run whatever else is passed.
.PARAMETER CensusFile
    A census.json (with a `folders` key) or a bare folder-census file. Default <BuildRoot>\census.json.
.PARAMETER Rescan
    Ignore census.json and walk the roots.
.PARAMETER SourceRoot
    The repo checkout that holds src\kaarne\Orchestrator\Worktree.cpp (default: this script's repo).
.PARAMETER Keep
    Extra folder names (leaf) to keep on top of the protected slugs.
.PARAMETER JsonOut
    Write the full listing with every decision as JSON.
.PARAMETER ListFile
    Also write the printed listing to this file.
.PARAMETER SelfTest
    Build a scratch root and prove the script (see the README); exit code 0 = all checks passed.

.EXAMPLE
    .\reap-build-dirs.ps1                  # dry run: prints everything, deletes nothing
.EXAMPLE
    .\reap-build-dirs.ps1 -Execute         # real run, asks before each batch
#>
[CmdletBinding(SupportsShouldProcess = $true, ConfirmImpact = 'High')]
param(
    [string]$BuildRoot,
    [string]$WorktreesRoot,
    [switch]$Execute,
    [string]$CensusFile,
    [int]$MaxCensusAgeMinutes = 90,
    [switch]$Rescan,
    [int]$ScanAttempts = 3,
    [string]$SourceRoot,
    [string[]]$Keep = @(),
    [double]$SessionBuildIdleHours = 24,
    [double]$ExtraBuildIdleHours = 24,
    [double]$TestScratchIdleHours = 24,
    [double]$TestScratchCapDays = 7,
    [double]$JobLogsIdleDays = 14,
    [double]$JobTempIdleHours = 24,
    [double]$ScratchIdleDays = 7,
    [double]$UnmanifestedIdleHours = 48,
    [double]$MinIdleHours = 1,
    [int]$BatchSize = 10,
    [int]$Threads = 4,
    [string]$BackupsDir,
    [string]$JsonOut,
    [string]$ListFile,
    [switch]$NoPreUnlink,
    [switch]$SelfTest,
    [string]$SelfTestRoot
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2.0

# ---------------------------------------------------------------------------------------------------
# Native helper: fast read-only walk (never enters a reparse point), the census-granularity scan, a
# process's working directory (PEB), and a lock probe. Compiled once per run (Add-Type).
# ---------------------------------------------------------------------------------------------------
$nativeSource = @'
using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading.Tasks;

namespace KaarneReap
{
    public sealed class WalkResult
    {
        public ulong Bytes; public ulong Files; public ulong Errors; public long Newest; public int Links;
        public List<string> LinkPaths = new List<string>();
    }

    public sealed class ScanEntry
    {
        public string Root = ""; public string Area = ""; public string Name = ""; public string Path = "";
        public bool Dir; public bool Link; public bool HasGit; public bool Vanished;
        public ulong Bytes; public ulong Files; public ulong Errors; public long Newest; public int Links;
        public string ManifestText; public string ManifestProblem = "";
        public string Worktree = ""; public string SiblingOf = "";
    }

    public static class Native
    {
        static readonly DateTime Epoch = new DateTime(1970, 1, 1, 0, 0, 0, DateTimeKind.Utc);
        static readonly string[] OneLevel = new string[] { "t", "tmp", "scratch", "evidence" };

        public static string Long(string p)
        {
            if (p.StartsWith(@"\\?\")) return p;
            if (p.StartsWith(@"\\")) return @"\\?\UNC\" + p.Substring(2);
            return @"\\?\" + p;
        }

        static long Unix(DateTime utc) { return (long)(utc - Epoch).TotalSeconds; }

        public static WalkResult Walk(string path)
        {
            WalkResult r = new WalkResult();
            Stack<string> stack = new Stack<string>();
            stack.Push(path);
            while (stack.Count > 0)
            {
                string dir = stack.Pop();
                try
                {
                    DirectoryInfo di = new DirectoryInfo(Long(dir));
                    foreach (FileSystemInfo fi in di.EnumerateFileSystemInfos())
                    {
                        bool isDir = (fi.Attributes & FileAttributes.Directory) != 0;
                        bool isLink = (fi.Attributes & FileAttributes.ReparsePoint) != 0;
                        if (isDir)
                        {
                            if (isLink) { r.Links++; r.LinkPaths.Add(System.IO.Path.Combine(dir, fi.Name)); }
                            else stack.Push(System.IO.Path.Combine(dir, fi.Name));
                        }
                        else
                        {
                            FileInfo f = fi as FileInfo;
                            if (f != null) { try { r.Bytes += (ulong)f.Length; } catch (Exception) { r.Errors++; } }
                            r.Files++;
                            long t = Unix(fi.LastWriteTimeUtc);
                            if (t > r.Newest) r.Newest = t;
                        }
                    }
                }
                catch (Exception) { r.Errors++; }
            }
            return r;
        }

        public static WalkResult[] WalkMany(string[] paths, int threads)
        {
            WalkResult[] res = new WalkResult[paths.Length];
            ParallelOptions po = new ParallelOptions();
            po.MaxDegreeOfParallelism = threads < 1 ? 1 : threads;
            Parallel.For(0, paths.Length, po, delegate (int i) { res[i] = Walk(paths[i]); });
            return res;
        }

        static bool Exists(string p) { return File.Exists(Long(p)) || Directory.Exists(Long(p)); }

        public static string ReadManifestText(string dir, out string problem)
        {
            problem = "";
            string p = System.IO.Path.Combine(dir, ".kaarne-dir.json");
            try
            {
                FileInfo fi = new FileInfo(Long(p));
                if (!fi.Exists) { problem = "missing"; return null; }
                if ((fi.Attributes & FileAttributes.Directory) != 0 || (fi.Attributes & FileAttributes.ReparsePoint) != 0)
                { problem = "unreadable"; return null; }
                if (fi.Length > 64 * 1024) { problem = "unreadable"; return null; }
                return File.ReadAllText(Long(p), Encoding.UTF8);
            }
            catch (Exception) { problem = "unreadable"; return null; }
        }

        static bool LooksManifested(string text)
        {
            if (text == null) return false;
            return System.Text.RegularExpressions.Regex.IsMatch(text, "\"schema\"\\s*:\\s*1\\b")
                && System.Text.RegularExpressions.Regex.IsMatch(text, "\"kind\"\\s*:\\s*\"");
        }

        sealed class Child { public string Name; public string Path; public bool Dir; public bool Link; public ulong Size; public long Mtime; }

        static List<Child> ListChildren(string dir, ref ulong errors)
        {
            List<Child> list = new List<Child>();
            try
            {
                DirectoryInfo di = new DirectoryInfo(Long(dir));
                foreach (FileSystemInfo fi in di.EnumerateFileSystemInfos())
                {
                    Child c = new Child();
                    c.Name = fi.Name; c.Path = System.IO.Path.Combine(dir, fi.Name);
                    c.Dir = (fi.Attributes & FileAttributes.Directory) != 0;
                    c.Link = (fi.Attributes & FileAttributes.ReparsePoint) != 0;
                    FileInfo f = fi as FileInfo;
                    if (f != null && !c.Dir) { try { c.Size = (ulong)f.Length; } catch (Exception) { errors++; } }
                    c.Mtime = Unix(fi.LastWriteTimeUtc);
                    list.Add(c);
                }
            }
            catch (Exception) { errors++; }
            list.Sort(delegate (Child a, Child b) { return string.CompareOrdinal(a.Name, b.Name); });
            return list;
        }

        static ScanEntry MakeEntry(string root, string area, Child c, bool readManifest)
        {
            ScanEntry e = new ScanEntry();
            e.Root = root; e.Area = area; e.Name = c.Name; e.Path = c.Path; e.Dir = c.Dir; e.Link = c.Link;
            e.Newest = c.Mtime;
            if (c.Link) return e;
            if (!c.Dir) { e.Bytes = c.Size; e.Files = 1; return e; }
            e.HasGit = Exists(System.IO.Path.Combine(c.Path, ".git"));
            if (readManifest)
            {
                string problem;
                e.ManifestText = ReadManifestText(c.Path, out problem);
                e.ManifestProblem = problem;
            }
            return e;
        }

        static string Fold(string s) { return s.ToLowerInvariant(); }

        // Builds the entry list of both roots at the folder census' granularity (sizes filled by FillSizes).
        public static List<ScanEntry> Scan(string buildRoot, string worktreesRoot, string backupsDir)
        {
            List<ScanEntry> entries = new List<ScanEntry>();
            ulong errors = 0;
            Dictionary<string, HashSet<string>> slots = new Dictionary<string, HashSet<string>>();
            if (!string.IsNullOrEmpty(worktreesRoot) && Directory.Exists(Long(worktreesRoot)))
            {
                foreach (Child top in ListChildren(worktreesRoot, ref errors))
                {
                    bool hasGit = top.Dir && !top.Link && Exists(System.IO.Path.Combine(top.Path, ".git"));
                    if (!top.Dir || top.Link || hasGit)
                    {
                        entries.Add(MakeEntry("worktrees", "", top, true));
                        continue;
                    }
                    HashSet<string> names = new HashSet<string>();
                    slots[Fold(top.Name)] = names;
                    List<Child> kids = ListChildren(top.Path, ref errors);
                    if (kids.Count == 0) { entries.Add(MakeEntry("worktrees", "", top, true)); continue; }
                    foreach (Child kid in kids)
                    {
                        ScanEntry e = MakeEntry("worktrees", top.Name, kid, true);
                        if (e.Dir && !e.Link) names.Add(Fold(kid.Name));
                        entries.Add(e);
                    }
                }
            }
            if (!string.IsNullOrEmpty(buildRoot) && Directory.Exists(Long(buildRoot)))
            {
                HashSet<string> none = new HashSet<string>();
                foreach (Child top in ListChildren(buildRoot, ref errors))
                {
                    string folded = Fold(top.Name);
                    bool dirOk = top.Dir && !top.Link;
                    bool expandable = dirOk && top.Name.Length > 0 && top.Name[0] != '.' && !top.Name.StartsWith("cargo-target-")
                        && !HasOwnManifest(top.Path);
                    bool oneLevel = Array.IndexOf(OneLevel, folded) >= 0;
                    bool jobs = folded == "jobs";
                    bool repoSlot = !oneLevel && !jobs && (slots.ContainsKey(folded) || Exists(System.IO.Path.Combine(top.Path, top.Name + "-main")));
                    if (!expandable || (!oneLevel && !jobs && !repoSlot)) { entries.Add(MakeEntry("build", "", top, true)); continue; }
                    HashSet<string> names;
                    if (!slots.TryGetValue(folded, out names)) names = none;
                    List<Child> kids = ListChildren(top.Path, ref errors);
                    if (kids.Count == 0) { entries.Add(MakeEntry("build", "", top, true)); continue; }
                    foreach (Child kid in kids)
                    {
                        if (jobs && kid.Dir && !kid.Link && !HasOwnManifest(kid.Path))
                        {
                            string area = top.Name + "/" + kid.Name;
                            List<Child> leaves = ListChildren(kid.Path, ref errors);
                            if (leaves.Count == 0) entries.Add(MakeEntry("build", top.Name, kid, true));
                            foreach (Child leaf in leaves) entries.Add(MakeEntry("build", area, leaf, true));
                            continue;
                        }
                        ScanEntry e = MakeEntry("build", top.Name, kid, true);
                        if (repoSlot && e.Dir && !e.Link) Pair(e, top.Name, names);
                        entries.Add(e);
                    }
                }
            }
            if (!string.IsNullOrEmpty(backupsDir) && Directory.Exists(Long(backupsDir)))
            {
                foreach (Child c in ListChildren(backupsDir, ref errors)) entries.Add(MakeEntry("backups", "", c, false));
            }
            return entries;
        }

        static bool HasOwnManifest(string dir)
        {
            string problem;
            return LooksManifested(ReadManifestText(dir, out problem));
        }

        static void Pair(ScanEntry e, string slot, HashSet<string> worktreeNames)
        {
            string name = Fold(e.Name);
            string primary = Fold(slot) + "-main";
            if (worktreeNames.Contains(name) || name == primary) { e.Worktree = "paired"; return; }
            string best = "";
            foreach (string w in worktreeNames) Consider(name, w, ref best);
            Consider(name, primary, ref best);
            if (best.Length > 0) { e.Worktree = "sibling"; e.SiblingOf = e.Name.Substring(0, best.Length); return; }
            e.Worktree = "orphan";
        }

        static void Consider(string name, string cand, ref string best)
        {
            if (name.Length > cand.Length + 1 && name.StartsWith(cand, StringComparison.Ordinal) && name[cand.Length] == '-' && cand.Length > best.Length)
                best = cand;
        }

        // Walks every directory entry (not links) and fills size / files / newest / links.
        public static void FillSizes(List<ScanEntry> entries, int threads)
        {
            List<int> idx = new List<int>();
            for (int i = 0; i < entries.Count; i++) if (entries[i].Dir && !entries[i].Link) idx.Add(i);
            string[] paths = new string[idx.Count];
            for (int k = 0; k < idx.Count; k++) paths[k] = entries[idx[k]].Path;
            WalkResult[] res = WalkMany(paths, threads);
            for (int k = 0; k < idx.Count; k++)
            {
                ScanEntry e = entries[idx[k]]; WalkResult w = res[k];
                e.Bytes = w.Bytes; e.Files = w.Files; e.Errors = w.Errors; e.Links = w.Links;
                if (w.Files > 0) e.Newest = w.Newest;
            }
        }

        // ---- a process's working directory (x64 PEB) --------------------------------------------
        [StructLayout(LayoutKind.Sequential)]
        struct PBI { public IntPtr ExitStatus; public IntPtr PebBaseAddress; public IntPtr AffinityMask; public IntPtr BasePriority; public IntPtr UniqueProcessId; public IntPtr InheritedFromUniqueProcessId; }
        [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr OpenProcess(uint access, bool inherit, int pid);
        [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
        [DllImport("kernel32.dll", SetLastError = true)] static extern bool ReadProcessMemory(IntPtr h, IntPtr addr, byte[] buf, IntPtr size, out IntPtr read);
        [DllImport("kernel32.dll", SetLastError = true)] static extern bool IsWow64Process(IntPtr h, out bool wow);
        [DllImport("ntdll.dll")] static extern int NtQueryInformationProcess(IntPtr h, int cls, ref PBI pbi, int len, out int ret);

        public static bool Is64() { return Environment.Is64BitProcess; }

        public static string ProcessCwd(int pid)
        {
            if (!Environment.Is64BitProcess) return null;
            IntPtr h = OpenProcess(0x0400 | 0x0010, false, pid);
            if (h == IntPtr.Zero) return null;
            try
            {
                bool wow;
                if (IsWow64Process(h, out wow) && wow) return null;
                PBI pbi = new PBI(); int ret;
                if (NtQueryInformationProcess(h, 0, ref pbi, Marshal.SizeOf(typeof(PBI)), out ret) != 0) return null;
                byte[] b8 = new byte[8]; IntPtr rd;
                if (!ReadProcessMemory(h, new IntPtr(pbi.PebBaseAddress.ToInt64() + 0x20), b8, new IntPtr(8), out rd)) return null;
                long pp = BitConverter.ToInt64(b8, 0);
                if (pp == 0) return null;
                byte[] hdr = new byte[0x48];
                if (!ReadProcessMemory(h, new IntPtr(pp), hdr, new IntPtr(hdr.Length), out rd)) return null;
                int len = BitConverter.ToUInt16(hdr, 0x38);
                long buf = BitConverter.ToInt64(hdr, 0x40);
                if (len <= 0 || len > 65000 || buf == 0) return null;
                byte[] sb = new byte[len];
                if (!ReadProcessMemory(h, new IntPtr(buf), sb, new IntPtr(len), out rd)) return null;
                return Encoding.Unicode.GetString(sb).TrimEnd('\\');
            }
            catch (Exception) { return null; }
            finally { CloseHandle(h); }
        }

        public static bool IsHeld(string path)
        {
            try
            {
                if (!File.Exists(Long(path))) return false;
                using (FileStream fs = new FileStream(Long(path), FileMode.Open, FileAccess.Read, FileShare.None)) { }
                return false;
            }
            catch (IOException) { return true; }
            catch (UnauthorizedAccessException) { return true; }
            catch (Exception) { return true; }
        }

        public static bool IsReparse(string path)
        {
            try { return (new FileInfo(Long(path)).Attributes & FileAttributes.ReparsePoint) != 0; }
            catch (Exception) { return true; }
        }

        public static string Unlink(string path)
        {
            // Removes ONE junction/symlink entry (never its target). Directory.Delete on a reparse point without
            // recursion removes the link itself.
            try
            {
                FileInfo fi = new FileInfo(Long(path));
                if ((fi.Attributes & FileAttributes.ReparsePoint) == 0) return "not a link";
                if ((fi.Attributes & FileAttributes.Directory) != 0) Directory.Delete(Long(path), false);
                else File.Delete(Long(path));
                return "";
            }
            catch (Exception ex) { return ex.Message; }
        }
    }
}
'@

if (-not ('KaarneReap.Native' -as [type]))
{
    Add-Type -TypeDefinition $nativeSource -Language CSharp
}

# ---------------------------------------------------------------------------------------------------
# Small helpers
# ---------------------------------------------------------------------------------------------------
function Format-Size
{
    param([double]$Bytes)
    if ($Bytes -ge 1GB) { return ('{0,8:N2} GB' -f ($Bytes / 1GB)) }
    if ($Bytes -ge 1MB) { return ('{0,8:N1} MB' -f ($Bytes / 1MB)) }
    if ($Bytes -ge 1KB) { return ('{0,8:N1} KB' -f ($Bytes / 1KB)) }
    return ('{0,8:N0} B ' -f $Bytes)
}

function ConvertTo-Norm
{
    # lower case, forward slashes, no trailing slash, no \\?\ prefix: the comparison key for a path.
    param([string]$Path)
    if (-not $Path) { return '' }
    $p = $Path
    if ($p.StartsWith('\\?\UNC\')) { $p = '\\' + $p.Substring(8) }
    elseif ($p.StartsWith('\\?\')) { $p = $p.Substring(4) }
    $p = $p.Replace('\', '/').ToLowerInvariant()
    while ($p.Length -gt 3 -and $p.EndsWith('/')) { $p = $p.Substring(0, $p.Length - 1) }
    return $p
}

function ConvertTo-WinPath
{
    param([string]$Path)
    if (-not $Path) { return '' }
    $p = $Path.Replace('/', '\')
    if ($p.StartsWith('\\?\')) { $p = $p.Substring(4) }
    return $p
}

function ConvertFrom-ManifestTime
{
    # "YYYY-MM-DDTHH:MM:SSZ" -> unix seconds, or $null
    param($Text)
    if (-not $Text) { return $null }
    $dto = [DateTimeOffset]::MinValue
    if ([DateTimeOffset]::TryParse([string]$Text, [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::AssumeUniversal, [ref]$dto))
    {
        return $dto.ToUnixTimeSeconds()
    }
    return $null
}

# KAARNE_X only: a variable under any older name is not read.
function Get-BrandEnv
{
    param([string]$Name)
    return [Environment]::GetEnvironmentVariable("KAARNE_$Name")
}

# One root, by the daemon's rule (RootsConfig.cpp resolve_root_with_source, root_default_value): the variable, the
# config.json key, the default under the profile directory. -Leaf: 'build' or 'worktrees'.
function Resolve-KaarneRoot
{
    param([string]$Leaf)
    $v = Get-BrandEnv ('{0}_ROOT' -f $Leaf.ToUpperInvariant())
    if ($v) { return $v }
    $ConfigKey = "${Leaf}_root"
    # The new home only, as the daemon (RootsConfig.cpp: roots_config_path, root_default_value). A deletion script does not
    # read the old home's config.json or default to its folders: the operator names an old root with -BuildRoot.
    $kaarneHome = Join-Path $env:USERPROFILE '.kaarne'
    $named = Get-BrandEnv 'HOME'
    foreach ($dir in $(if ($named) { @($named) } else { @($kaarneHome) }))
    {
        $cfgPath = Join-Path $dir 'config.json'
        if (Test-Path -LiteralPath $cfgPath)
        {
            try
            {
                $cfg = Get-Content -Raw -LiteralPath $cfgPath | ConvertFrom-Json
                $prop = $cfg.PSObject.Properties[$ConfigKey]
                if ($prop -and $prop.Value) { return [string]$prop.Value }
            }
            catch { Write-Verbose "reap-build-dirs: could not parse $cfgPath ($($_.Exception.Message))" }
        }
    }
    return Join-Path $kaarneHome $Leaf
}

# ---------------------------------------------------------------------------------------------------
# The protected slugs: parsed at run time from the SAME function the daemon runs.
# ---------------------------------------------------------------------------------------------------
function Get-ProtectedSlugsFromSource
{
    # $Text = the contents of Worktree.cpp. Finds `is_hardcoded_protected_build_dir_slug(const std::string& slug)`
    # followed by `{`, takes the brace-matched body, drops // comments, and returns every string literal in it.
    param([Parameter(Mandatory)] [string]$Text)
    $m = [regex]::Match($Text, 'bool\s+is_hardcoded_protected_build_dir_slug\s*\(\s*const\s+std::string&\s*\w*\s*\)\s*\{')
    if (-not $m.Success) { throw 'is_hardcoded_protected_build_dir_slug definition not found' }
    $start = $m.Index + $m.Length
    $depth = 1
    $i = $start
    while ($i -lt $Text.Length -and $depth -gt 0)
    {
        $c = $Text[$i]
        if ($c -eq '{') { $depth++ } elseif ($c -eq '}') { $depth-- }
        $i++
    }
    if ($depth -ne 0) { throw 'unbalanced braces in is_hardcoded_protected_build_dir_slug' }
    $body = $Text.Substring($start, $i - $start - 1)
    $noComments = [regex]::Replace($body, '//[^\r\n]*', '')
    $slugs = New-Object System.Collections.Generic.List[string]
    foreach ($lit in [regex]::Matches($noComments, '"([^"\r\n]*)"')) { $slugs.Add($lit.Groups[1].Value) }
    if ($slugs.Count -eq 0) { throw 'no string literals found in is_hardcoded_protected_build_dir_slug' }
    return @($slugs | Select-Object -Unique)
}

function Find-WorktreeSource
{
    param([string]$Root)
    $candidates = @()
    if ($Root) { $candidates += $Root }
    if ($PSScriptRoot) { $candidates += (Join-Path $PSScriptRoot '..\..') }
    foreach ($c in $candidates)
    {
        $f = Join-Path $c 'src\kaarne\Orchestrator\Worktree.cpp'
        if (Test-Path -LiteralPath $f) { return (Resolve-Path -LiteralPath $f).Path }
    }
    return $null
}

# ---------------------------------------------------------------------------------------------------
# Self-test (a scratch root the test builds itself; never the real roots)
# ---------------------------------------------------------------------------------------------------
function Get-TreeDump
{
    # name|size|mtime of every entry under $Root, never entering a junction (a junction is listed as 'L').
    param([string]$Root)
    $sb = New-Object System.Text.StringBuilder
    $stack = New-Object System.Collections.Generic.Stack[string]
    $stack.Push($Root)
    while ($stack.Count -gt 0)
    {
        $dir = $stack.Pop()
        foreach ($i in (Get-ChildItem -LiteralPath $dir -Force -ErrorAction SilentlyContinue | Sort-Object Name))
        {
            if ($i.Attributes -band [IO.FileAttributes]::ReparsePoint) { [void]$sb.AppendLine(('{0}|L' -f $i.FullName)); continue }
            # a directory's own mtime is not compared: NTFS refreshes it in the parent's index lazily, on any read
            if ($i.PSIsContainer) { [void]$sb.AppendLine(('{0}|d' -f $i.FullName)); $stack.Push($i.FullName) }
            else { [void]$sb.AppendLine(('{0}|{1}|{2}' -f $i.FullName, $i.Length, $i.LastWriteTimeUtc.Ticks)) }
        }
    }
    return $sb.ToString()
}

function Invoke-ReapSelfTest
{
    $script:stFailed = 0
    $script:stPassed = 0
    function Assert-Check
    {
        param([bool]$Ok, [string]$Name, [string]$Detail = '')
        if ($Ok) { $script:stPassed++; Write-Host ("  PASS  {0}" -f $Name) }
        else { $script:stFailed++; Write-Host ("  FAIL  {0}  {1}" -f $Name, $Detail) }
    }

    $psExe = (Get-Process -Id $PID).Path
    $self = $PSCommandPath
    $base = if ($SelfTestRoot) { $SelfTestRoot } else { Join-Path ([IO.Path]::GetTempPath()) ('kaarne-reap-selftest-' + [guid]::NewGuid().ToString('N').Substring(0, 8)) }
    if ($SelfTestRoot -and ((Split-Path -Leaf $SelfTestRoot) -notlike 'kaarne-reap-selftest*' -or (Test-Path -LiteralPath $SelfTestRoot)))
    {
        # the self-test removes its scratch root at the end: only a fresh folder named kaarne-reap-selftest* is accepted
        Write-Error "reap-build-dirs: -SelfTestRoot must be a NEW folder whose name starts with kaarne-reap-selftest (it is removed afterwards). Nothing was touched."
        exit 2
    }
    $base = [IO.Path]::GetFullPath($base)   # cmd.exe's rd needs backslashes
    Write-Host ("reap-build-dirs self-test: scratch root {0}" -f $base)
    $sleepers = New-Object System.Collections.Generic.List[int]
    try
    {
        # --- 1. protected slugs: from the source, never a copy -------------------------------------
        Write-Host 'section 1: protected slug list'
        $src = Find-WorktreeSource -Root $SourceRoot
        Assert-Check ($null -ne $src) 'Worktree.cpp found' 'pass -SourceRoot'
        if ($src)
        {
            $text = [IO.File]::ReadAllText($src)
            $fromScript = @(Get-ProtectedSlugsFromSource -Text $text)
            # independent extraction: line scan from the array's opening line to its closing `};`
            $lines = [IO.File]::ReadAllLines($src)
            $open = -1
            for ($i = 0; $i -lt $lines.Length; $i++) { if ($lines[$i] -match 'kProtectedSlugs\s*\{') { $open = $i; break } }
            $indep = New-Object System.Collections.Generic.List[string]
            if ($open -ge 0)
            {
                for ($j = $open + 1; $j -lt $lines.Length; $j++)
                {
                    if ($lines[$j] -match '^\s*\};') { break }
                    $code = ($lines[$j] -replace '//.*$', '')
                    foreach ($mm in [regex]::Matches($code, '"([^"]*)"')) { $indep.Add($mm.Groups[1].Value) }
                }
            }
            Assert-Check ($indep.Count -gt 0) 'independent extractor found the kProtectedSlugs initializer'
            $same = (@($fromScript | Sort-Object) -join '|') -eq (@($indep | Sort-Object) -join '|')
            Assert-Check $same 'script list == independent extraction of the source list (drift check)' ("script=[{0}] source=[{1}]" -f ($fromScript -join ','), ($indep -join ','))
            $lastSlug = [regex]::Escape($fromScript[$fromScript.Count - 1])
            $fakeSlug = 'session-' + [guid]::NewGuid().ToString('N').Substring(0, 12)
            $drifted = [regex]::Replace($text, ('("' + $lastSlug + '",)'), ('$1' + "`r`n            """ + $fakeSlug + ""","))
            $fromDrifted = @(Get-ProtectedSlugsFromSource -Text $drifted)
            Assert-Check ($fromDrifted -contains $fakeSlug -and $fromDrifted.Count -eq $fromScript.Count + 1) 'a slug added to a source copy is picked up (no hand copy in the script)'
            $selfText = [IO.File]::ReadAllText($self)
            $stray = @($fromScript | Where-Object { $selfText.Contains($_) })
            Assert-Check ($stray.Count -eq 0) 'no protected slug literal appears in this script' ($stray -join ',')
        }

        # --- 2. fixture ----------------------------------------------------------------------------
        Write-Host 'section 2: fixture'
        $b = Join-Path $base 'b'; $w = Join-Path $base 'w'; $outside = Join-Path $base 'outside'
        foreach ($d in @($b, $w, $outside)) { New-Item -ItemType Directory -Force -Path $d | Out-Null }
        $old = [DateTime]::UtcNow.AddDays(-20)
        $nowIso = [DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ')
        function New-Folder
        {
            param([string]$Rel, [double]$AgeHours = 480, [hashtable]$Manifest = $null, [string]$Root = $b, [switch]$Git, [string]$RawManifest = $null)
            $p = Join-Path $Root $Rel
            New-Item -ItemType Directory -Force -Path $p | Out-Null
            [IO.File]::WriteAllText((Join-Path $p 'payload.bin'), ('x' * 4096))
            if ($Git) { [IO.File]::WriteAllText((Join-Path $p '.git'), 'gitdir: nowhere') }
            if ($Manifest)
            {
                $m = [ordered]@{ schema = 1; kind = 'legacy'; ownerSessionId = $null; ownerWorkingDir = $null; workspace = $null; repo = 'kaarne'
                    taskId = $null; createdAt = $nowIso; keepUntil = $null; label = $null; madeBy = 'daemon' }
                foreach ($k in $Manifest.Keys) { $m[$k] = $Manifest[$k] }
                [IO.File]::WriteAllText((Join-Path $p '.kaarne-dir.json'), ($m | ConvertTo-Json -Compress))
            }
            if ($RawManifest) { [IO.File]::WriteAllText((Join-Path $p '.kaarne-dir.json'), $RawManifest) }
            $stamp = [DateTime]::UtcNow.AddHours(-$AgeHours)
            foreach ($f in (Get-ChildItem -LiteralPath $p -Force -File)) { $f.LastWriteTimeUtc = $stamp }
            (Get-Item -LiteralPath $p -Force).LastWriteTimeUtc = $stamp
            return $p
        }
        function Iso { param([double]$HoursFromNow) return [DateTime]::UtcNow.AddHours($HoursFromNow).ToString('yyyy-MM-ddTHH:mm:ssZ') }

        # worktrees: slot kaarne with one live-ish checkout
        $wtA = New-Folder 'kaarne\session-aaaaaaaaaaaa' -Root $w -Git
        # protected slug taken from the source list
        $prot = if ($src) { @(Get-ProtectedSlugsFromSource -Text ([IO.File]::ReadAllText($src)))[0] } else { 'session-0000protect' }
        $null = New-Folder ('kaarne\' + $prot) -Root $w -Git

        $null = New-Folder 'kaarne\kaarne-main'
        $null = New-Folder 'kaarne\session-aaaaaaaaaaaa'                       # unmanifested, same name as a worktree, no process in it -> reclaim (last)
        $wtLive = New-Folder 'kaarne\session-1111aaaa2222' -Root $w -Git          # a worktree with a live process in it
        $null = New-Folder 'kaarne\session-1111aaaa2222'                       # its build dir -> refuse
        $null = New-Folder 'kaarne\session-ffffffffffff' -AgeHours 5           # young build dir of a worktree
        $null = New-Folder 'kaarne\session-ffffffffffff' -Root $w -Git
        $null = New-Folder 'kaarne\session-9999aaaa8888' -Manifest @{ kind = 'session-build'; ownerWorkingDir = (Join-Path $w 'kaarne\session-ffffffffffff') }   # manifested, worktree present, no process, old -> reclaim
        $junc = New-Folder 'kaarne\session-bbbbbbbbbbbb' -Manifest @{ kind = 'session-build'; ownerWorkingDir = (Join-Path $w 'kaarne\session-bbbbbbbbbbbb') }
        $null = New-Item -ItemType Directory -Force -Path (Join-Path $outside 'precious')
        $null = New-Item -ItemType Directory -Force -Path (Join-Path $outside 'precious2')
        [IO.File]::WriteAllText((Join-Path $outside 'precious\sentinel.txt'), 'must survive')
        [IO.File]::WriteAllText((Join-Path $outside 'precious2\sentinel2.txt'), 'must survive too')
        & cmd.exe /c mklink /J (Join-Path $junc 'linked') (Join-Path $outside 'precious') | Out-Null
        & cmd.exe /c mklink /J (Join-Path $junc 'linked2') (Join-Path $outside 'precious2') | Out-Null
        $null = New-Folder 'kaarne\session-cccccccccccc' -Manifest @{ kind = 'session-build'; ownerWorkingDir = $wtA } -AgeHours 5   # young: keep
        $null = New-Folder ('kaarne\' + $prot)                                  # protected, old
        $null = New-Folder ('kaarne\' + $prot + '-release')                     # protected sibling
        $null = New-Folder 'kaarne\foo-pg'                                      # hand-made orphan -> reclaim last
        $null = New-Folder 'kaarne\session-aaaaaaaaaaaa-release'                # sibling of a worktree, old
        $liveSib = New-Folder 'kaarne\session-aaaaaaaaaaaa-zi'                  # sibling with a live process
        $null = New-Folder 'kaarne\session-dddddddddddd-fresh' -AgeHours 2      # young orphan
        $null = New-Folder 'kaarne\xb-m1' -Manifest @{ kind = 'extra-build'; keepUntil = (Iso -1) }
        $null = New-Folder 'kaarne\xb-m2' -Manifest @{ kind = 'extra-build'; keepUntil = (Iso 48) }
        $null = New-Folder 'kaarne\xb-m3' -Manifest @{ kind = 'extra-build' } -AgeHours 6   # no keepUntil, young
        $null = New-Folder 't\old1'
        $null = New-Folder 't\young1' -AgeHours 3
        $null = New-Folder 't\m1' -Manifest @{ kind = 'test-scratch'; keepUntil = (Iso -5) }
        $null = New-Folder 't\m2' -Manifest @{ kind = 'test-scratch'; keepUntil = (Iso 30) }
        $null = New-Folder 't\m3' -Manifest @{ kind = 'test-scratch'; createdAt = (Iso (-24 * 9)) } -AgeHours 3
        $liveRef = New-Folder 't\m4' -Manifest @{ kind = 'test-scratch'; keepUntil = (Iso -5) }
        $liveCwd = New-Folder 't\m5-cwd' -Manifest @{ kind = 'test-scratch'; keepUntil = (Iso -5) }
        $null = New-Folder 't\bad-manifest' -RawManifest '{ not json'
        $null = New-Folder 'tmp\bj_11111111' -Manifest @{ kind = 'job-temp' } -AgeHours 30
        $null = New-Folder 'tmp\bj_22222222' -Manifest @{ kind = 'job-temp' } -AgeHours 30   # named by the gate owner
        $null = New-Folder 'tmp\bj_33333333' -Manifest @{ kind = 'job-temp' } -AgeHours 5
        $null = New-Folder 'jobs\kaarne\session-dead00000000' -Manifest @{ kind = 'job-logs'; ownerWorkingDir = (Join-Path $w 'kaarne\session-dead00000000') }
        $null = New-Folder 'jobs\kaarne\session-aaaaaaaaaaaa' -Manifest @{ kind = 'job-logs'; ownerWorkingDir = $wtA }
        $null = New-Folder 'jobs\kaarne\session-eeeeeeeeeeee'                                   # unmanifested logs, worktree gone
        $null = New-Folder 'scratch\s1' -Manifest @{ kind = 'scratch' } -AgeHours (24 * 8)
        $null = New-Folder 'scratch\s2' -Manifest @{ kind = 'scratch' } -AgeHours (24 * 3)
        $null = New-Folder 'evidence\e1' -Manifest @{ kind = 'evidence' } -AgeHours (24 * 40)
        $null = New-Folder 'evidence\e2'
        $null = New-Folder 'cargo-target-kaarne'
        $null = New-Folder '.gate-lock'
        $null = New-Folder 'old-top-level'
        [IO.File]::WriteAllText((Join-Path $b 'loose.log'), 'loose')
        & cmd.exe /c mklink /J (Join-Path $b 't\lnk') (Join-Path $outside 'precious') | Out-Null

        # live evidence: a disposable process with its cwd in a folder, one that only names a folder, a gate lock
        $sleep1 = Start-Process -FilePath $psExe -WorkingDirectory $liveSib -PassThru -WindowStyle Hidden -ArgumentList @('-NoProfile', '-Command', 'Start-Sleep -Seconds 900')
        $sleepers.Add($sleep1.Id)
        $sleep2 = Start-Process -FilePath $psExe -WorkingDirectory $liveCwd -PassThru -WindowStyle Hidden -ArgumentList @('-NoProfile', '-Command', 'Start-Sleep -Seconds 900')
        $sleepers.Add($sleep2.Id)
        $sleep3 = Start-Process -FilePath $psExe -PassThru -WindowStyle Hidden -ArgumentList @('-NoProfile', '-Command', ("Start-Sleep -Seconds 900 # {0}" -f $liveRef))
        $sleepers.Add($sleep3.Id)
        $sleep4 = Start-Process -FilePath $psExe -WorkingDirectory $wtLive -PassThru -WindowStyle Hidden -ArgumentList @('-NoProfile', '-Command', 'Start-Sleep -Seconds 900')
        $sleepers.Add($sleep4.Id)
        $staleOwner = "daemon job bj_22222222 session fixture 2026-11-16T00:00:00Z pid=999999"
        [IO.File]::WriteAllText((Join-Path $b '.gate-lock\owner.txt'), $staleOwner)
        Start-Sleep -Seconds 2

        $json1 = Join-Path $base 'whatif.json'
        $json2 = Join-Path $base 'exec.json'
        $json3 = Join-Path $base 'exec2.json'
        $childArgs = @('-BuildRoot', $b, '-WorktreesRoot', $w, '-Rescan', '-MinIdleHours', '1')
        if ($SourceRoot) { $childArgs += @('-SourceRoot', $SourceRoot) }
        function Invoke-Child
        {
            # one child PowerShell per run; -Confirm cannot be given to -File, so the child runs under -Command
            param([string[]]$Extra, [switch]$NoConfirm)
            $all = @($childArgs) + @($Extra)
            $quoted = ($all | ForEach-Object { if ($_ -like '-*') { $_ } else { "'" + $_.Replace("'", "''") + "'" } }) -join ' '
            $cmd = "`$ConfirmPreference = " + $(if ($NoConfirm) { "'None'" } else { "'High'" }) + "; & '" + $self.Replace("'", "''") + "' " + $quoted + "; exit `$LASTEXITCODE"
            $o = & $psExe -NoProfile -ExecutionPolicy Bypass -Command $cmd 2>&1 | Out-String
            return [pscustomobject]@{ Out = $o; Code = $LASTEXITCODE }
        }

        # --- 3. dry run ----------------------------------------------------------------------------
        Write-Host 'section 3: dry run deletes nothing'
        $treeBefore = Get-TreeDump $b
        $treeBeforeOutside = Get-TreeDump $outside
        $treeBeforeW = Get-TreeDump $w
        $c1 = Invoke-Child -Extra @('-JsonOut', $json1)
        $out1 = $c1.Out
        $code1 = $c1.Code
        Set-Content -LiteralPath (Join-Path $base 'whatif.txt') -Value $out1
        Assert-Check ($code1 -eq 0) 'dry run exit code 0' ("exit $code1" + [Environment]::NewLine + $out1)
        $report = $null
        if (Test-Path -LiteralPath $json1) { $report = Get-Content -Raw -LiteralPath $json1 | ConvertFrom-Json }
        Assert-Check ($null -ne $report) 'dry run wrote its JSON listing'
        $byPath = @{}
        if ($report) { foreach ($e in $report.entries) { $byPath[(ConvertTo-Norm $e.path)] = $e } }
        $act = {
            param([string]$Root, [string]$Rel)
            $k = ConvertTo-Norm (Join-Path $Root $Rel)
            if ($byPath.ContainsKey($k)) { return $byPath[$k].action }
            return '(not listed)'
        }
        $expect = [ordered]@{
            'kaarne\kaarne-main' = 'KEEP'; 'kaarne\session-aaaaaaaaaaaa' = 'RECLAIM'; 'kaarne\session-bbbbbbbbbbbb' = 'RECLAIM'
            'kaarne\session-1111aaaa2222' = 'REFUSE'; 'kaarne\session-ffffffffffff' = 'KEEP'; 'kaarne\session-9999aaaa8888' = 'RECLAIM'
            'kaarne\session-cccccccccccc' = 'KEEP'; ('kaarne\' + $prot) = 'KEEP'; ('kaarne\' + $prot + '-release') = 'KEEP'
            'kaarne\foo-pg' = 'RECLAIM'; 'kaarne\session-aaaaaaaaaaaa-release' = 'RECLAIM'; 'kaarne\session-aaaaaaaaaaaa-zi' = 'REFUSE'
            'kaarne\session-dddddddddddd-fresh' = 'KEEP'; 'kaarne\xb-m1' = 'RECLAIM'; 'kaarne\xb-m2' = 'KEEP'; 'kaarne\xb-m3' = 'KEEP'
            't\old1' = 'RECLAIM'; 't\young1' = 'KEEP'; 't\m1' = 'RECLAIM'; 't\m2' = 'KEEP'; 't\m3' = 'RECLAIM'; 't\m4' = 'REFUSE'
            't\m5-cwd' = 'REFUSE'; 't\bad-manifest' = 'RECLAIM'; 't\lnk' = 'KEEP'
            'tmp\bj_11111111' = 'RECLAIM'; 'tmp\bj_22222222' = 'REFUSE'; 'tmp\bj_33333333' = 'KEEP'
            'jobs\kaarne\session-dead00000000' = 'RECLAIM'; 'jobs\kaarne\session-aaaaaaaaaaaa' = 'KEEP'; 'jobs\kaarne\session-eeeeeeeeeeee' = 'RECLAIM'
            'scratch\s1' = 'RECLAIM'; 'scratch\s2' = 'KEEP'; 'evidence\e1' = 'KEEP'; 'evidence\e2' = 'KEEP'
            'cargo-target-kaarne' = 'KEEP'; '.gate-lock' = 'KEEP'; 'old-top-level' = 'RECLAIM'; 'loose.log' = 'KEEP'
        }
        foreach ($rel in $expect.Keys)
        {
            $got = & $act $b $rel
            Assert-Check ($got -eq $expect[$rel]) ("dry run: {0} -> {1}" -f $rel, $expect[$rel]) ("got $got")
        }
        $gotWt = & $act $w ('kaarne\' + $prot)
        Assert-Check ($gotWt -eq 'KEEP') 'dry run: protected worktree checkout kept'
        if ($report)
        {
            Assert-Check ([uint64]$report.totals.remainderBytes -eq 0) 'dry run: remainder is zero' ("remainder=" + $report.totals.remainderBytes)
            $m1 = $byPath[(ConvertTo-Norm (Join-Path $b 'kaarne\foo-pg'))]
            $m2 = $byPath[(ConvertTo-Norm (Join-Path $b 't\old1'))]
            $m3 = $byPath[(ConvertTo-Norm (Join-Path $b 't\m1'))]
            Assert-Check ($m1.group -eq 2 -and $m3.group -eq 1) 'reclaim order: manifested group 1, unmanifested group 2 (last)'
            Assert-Check ($m1.reason -match 'unmanifested' -and $m2.reason -match 'missing') 'unmanifested reason is shown'
            $mj = $byPath[(ConvertTo-Norm $junc)]
            Assert-Check ($mj.links -ge 2) 'junctions inside the folder are counted' ("links=" + $mj.links)
            $mbad = $byPath[(ConvertTo-Norm (Join-Path $b 't\bad-manifest'))]
            Assert-Check ($mbad.reason -match 'corrupt') 'a corrupt manifest reads as unmanifested with reason corrupt' $mbad.reason
        }
        $treeAfter = Get-TreeDump $b
        $diffLine = ''
        if ($treeBefore -ne $treeAfter) { $diffLine = (Compare-Object ($treeBefore -split "`n") ($treeAfter -split "`n") | Select-Object -First 3 | ForEach-Object { $_.SideIndicator + ' ' + $_.InputObject }) -join ' ;; ' }
        Assert-Check ($treeBefore -eq $treeAfter) 'dry run: the build-root tree is unchanged (every name, size and mtime)' $diffLine
        Assert-Check ($treeBeforeW -eq (Get-TreeDump $w)) 'dry run: the worktrees-root tree is unchanged'
        Assert-Check ($treeBeforeOutside -eq (Get-TreeDump $outside)) 'dry run: the junction targets are unchanged'

        # --- 3b. a HELD gate lock: the folder its owner names is refused, nothing else is blanket-refused ---
        Write-Host 'section 3b: gate lock held by a live pid'
        $ownerFile = Join-Path $b '.gate-lock\owner.txt'
        [IO.File]::WriteAllText($ownerFile, ("daemon job bj_22222222 session fixture 2026-11-16T00:00:00Z pid={0}" -f $sleep3.Id))
        $json4 = Join-Path $base 'gate-held.json'
        $out4 = (Invoke-Child -Extra @('-JsonOut', $json4)).Out
        $r4 = $null
        if (Test-Path -LiteralPath $json4) { $r4 = Get-Content -Raw -LiteralPath $json4 | ConvertFrom-Json }
        if ($r4)
        {
            $p4 = @{}
            foreach ($e in $r4.entries) { $p4[(ConvertTo-Norm $e.path)] = $e }
            $g = $p4[(ConvertTo-Norm (Join-Path $b 'tmp\bj_22222222'))]
            Assert-Check ($g.action -eq 'REFUSE' -and $g.reason -match 'gate lock') 'gate held: the job the owner names is refused' ("$($g.action) $($g.reason)")
            $g1 = $p4[(ConvertTo-Norm (Join-Path $b 'tmp\bj_11111111'))]
            Assert-Check ($g1.action -eq 'RECLAIM') 'gate held: an old job temp the owner does not name is still reclaimable' ("$($g1.action) $($g1.reason)")
            Assert-Check ($out4 -match 'gate lock: HELD') 'gate held: the run says the gate lock is held'
        }
        else { Assert-Check $false 'gate-held dry run wrote its JSON' $out4 }
        [IO.File]::WriteAllText($ownerFile, $staleOwner)
        $oldStamp = [DateTime]::UtcNow.AddDays(-20)
        (Get-Item -LiteralPath $ownerFile).LastWriteTimeUtc = $oldStamp
        (Get-Item -LiteralPath (Join-Path $b '.gate-lock')).LastWriteTimeUtc = $oldStamp

        # --- 3c. -Execute together with -WhatIf still deletes nothing ----------------------------------
        Write-Host 'section 3c: -Execute -WhatIf'
        $tree3c = Get-TreeDump $b
        $c3 = Invoke-Child -Extra @('-Execute', '-WhatIf') -NoConfirm
        Assert-Check ($c3.Code -eq 0) '-Execute -WhatIf exit code 0' $c3.Out
        Assert-Check ($tree3c -eq (Get-TreeDump $b)) '-Execute -WhatIf: the build-root tree is unchanged'
        Assert-Check ($c3.Out -match 'DRY RUN') '-Execute -WhatIf reports a dry run'

        # --- 4. real run ---------------------------------------------------------------------------
        Write-Host 'section 4: real run on the scratch root'
        $c2 = Invoke-Child -Extra @('-Execute', '-JsonOut', $json2) -NoConfirm
        $out2 = $c2.Out
        $code2 = $c2.Code
        Set-Content -LiteralPath (Join-Path $base 'exec.txt') -Value $out2
        Set-Content -LiteralPath (Join-Path $base 'tree-before-exec.txt') -Value $treeBefore
        Assert-Check ($code2 -eq 0) 'real run exit code 0' ("exit $code2" + [Environment]::NewLine + $out2)
        foreach ($rel in $expect.Keys)
        {
            $p = Join-Path $b $rel
            $exists = (Test-Path -LiteralPath $p)
            $shouldGo = ($expect[$rel] -eq 'RECLAIM')
            Assert-Check ($exists -ne $shouldGo) ("real run: {0} {1}" -f $rel, $(if ($shouldGo) { 'removed' } else { 'kept' })) ("exists=$exists expected action=" + $expect[$rel])
        }
        Assert-Check (Test-Path -LiteralPath (Join-Path $outside 'precious\sentinel.txt')) 'real run: the junction target outside survives (sentinel.txt)'
        Assert-Check (Test-Path -LiteralPath (Join-Path $w 'kaarne\session-aaaaaaaaaaaa\payload.bin')) 'real run: worktrees root untouched'
        Assert-Check ($out2 -match 'cmd /c rd /s /q') 'real run: removal used cmd /c rd /s /q'
        Assert-Check ($out2 -match 'REFUSED|refused') 'real run: refused folders are reported'
        Assert-Check (-not (Test-Path -LiteralPath $junc)) 'real run: the junction-bearing folder is gone'

        # --- 5. rd alone does not follow a junction (the script unlinks first; prove rd's own behaviour) ---
        Write-Host 'section 5: cmd rd /s /q alone, on a junction-bearing folder'
        $j2 = Join-Path $b 'rd-only'
        New-Item -ItemType Directory -Force -Path $j2 | Out-Null
        [IO.File]::WriteAllText((Join-Path $j2 'f.txt'), 'x')
        & cmd.exe /c mklink /J (Join-Path $j2 'jn') (Join-Path $outside 'precious') | Out-Null
        & cmd.exe /c rd /s /q $j2
        Assert-Check (-not (Test-Path -LiteralPath $j2)) 'rd /s /q removed the folder with a junction inside'
        Assert-Check (Test-Path -LiteralPath (Join-Path $outside 'precious\sentinel.txt')) 'rd /s /q did not follow the junction (sentinel survives)'

        # --- 5b. the script itself, without its unlink-first pass: cmd rd alone is enough ------------
        Write-Host 'section 5b: script with -NoPreUnlink (rd alone removes a junction-bearing folder)'
        $nopre = New-Folder ('kaarne' + [char]92 + 'nopre') -Manifest @{ kind = 'extra-build'; keepUntil = (Iso -5) }
        & cmd.exe /c mklink /J (Join-Path $nopre 'jn') (Join-Path $outside 'precious2') | Out-Null
        $c5 = Invoke-Child -Extra @('-Execute', '-NoPreUnlink') -NoConfirm
        Assert-Check ($c5.Code -eq 0) '-NoPreUnlink run exit code 0' $c5.Out
        Assert-Check (-not (Test-Path -LiteralPath $nopre)) '-NoPreUnlink: the junction-bearing folder is gone'
        Assert-Check (Test-Path -LiteralPath (Join-Path $outside 'precious2\sentinel2.txt')) '-NoPreUnlink: rd did not follow the junction (sentinel2 survives)'
        Set-Content -LiteralPath (Join-Path $base 'exec-nopreunlink.txt') -Value $c5.Out

        # --- 6. second run: idempotent, remaining set unchanged -------------------------------------
        Write-Host 'section 6: second dry run'
        $out3 = (Invoke-Child -Extra @('-JsonOut', $json3)).Out
        $r3 = if (Test-Path -LiteralPath $json3) { Get-Content -Raw -LiteralPath $json3 | ConvertFrom-Json } else { $null }
        Assert-Check ($null -ne $r3 -and [uint64]$r3.totals.remainderBytes -eq 0) 'second dry run: remainder zero'
        if ($r3)
        {
            $left = @($r3.entries | Where-Object { $_.action -eq 'RECLAIM' })
            Assert-Check ($left.Count -eq 0) 'second dry run: nothing left to reclaim' (($left | ForEach-Object { $_.path }) -join ', ')
        }
    }
    finally
    {
        foreach ($sp in $sleepers) { try { Stop-Process -Id $sp -Force -ErrorAction SilentlyContinue } catch { } }
        Start-Sleep -Milliseconds 500
        if (Test-Path -LiteralPath $base)
        {
            # unlink every junction in the scratch tree first, then remove it
            $stack = New-Object System.Collections.Generic.Stack[string]
            $stack.Push($base)
            while ($stack.Count -gt 0)
            {
                foreach ($i in (Get-ChildItem -LiteralPath $stack.Pop() -Force -Directory -ErrorAction SilentlyContinue))
                {
                    if ($i.Attributes -band [IO.FileAttributes]::ReparsePoint) { [void][KaarneReap.Native]::Unlink($i.FullName) } else { $stack.Push($i.FullName) }
                }
            }
            if (-not (Get-BrandEnv 'REAP_SELFTEST_KEEP')) { & cmd.exe /c rd /s /q $base }
        }
    }
    Write-Host ("self-test: {0} passed, {1} failed" -f $script:stPassed, $script:stFailed)
    if ($script:stFailed -gt 0) { exit 1 }
    exit 0
}

if ($SelfTest) { Invoke-ReapSelfTest }

# ---------------------------------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------------------------------
if (-not $BuildRoot) { $BuildRoot = Resolve-KaarneRoot -Leaf 'build' }
if (-not $WorktreesRoot) { $WorktreesRoot = Resolve-KaarneRoot -Leaf 'worktrees' }
$BuildRoot = (ConvertTo-WinPath $BuildRoot).TrimEnd('\')
$WorktreesRoot = (ConvertTo-WinPath $WorktreesRoot).TrimEnd('\')

$realRun = [bool]$Execute -and -not $WhatIfPreference
$mode = if ($realRun) { 'EXECUTE' } else { 'DRY RUN (-WhatIf): nothing is deleted' }
Write-Host ("reap-build-dirs: mode={0}" -f $mode)
Write-Host ("reap-build-dirs: BuildRoot={0}  WorktreesRoot={1}" -f $BuildRoot, $WorktreesRoot)

# ---- the protected slugs, from the source -------------------------------------------------------
$sourceFile = Find-WorktreeSource -Root $SourceRoot
if (-not $sourceFile)
{
    Write-Error "reap-build-dirs: cannot read the protected slug list: src\kaarne\Orchestrator\Worktree.cpp not found (looked in -SourceRoot and the repo this script lives in). Pass -SourceRoot <repo checkout>. Nothing was touched."
    exit 2
}
$protectedSlugs = @(Get-ProtectedSlugsFromSource -Text ([IO.File]::ReadAllText($sourceFile)))
$protectedSet = @{}
foreach ($s in $protectedSlugs) { $protectedSet[$s.ToLowerInvariant()] = $true }
$keepSet = @{}
foreach ($k in $Keep) { $keepSet[$k.ToLowerInvariant()] = $true }
Write-Host ("reap-build-dirs: protected slugs ({0}, parsed from {1}): {2}" -f $protectedSlugs.Count, $sourceFile, ($protectedSlugs -join ', '))

if (-not (Test-Path -LiteralPath $BuildRoot))
{
    Write-Warning "reap-build-dirs: BuildRoot '$BuildRoot' does not exist -- nothing to do."
    exit 0
}
if (-not [KaarneReap.Native]::Is64())
{
    $msg = 'reap-build-dirs: this is a 32-bit PowerShell: process working directories cannot be read.'
    if ($realRun) { Write-Error "$msg A real run needs 64-bit PowerShell. Nothing was touched."; exit 2 }
    Write-Warning "$msg The liveness check is weaker; a real run would refuse to start."
}

$nowUnix = [DateTimeOffset]::UtcNow.ToUnixTimeSeconds()

# ---- the entry list: census.json `folders`, else our own walk -------------------------------------
function ConvertFrom-CensusJson
{
    # -> list of entry objects in the script's own shape, or $null (with a reason)
    param($Folders)
    $list = New-Object System.Collections.Generic.List[object]
    foreach ($c in $Folders.entries)
    {
        $has = { param($o, $n) $null -ne $o.PSObject.Properties[$n] }
        $o = [pscustomobject]@{
            Root = [string]$c.root; Area = [string]$c.area; Name = [string]$c.name; Path = (ConvertTo-WinPath ([string]$c.path))
            Dir = [bool]$c.dir; Link = ((& $has $c 'link') -and [bool]$c.link)
            Bytes = [uint64]$c.bytes; Files = [uint64]$c.files; Errors = $(if (& $has $c 'walkErrors') { [uint64]$c.walkErrors } else { [uint64]0 })
            Newest = [long]$c.newestMtime; Links = -1; HasGit = ([string]$c.kind -eq 'worktree')
            Kind = [string]$c.kind
            Manifested = ((& $has $c 'manifest') -and [string]$c.manifest -eq 'manifested')
            Reason = $(if (& $has $c 'reason') { [string]$c.reason } else { '' })
            ReasonDetail = $(if (& $has $c 'reasonDetail') { [string]$c.reasonDetail } else { '' })
            Manifest = $null
            Worktree = $(if (& $has $c 'worktree') { [string]$c.worktree } else { '' })
            SiblingOf = $(if (& $has $c 'siblingOf') { [string]$c.siblingOf } else { '' })
            ManifestSha = ''
        }
        if ((& $has $c 'owner') -and $null -ne $c.owner)
        {
            $o.Manifest = @{
                kind = [string]$c.kind
                ownerSessionId = $(if ($c.owner.sessionId) { [string]$c.owner.sessionId } else { '' })
                ownerWorkingDir = $(if ($c.owner.workingDir) { [string]$c.owner.workingDir } else { '' })
                repo = $(if ($c.owner.repo) { [string]$c.owner.repo } else { '' })
                taskId = $(if ($c.owner.taskId) { [string]$c.owner.taskId } else { '' })
                createdAt = $(if ((& $has $c 'createdAt') -and $c.createdAt) { [string]$c.createdAt } else { '' })
                keepUntil = $(if ((& $has $c 'keepUntil') -and $c.keepUntil) { [string]$c.keepUntil } else { '' })
                madeBy = $(if ((& $has $c 'madeBy') -and $c.madeBy) { [string]$c.madeBy } else { '' })
                label = $(if ((& $has $c 'label') -and $c.label) { [string]$c.label } else { '' })
            }
        }
        $list.Add($o)
    }
    return , $list
}

function ConvertFrom-ManifestText
{
    # The reader's rules (DirManifest.cpp parse_dir_manifest_impl). Returns @{Ok; Manifest; Reason; Detail}
    param($Text, [string]$Problem)
    if ($null -eq $Text) { return @{ Ok = $false; Reason = $Problem; Detail = $(if ($Problem -eq 'missing') { 'no .kaarne-dir.json' } else { 'cannot read .kaarne-dir.json' }) } }
    $doc = $null
    try { $doc = $Text | ConvertFrom-Json } catch { }
    if ($null -eq $doc -or $doc -isnot [pscustomobject]) { return @{ Ok = $false; Reason = 'corrupt'; Detail = 'not a JSON object' } }
    $p = $doc.PSObject.Properties
    if (-not $p['schema'] -or ($p['schema'].Value -isnot [int] -and $p['schema'].Value -isnot [long] -and $p['schema'].Value -isnot [double])) { return @{ Ok = $false; Reason = 'wrong-schema'; Detail = 'no integer "schema"' } }
    if ([int]$p['schema'].Value -ne 1) { return @{ Ok = $false; Reason = 'wrong-schema'; Detail = ('schema ' + $p['schema'].Value + ', this script reads schema 1') } }
    $kinds = @('session-build', 'extra-build', 'test-scratch', 'job-logs', 'job-temp', 'scratch', 'evidence', 'legacy')
    $madeBys = @('daemon', 'agent-reserve', 'adopted')
    if (-not $p['kind'] -or $p['kind'].Value -isnot [string]) { return @{ Ok = $false; Reason = 'invalid'; Detail = 'no string "kind"' } }
    if ($kinds -notcontains $p['kind'].Value) { return @{ Ok = $false; Reason = 'invalid'; Detail = ('unknown kind "' + $p['kind'].Value + '"') } }
    if (-not $p['madeBy'] -or $p['madeBy'].Value -isnot [string] -or $madeBys -notcontains $p['madeBy'].Value) { return @{ Ok = $false; Reason = 'invalid'; Detail = 'bad "madeBy"' } }
    $timeRx = '^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z$'
    if (-not $p['createdAt'] -or $p['createdAt'].Value -isnot [string] -or $p['createdAt'].Value -notmatch $timeRx) { return @{ Ok = $false; Reason = 'invalid'; Detail = 'no "createdAt" of the form YYYY-MM-DDTHH:MM:SSZ' } }
    $m = @{ kind = $p['kind'].Value; madeBy = $p['madeBy'].Value; createdAt = $p['createdAt'].Value; keepUntil = '' }
    if ($p['keepUntil'] -and $null -ne $p['keepUntil'].Value)
    {
        if ($p['keepUntil'].Value -isnot [string] -or $p['keepUntil'].Value -notmatch $timeRx) { return @{ Ok = $false; Reason = 'invalid'; Detail = '"keepUntil" is neither null nor YYYY-MM-DDTHH:MM:SSZ' } }
        $m.keepUntil = $p['keepUntil'].Value
    }
    foreach ($f in @('ownerSessionId', 'ownerWorkingDir', 'workspace', 'repo', 'taskId', 'label'))
    {
        $m[$f] = ''
        if ($p[$f] -and $null -ne $p[$f].Value)
        {
            if ($p[$f].Value -isnot [string]) { return @{ Ok = $false; Reason = 'invalid'; Detail = ('"' + $f + '" is neither a string nor null') } }
            $m[$f] = $p[$f].Value
        }
    }
    return @{ Ok = $true; Manifest = $m }
}

function Get-ScanEntryObjects
{
    param([string]$Backups)
    $raw = [KaarneReap.Native]::Scan($BuildRoot, $WorktreesRoot, $Backups)
    [KaarneReap.Native]::FillSizes($raw, $Threads)
    $list = New-Object System.Collections.Generic.List[object]
    foreach ($r in $raw)
    {
        $kind = ''
        $manifest = $null
        $manifested = $false
        $reason = ''
        $detail = ''
        if ($r.Root -eq 'backups') { $kind = 'db-backup' }
        elseif ($r.Link) { $kind = 'link' }
        elseif (-not $r.Dir) { $kind = 'file' }
        elseif ($r.HasGit -and $r.Root -eq 'worktrees') { $kind = 'worktree' }
        else
        {
            $parsed = ConvertFrom-ManifestText -Text $r.ManifestText -Problem $r.ManifestProblem
            if ($parsed.Ok) { $manifested = $true; $manifest = $parsed.Manifest; $kind = $parsed.Manifest.kind }
            else { $kind = 'unmanifested'; $reason = $parsed.Reason; $detail = $parsed.Detail }
        }
        $sha = ''
        if ($manifested) { $sha = [string]$r.ManifestText.Length + ':' + [string]$r.ManifestText.GetHashCode() }
        $list.Add([pscustomobject]@{
            Root = $r.Root; Area = $r.Area; Name = $r.Name; Path = $r.Path; Dir = $r.Dir; Link = $r.Link
            Bytes = [uint64]$r.Bytes; Files = [uint64]$r.Files; Errors = [uint64]$r.Errors; Newest = [long]$r.Newest; Links = [int]$r.Links
            HasGit = $r.HasGit; Kind = $kind; Manifested = $manifested; Reason = $reason; ReasonDetail = $detail; Manifest = $manifest
            Worktree = $r.Worktree; SiblingOf = $r.SiblingOf; ManifestSha = $sha
        })
    }
    return , $list
}

$source = ''
$sourceNote = ''
$entries = $null
$censusAt = $null
$censusRoots = $null
if (-not $Rescan)
{
    $cf = $CensusFile
    $explicit = [bool]$CensusFile
    if (-not $cf) { $cf = Join-Path $BuildRoot 'census.json' }
    if (Test-Path -LiteralPath $cf)
    {
        try
        {
            $cj = Get-Content -Raw -LiteralPath $cf | ConvertFrom-Json
            $folders = $null
            if ($null -ne $cj.PSObject.Properties['folders']) { $folders = $cj.folders }
            elseif ($null -ne $cj.PSObject.Properties['schema'] -and $null -ne $cj.PSObject.Properties['entries'] -and $null -ne $cj.PSObject.Properties['roots']) { $folders = $cj }
            if ($null -eq $folders) { $sourceNote = "census file $cf has no 'folders' key (a daemon older than the folder census wrote it)" }
            elseif ([int]$folders.schema -ne 1) { $sourceNote = "census file $cf has folders schema $($folders.schema), this script reads 1" }
            else
            {
                $at = [DateTimeOffset]::Parse([string]$folders.at, [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::AssumeUniversal)
                $ageMin = ([DateTimeOffset]::UtcNow - $at).TotalMinutes
                $rootsOk = $true
                foreach ($r in $folders.roots)
                {
                    if ($r.root -eq 'build' -and (ConvertTo-Norm $r.path) -ne (ConvertTo-Norm $BuildRoot)) { $rootsOk = $false }
                    if ($r.root -eq 'worktrees' -and (ConvertTo-Norm $r.path) -ne (ConvertTo-Norm $WorktreesRoot)) { $rootsOk = $false }
                }
                if (-not $rootsOk) { $sourceNote = "census file $cf describes other roots than -BuildRoot/-WorktreesRoot" }
                elseif (-not $explicit -and $ageMin -gt $MaxCensusAgeMinutes) { $sourceNote = ("census file {0} is {1:N0} min old (> -MaxCensusAgeMinutes {2})" -f $cf, $ageMin, $MaxCensusAgeMinutes) }
                else
                {
                    $entries = ConvertFrom-CensusJson -Folders $folders
                    $source = 'census'
                    $censusAt = $at
                    $censusRoots = $folders.roots
                    $sourceNote = ("census file {0} (written {1:u}, {2:N0} min ago, {3} entries)" -f $cf, $at.UtcDateTime, $ageMin, $entries.Count)
                }
            }
        }
        catch { $sourceNote = "census file $cf unreadable: $($_.Exception.Message)" }
    }
    else { $sourceNote = "no census file at $cf" }
}
else { $sourceNote = '-Rescan' }

$scanStart = [DateTime]::UtcNow
$script:scanRootTotals = $null
if ($null -eq $entries)
{
    $backups = $BackupsDir
    Write-Host ("reap-build-dirs: not using a census ({0}); walking the roots read-only ({1} threads)..." -f $sourceNote, $Threads)
    $best = $null
    for ($attempt = 1; $attempt -le [math]::Max(1, $ScanAttempts); $attempt++)
    {
        $cand = Get-ScanEntryObjects -Backups $backups
        $rootTotals = @{}
        $absRem = [int64]0
        foreach ($rootName in @('build', 'worktrees'))
        {
            $rootPath = if ($rootName -eq 'build') { $BuildRoot } else { $WorktreesRoot }
            if (-not (Test-Path -LiteralPath $rootPath)) { continue }
            $listedSum = [uint64]0
            foreach ($e in $cand) { if ($e.Root -eq $rootName) { $listedSum += [uint64]$e.Bytes } }
            $rt = [uint64][KaarneReap.Native]::Walk($rootPath).Bytes
            $rootTotals[$rootName] = $rt
            $absRem += [math]::Abs([int64]$rt - [int64]$listedSum)
        }
        if ($null -eq $best -or $absRem -lt $best.AbsRem) { $best = @{ Entries = $cand; RootTotals = $rootTotals; AbsRem = $absRem; Attempt = $attempt } }
        if ($absRem -eq 0) { break }
    }
    $entries = $best.Entries
    $script:scanRootTotals = $best.RootTotals
    $source = 'scan'
    $sourceNote = ("own read-only walk, {0} entries, {1:N1} s, attempt {2} of {3} (a folder written while the walk ran makes the remainder non-zero; the best window is kept)" -f $entries.Count, ([DateTime]::UtcNow - $scanStart).TotalSeconds, $best.Attempt, [math]::Max(1, $ScanAttempts))
}
Write-Host ("reap-build-dirs: entry source: {0}: {1}" -f $source, $sourceNote)

# ---- drift (census source only): gone / new since the census --------------------------------------
$drift = New-Object System.Collections.Generic.List[string]
if ($source -eq 'census')
{
    $known = New-Object 'System.Collections.Generic.HashSet[string]'
    $parentReal = @{}
    foreach ($e in $entries)
    {
        if ($e.Root -ne 'backups' -and -not (Test-Path -LiteralPath $e.Path)) { $e | Add-Member -NotePropertyName Gone -NotePropertyValue $true -Force; $drift.Add("gone since census: $($e.Path)") }
        else { $e | Add-Member -NotePropertyName Gone -NotePropertyValue $false -Force }
        [void]$known.Add((ConvertTo-Norm $e.Path))
        if ($e.Root -ne 'backups')
        {
            $par = Split-Path -Parent $e.Path
            $rootN = if ($e.Root -eq 'build') { ConvertTo-Norm $BuildRoot } else { ConvertTo-Norm $WorktreesRoot }
            while ($par)
            {
                $k = ConvertTo-Norm $par
                if ($parentReal.ContainsKey($k)) { break }
                $parentReal[$k] = $par
                if ($k -eq $rootN) { break }
                $par = Split-Path -Parent $par
            }
        }
    }
    foreach ($k in @($parentReal.Keys))
    {
        $real = $parentReal[$k]
        if (-not (Test-Path -LiteralPath $real)) { continue }
        foreach ($child in (Get-ChildItem -LiteralPath $real -Force -ErrorAction SilentlyContinue))
        {
            $ck = ConvertTo-Norm $child.FullName
            if (-not $known.Contains($ck) -and -not $parentReal.ContainsKey($ck)) { $drift.Add("new since census (not classified): $($child.FullName)") }
        }
    }
}
else { foreach ($e in $entries) { $e | Add-Member -NotePropertyName Gone -NotePropertyValue $false -Force } }

# ---- live signals -------------------------------------------------------------------------------
$script:procs = New-Object System.Collections.Generic.List[object]
$script:cwdIndex = @{}
$script:allTextStr = ''
$script:unreadable = 0
$script:gate = [pscustomobject]@{ Held = $false; Text = ''; Pid = 0; Alive = $false; Present = $false }
$script:snapshotAt = [DateTime]::MinValue

function Update-LiveSnapshot
{
    param([int]$MaxAgeSec = 0)
    if ($MaxAgeSec -gt 0 -and ([DateTime]::UtcNow - $script:snapshotAt).TotalSeconds -lt $MaxAgeSec) { return }
    $procsNew = New-Object System.Collections.Generic.List[object]
    $index = @{}
    $text = New-Object System.Text.StringBuilder
    $unread = 0
    foreach ($p in (Get-CimInstance Win32_Process -ErrorAction SilentlyContinue))
    {
        if ($p.ProcessId -eq $PID -or $p.ProcessId -eq 0 -or $p.ProcessId -eq 4) { continue }
        $cwd = [KaarneReap.Native]::ProcessCwd([int]$p.ProcessId)
        if ($null -eq $cwd) { $unread++ }
        $t = ((ConvertTo-Norm ([string]$p.CommandLine)) + ' ' + (ConvertTo-Norm ([string]$p.ExecutablePath)))
        $procsNew.Add([pscustomobject]@{ Pid = [int]$p.ProcessId; Name = [string]$p.Name; Text = $t; Cwd = $(if ($cwd) { ConvertTo-Norm $cwd } else { '' }) })
        [void]$text.Append($t).Append("`n")
        if ($cwd)
        {
            $n = ConvertTo-Norm $cwd
            [void]$text.Append($n).Append("`n")
            $q = $n
            while ($q.Length -gt 3)
            {
                if (-not $index.ContainsKey($q)) { $index[$q] = ('{0} (pid {1})' -f $p.Name, $p.ProcessId) }
                $slash = $q.LastIndexOf('/')
                if ($slash -lt 3) { break }
                $q = $q.Substring(0, $slash)
            }
        }
    }
    $gateNew = [pscustomobject]@{ Held = $false; Text = ''; Pid = 0; Alive = $false; Present = $false }
    $gateDir = Join-Path $BuildRoot '.gate-lock'
    if (Test-Path -LiteralPath $gateDir)
    {
        $ownerFile = Join-Path $gateDir 'owner.txt'
        $gtext = ''
        if (Test-Path -LiteralPath $ownerFile) { try { $gtext = (Get-Content -Raw -LiteralPath $ownerFile) } catch { } }
        $gpid = 0
        $mm = [regex]::Match($gtext, '(?:pid=|winpid\s+)(\d+)')
        if ($mm.Success) { $gpid = [int]$mm.Groups[1].Value }
        $alive = $false
        if ($gpid -gt 0) { $alive = [bool](Get-Process -Id $gpid -ErrorAction SilentlyContinue) }
        # a gate lock dir with no readable owner pid, or with a live owner pid, is HELD (doubt = held)
        $gateNew = [pscustomobject]@{ Held = ($gpid -le 0 -or $alive); Text = $gtext.Trim(); Pid = $gpid; Alive = $alive; Present = $true }
    }
    $script:procs = $procsNew
    $script:cwdIndex = $index
    $script:allTextStr = $text.ToString()
    $script:unreadable = $unread
    $script:gate = $gateNew
    $script:snapshotAt = [DateTime]::UtcNow
}

Update-LiveSnapshot
Write-Host ("reap-build-dirs: live signals: {0} processes seen ({1} without a readable working directory); gate lock: {2}" -f $script:procs.Count, $script:unreadable, $(if ($script:gate.Held) { 'HELD by ' + $script:gate.Text } elseif ($script:gate.Present) { 'present, owner pid not alive: ' + $script:gate.Text } else { 'free' }))

function Find-LiveRef
{
    # $Needles: paths (any slash style). Returns '' or a sentence.
    param([string[]]$Needles)
    foreach ($needle in $Needles)
    {
        if (-not $needle) { continue }
        $n = ConvertTo-Norm $needle
        if ($n.Length -lt 6) { continue }
        if ($script:cwdIndex.ContainsKey($n)) { return ('process {0} has its working directory in {1}' -f $script:cwdIndex[$n], $needle) }
        $hay = $script:allTextStr
        $from = 0
        while ($from -lt $hay.Length)
        {
            $ix = $hay.IndexOf($n, $from, [StringComparison]::Ordinal)
            if ($ix -lt 0) { break }
            $end = $ix + $n.Length
            $next = if ($end -lt $hay.Length) { $hay[$end] } else { "`n" }
            if (-not ([char]::IsLetterOrDigit($next) -or $next -eq '_' -or $next -eq '.' -or $next -eq '-'))
            {
                foreach ($pr in $script:procs) { if ($pr.Text.Contains($n) -or ($pr.Cwd -and $pr.Cwd.Contains($n))) { return ('process {0} (pid {1}) names {2}' -f $pr.Name, $pr.Pid, $needle) } }
                return ('a process names {0}' -f $needle)
            }
            $from = $ix + 1
        }
    }
    return ''
}

# ---- classification -----------------------------------------------------------------------------
function New-Decision
{
    param([string]$Action, [string]$Reason, [int]$Group = 0)
    return [pscustomobject]@{ Action = $Action; Reason = $Reason; Group = $Group }
}

function Format-Hours
{
    param([double]$Hours)
    if ($Hours -ge 48) { return ('{0:N1} d' -f ($Hours / 24)) }
    return ('{0:N1} h' -f $Hours)
}

$safeNameRx = '^[\p{L}\p{N}_.\- +@#()\[\]]+$'

function Get-Decision
{
    param($E)

    $nameKey = $E.Name.ToLowerInvariant()
    $ownerDir = ''
    if ($E.Manifest -and $E.Manifest.ownerWorkingDir) { $ownerDir = ConvertTo-WinPath $E.Manifest.ownerWorkingDir }

    # protected slugs (same list the daemon uses) and their -suffix siblings; also the owning worktree / sibling_of
    $leaves = @($nameKey)
    if ($E.SiblingOf) { $leaves += $E.SiblingOf.ToLowerInvariant() }
    if ($ownerDir) { $leaves += (Split-Path -Leaf $ownerDir).ToLowerInvariant() }
    foreach ($leaf in $leaves)
    {
        foreach ($slug in $protectedSet.Keys)
        {
            if ($leaf -eq $slug -or $leaf.StartsWith($slug + '-')) { return (New-Decision 'KEEP' ("protected slug $slug (owner keep-list, same list as is_hardcoded_protected_build_dir_slug)")) }
        }
    }
    if ($keepSet.ContainsKey($nameKey)) { return (New-Decision 'KEEP' 'named in -Keep') }
    if ($E.Gone) { return (New-Decision 'KEEP' 'gone since the census was written (nothing to do)') }

    if ($E.Kind -eq 'worktree') { return (New-Decision 'KEEP' 'worktree checkout: never reclaimed by this script (the daemon reaps worktrees by session state; this script only reclaims build-root output)') }
    if ($E.Kind -eq 'db-backup') { return (New-Decision 'KEEP' 'database backup: never reclaimed by this script') }
    if ($E.Link) { return (New-Decision 'KEEP' 'junction/symlink: never followed, never removed by this script') }
    if (-not $E.Dir) { return (New-Decision 'KEEP' 'loose file: this script reclaims folders only') }
    if ($E.Root -ne 'build') { return (New-Decision 'KEEP' 'not under the build root: this script reclaims build-root folders only') }
    if ($E.Kind -eq 'evidence' -or $E.Area -eq 'evidence' -or ($E.Area -eq '' -and $nameKey -eq 'evidence')) { return (New-Decision 'KEEP' 'evidence is never reclaimed') }
    if ($E.Area -eq '' -and ($nameKey.StartsWith('.') -or $nameKey.StartsWith('cargo-target-') -or $nameKey -eq 'desktop'))
    { return (New-Decision 'KEEP' 'daemon-owned shared output (dot-dir / cargo target / desktop build): not reclaimed here') }
    if ($nameKey -eq ($E.Area.ToLowerInvariant() + '-main')) { return (New-Decision 'KEEP' 'primary checkout build dir (<repo>-main): exempt') }
    if ($E.Name -notmatch $safeNameRx) { return (New-Decision 'KEEP' 'name has characters this script will not hand to cmd.exe: remove by hand if wanted') }
    if ($E.Errors -gt 0) { return (New-Decision 'KEEP' ("{0} entries could not be read while sizing: size and age are unreliable (doubt = keep)" -f $E.Errors)) }
    if ($E.Newest -le 0) { return (New-Decision 'KEEP' 'no write time could be read (doubt = keep)') }

    $idleH = ($nowUnix - $E.Newest) / 3600.0
    $idle = Format-Hours $idleH

    # ---- live evidence: any hit REFUSES the folder --------------------------------------------------
    $needles = @($E.Path)
    $ownerAlive = $false
    if ($ownerDir) { $needles += $ownerDir; $ownerAlive = (Test-Path -LiteralPath $ownerDir) }
    $slot = $E.Area
    if ($E.Area -like 'jobs/*') { $slot = $E.Area.Substring(5) }
    $pairedWorktree = ''
    if ($E.Worktree -eq 'paired') { $pairedWorktree = Join-Path (Join-Path $WorktreesRoot $E.Area) $E.Name }
    elseif ($E.Worktree -eq 'sibling' -and $E.SiblingOf) { $pairedWorktree = Join-Path (Join-Path $WorktreesRoot $E.Area) $E.SiblingOf }
    elseif ($E.Area -like 'jobs/*') { $pairedWorktree = Join-Path (Join-Path $WorktreesRoot $slot) $E.Name }
    if ($pairedWorktree) { $needles += $pairedWorktree }
    $liveRef = Find-LiveRef -Needles $needles
    if ($liveRef) { return (New-Decision 'REFUSE' ("LIVE: $liveRef")) }
    foreach ($lock in @('.ninja_lock', 'debug\.cargo-lock', 'release\.cargo-lock'))
    {
        if ([KaarneReap.Native]::IsHeld((Join-Path $E.Path $lock))) { return (New-Decision 'REFUSE' ("LIVE: lock file $lock is held open")) }
    }
    if ($script:gate.Present)
    {
        $gt = $script:gate.Text.ToLowerInvariant()
        $tokens = @($nameKey)
        if ($E.Manifest -and $E.Manifest.ownerSessionId) { $tokens += $E.Manifest.ownerSessionId.ToLowerInvariant() }
        if ($ownerDir) { $tokens += (Split-Path -Leaf $ownerDir).ToLowerInvariant() }
        foreach ($t in $tokens) { if ($t.Length -ge 6 -and $gt.Contains($t)) { return (New-Decision 'REFUSE' ("LIVE: the gate lock owner names it ($($script:gate.Text))")) } }
    }

    $group = if ($E.Manifested) { 1 } else { 2 }
    $minIdle = $MinIdleHours
    if ($idleH -lt $minIdle) { return (New-Decision 'KEEP' ("written {0} ago (< {1} h): too young" -f $idle, $minIdle)) }

    # ---- manifest keepUntil ----------------------------------------------------------------------
    $keepUntilUnix = $null
    $createdUnix = $null
    $keepUntilText = ''
    if ($E.Manifest)
    {
        $keepUntilText = [string]$E.Manifest.keepUntil
        $keepUntilUnix = ConvertFrom-ManifestTime $keepUntilText
        $createdUnix = ConvertFrom-ManifestTime ([string]$E.Manifest.createdAt)
        if ($null -ne $keepUntilUnix -and $keepUntilUnix -gt $nowUnix) { return (New-Decision 'KEEP' ("manifest keepUntil {0} not reached yet" -f $keepUntilText)) }
    }
    $expired = ($null -ne $keepUntilUnix)   # keepUntil is set and passed

    if ($E.Manifested)
    {
        switch ($E.Kind)
        {
            'session-build'
            {
                if (-not $ownerDir) { return (New-Decision 'KEEP' 'session-build manifest names no owner working dir (doubt = keep)') }
                $wtState = if ($ownerAlive) { 'owner worktree still exists (a resumable session keeps its worktree; only build output goes) but no process is in it' } else { 'owner worktree is gone' }
                if ($expired -or $idleH -ge $SessionBuildIdleHours) { return (New-Decision 'RECLAIM' ("session-build: $wtState; idle $idle >= $SessionBuildIdleHours h; no live process or lock") $group) }
                return (New-Decision 'KEEP' ("session-build idle only $idle (< $SessionBuildIdleHours h); $wtState"))
            }
            'extra-build'
            {
                if ($expired) { return (New-Decision 'RECLAIM' ("extra-build past its manifest keepUntil $keepUntilText; idle $idle; no live process or lock") $group) }
                if ($idleH -ge $ExtraBuildIdleHours) { return (New-Decision 'RECLAIM' ("extra-build: owner session has no process, idle $idle >= $ExtraBuildIdleHours h; no live lock") $group) }
                return (New-Decision 'KEEP' ("extra-build idle only $idle (< $ExtraBuildIdleHours h after its owner went quiet)"))
            }
            'test-scratch'
            {
                if ($expired) { return (New-Decision 'RECLAIM' ("test-scratch past its manifest keepUntil $keepUntilText; idle $idle; no live process or lock") $group) }
                if ($null -ne $createdUnix -and (($nowUnix - $createdUnix) / 86400.0) -ge $TestScratchCapDays) { return (New-Decision 'RECLAIM' ("test-scratch past its hard cap ({0:N1} d since createdAt >= {1} d); no live process or lock" -f (($nowUnix - $createdUnix) / 86400.0), $TestScratchCapDays) $group) }
                if ($idleH -ge $TestScratchIdleHours) { return (New-Decision 'RECLAIM' ("test-scratch: owner has no process, idle $idle >= $TestScratchIdleHours h; no live lock") $group) }
                return (New-Decision 'KEEP' ("test-scratch idle only $idle (< $TestScratchIdleHours h)"))
            }
            'job-logs'
            {
                if ($ownerAlive) { return (New-Decision 'KEEP' 'job logs of an existing worktree (the daemon keeps the newest 20)') }
                $wtPath = if ($ownerDir) { $ownerDir } else { Join-Path (Join-Path $WorktreesRoot $slot) $E.Name }
                if (Test-Path -LiteralPath $wtPath) { return (New-Decision 'KEEP' 'job logs of an existing worktree (the daemon keeps the newest 20)') }
                if ($idleH -ge ($JobLogsIdleDays * 24)) { return (New-Decision 'RECLAIM' ("job logs whose worktree is gone; idle $idle >= $JobLogsIdleDays d") $group) }
                return (New-Decision 'KEEP' ("job logs whose worktree is gone, idle only $idle (< $JobLogsIdleDays d)"))
            }
            'job-temp'
            {
                if ($expired -or $idleH -ge $JobTempIdleHours) { return (New-Decision 'RECLAIM' ("job temp: no process or gate owner names it; idle $idle >= $JobTempIdleHours h") $group) }
                return (New-Decision 'KEEP' ("job temp idle only $idle (< $JobTempIdleHours h)"))
            }
            'scratch'
            {
                if ($expired -or $idleH -ge ($ScratchIdleDays * 24)) { return (New-Decision 'RECLAIM' ("scratch: owner has no process, idle $idle >= $ScratchIdleDays d") $group) }
                return (New-Decision 'KEEP' ("scratch idle only $idle (< $ScratchIdleDays d)"))
            }
            'evidence' { return (New-Decision 'KEEP' 'evidence is never reclaimed') }
            'legacy'
            {
                if ($expired -and $idleH -ge 24) { return (New-Decision 'RECLAIM' ("adopted legacy folder past its keepUntil $keepUntilText; idle $idle") $group) }
                return (New-Decision 'KEEP' 'adopted legacy folder without an expired keepUntil')
            }
        }
        return (New-Decision 'KEEP' ("manifest kind {0} has no rule here (doubt = keep)" -f $E.Kind))
    }

    # ---- unmanifested: listed with the reason, reclaimed LAST ------------------
    $why = ('unmanifested ({0}{1})' -f $E.Reason, $(if ($E.ReasonDetail) { ': ' + $E.ReasonDetail } else { '' }))
    $ruleHours = 24.0
    $ruleName = 'built or scratch folder'
    if ($E.Worktree -eq 'paired') { $ruleHours = $SessionBuildIdleHours; $ruleName = 'build dir of an existing worktree (a resumable session keeps its worktree; only build output goes), no process in the worktree' }
    if ($E.Area -like 'jobs/*')
    {
        $wtPath = Join-Path (Join-Path $WorktreesRoot $slot) $E.Name
        if (Test-Path -LiteralPath $wtPath) { return (New-Decision 'KEEP' ("$why; job logs of an existing worktree")) }
        $ruleHours = $JobLogsIdleDays * 24; $ruleName = 'job logs, worktree gone'
    }
    elseif ($E.Area -eq 'scratch') { $ruleHours = $ScratchIdleDays * 24; $ruleName = 'scratch install' }
    elseif ($E.Area -eq 'tmp') { $ruleHours = $JobTempIdleHours; $ruleName = 'job temp' }
    elseif ($E.Area -eq 't') { $ruleHours = $TestScratchIdleHours; $ruleName = 'test scratch' }
    elseif ($E.Worktree -eq 'sibling') { $ruleHours = $ExtraBuildIdleHours; $ruleName = ('sibling build of worktree ' + $E.SiblingOf) }
    elseif ($E.Worktree -eq 'orphan') { $ruleHours = $SessionBuildIdleHours; $ruleName = 'build dir with no worktree' }
    $need = [math]::Max($ruleHours, $UnmanifestedIdleHours)
    if ($idleH -ge $need) { return (New-Decision 'RECLAIM' ("$why; $ruleName; idle $idle >= $(Format-Hours $need); no live process or lock; reclaimed last") 2) }
    return (New-Decision 'KEEP' ("$why; $ruleName; idle only $idle (< $(Format-Hours $need))"))
}

$decided = New-Object System.Collections.Generic.List[object]
foreach ($e in $entries)
{
    $d = Get-Decision -E $e
    $decided.Add([pscustomobject]@{ Entry = $e; Decision = $d })
}

# ---- listing ------------------------------------------------------------------------------------
$actionRank = @{ 'REFUSE' = 0; 'RECLAIM' = 1; 'KEEP' = 2 }
$ordered = @($decided | Sort-Object @{ Expression = { $actionRank[$_.Decision.Action] } }, @{ Expression = { $_.Decision.Group } }, @{ Expression = { -[double]$_.Entry.Bytes } }, @{ Expression = { $_.Entry.Path } })

function Get-OwnerText
{
    param($E)
    if ($E.Manifest)
    {
        $o = @()
        if ($E.Manifest.ownerSessionId) { $o += $E.Manifest.ownerSessionId.Substring(0, [math]::Min(8, $E.Manifest.ownerSessionId.Length)) }
        if ($E.Manifest.ownerWorkingDir) { $o += (Split-Path -Leaf (ConvertTo-WinPath $E.Manifest.ownerWorkingDir)) }
        if ($o.Count -eq 0) { return 'manifest(no owner)' }
        return ($o -join '/')
    }
    if ($E.Worktree -eq 'paired') { return ('worktree ' + $E.Name) }
    if ($E.Worktree -eq 'sibling') { return ('worktree ' + $E.SiblingOf) }
    if ($E.Kind -eq 'worktree') { return 'checkout' }
    return '-'
}

$sbOut = New-Object System.Text.StringBuilder
function Add-Line { param([string]$Text) [void]$sbOut.AppendLine($Text) }

Add-Line ''
Add-Line ('{0,-7} {1,-13} {2,-26} {3,11}  {4}' -f 'ACTION', 'KIND', 'OWNER', 'SIZE', 'PATH  --  REASON')
$orderNo = 0
foreach ($row in $ordered)
{
    $e = $row.Entry
    $d = $row.Decision
    $tag = $d.Action
    if ($d.Action -eq 'RECLAIM') { $orderNo++; $tag = 'RECLAIM' }
    $ownerText = Get-OwnerText $e
    if ($ownerText.Length -gt 26) { $ownerText = $ownerText.Substring(0, 26) }
    $junc = if ($e.Links -gt 0) { (' [{0} junction(s) inside]' -f $e.Links) } else { '' }
    $ord = if ($d.Action -eq 'RECLAIM') { (' [order {0}, group {1}]' -f $orderNo, $d.Group) } else { '' }
    Add-Line ('{0,-7} {1,-13} {2,-26} {3,11}  {4}  --  {5}{6}{7}' -f $tag, $e.Kind, $ownerText, (Format-Size $e.Bytes).Trim(), $e.Path, $d.Reason, $junc, $ord)
}
Add-Line ''

# ---- totals, remainder ---------------------------------------------------------------------------
$sumAll = [uint64]0
foreach ($e in $entries) { $sumAll += [uint64]$e.Bytes }
$byAction = @{ 'REFUSE' = @(0, [uint64]0); 'RECLAIM' = @(0, [uint64]0); 'KEEP' = @(0, [uint64]0) }
$byArea = @{}
foreach ($row in $decided)
{
    $e = $row.Entry; $a = $row.Decision.Action
    $byAction[$a][0] = $byAction[$a][0] + 1
    $byAction[$a][1] = $byAction[$a][1] + [uint64]$e.Bytes
    $areaKey = ('{0}:{1}' -f $e.Root, $e.Area)
    if (-not $byArea.ContainsKey($areaKey)) { $byArea[$areaKey] = @{ n = 0; bytes = [uint64]0; reclaim = [uint64]0; refuse = [uint64]0; keep = [uint64]0 } }
    $byArea[$areaKey].n++
    $byArea[$areaKey].bytes += [uint64]$e.Bytes
    if ($a -eq 'RECLAIM') { $byArea[$areaKey].reclaim += [uint64]$e.Bytes } elseif ($a -eq 'REFUSE') { $byArea[$areaKey].refuse += [uint64]$e.Bytes } else { $byArea[$areaKey].keep += [uint64]$e.Bytes }
}
Add-Line 'per area (root:area)                              entries         total       reclaim        refuse          keep'
foreach ($k in ($byArea.Keys | Sort-Object))
{
    $v = $byArea[$k]
    Add-Line ('{0,-44} {1,8} {2,13} {3,13} {4,13} {5,13}' -f $k, $v.n, (Format-Size $v.bytes).Trim(), (Format-Size $v.reclaim).Trim(), (Format-Size $v.refuse).Trim(), (Format-Size $v.keep).Trim())
}
Add-Line ''
Add-Line ('totals: {0} entries, {1}   RECLAIM {2} ({3})   REFUSE {4} ({5})   KEEP {6} ({7})' -f $entries.Count, (Format-Size $sumAll).Trim(),
    $byAction['RECLAIM'][0], (Format-Size $byAction['RECLAIM'][1]).Trim(), $byAction['REFUSE'][0], (Format-Size $byAction['REFUSE'][1]).Trim(), $byAction['KEEP'][0], (Format-Size $byAction['KEEP'][1]).Trim())

# remainder: root total (independent whole-root walk, or the census' own root total) minus the listed sum
$remainders = @{}
$remainderTotal = [int64]0
foreach ($rootName in @('build', 'worktrees'))
{
    $rootPath = if ($rootName -eq 'build') { $BuildRoot } else { $WorktreesRoot }
    if (-not (Test-Path -LiteralPath $rootPath)) { continue }
    $listed = [uint64]0
    foreach ($e in $entries) { if ($e.Root -eq $rootName) { $listed += [uint64]$e.Bytes } }
    $rootTotal = $null
    $how = ''
    if ($source -eq 'census' -and $censusRoots)
    {
        foreach ($r in $censusRoots) { if ($r.root -eq $rootName) { $rootTotal = [uint64]$r.bytes; $how = 'census root total' } }
    }
    if ($null -eq $rootTotal -and $null -ne $script:scanRootTotals -and $script:scanRootTotals.ContainsKey($rootName))
    {
        $rootTotal = [uint64]$script:scanRootTotals[$rootName]
        $how = 'independent whole-root walk'
    }
    if ($null -eq $rootTotal)
    {
        $w = [KaarneReap.Native]::Walk($rootPath)
        $rootTotal = [uint64]$w.Bytes
        $how = 'independent whole-root walk'
    }
    $rem = [int64]$rootTotal - [int64]$listed
    $remainders[$rootName] = $rem
    $remainderTotal += [math]::Abs($rem)
    Add-Line ('remainder {0,-10}: {1} = {2:N0} B ({3}) - {4:N0} B (sum of listed entries)' -f $rootName, $rem, [double]$rootTotal, $how, [double]$listed)
}
if ($remainderTotal -eq 0) { Add-Line 'remainder: ZERO -- every byte under both roots is in an entry above' }
else { Add-Line ('remainder: NOT ZERO ({0:N0} B): folders written or removed while this ran, or an unlisted child; see drift below' -f [double]$remainderTotal) }
if ($drift.Count -gt 0)
{
    Add-Line ''
    Add-Line ("drift versus the census ({0}):" -f $drift.Count)
    foreach ($d in ($drift | Select-Object -First 200)) { Add-Line ("  " + $d) }
    if ($drift.Count -gt 200) { Add-Line ("  ... and {0} more" -f ($drift.Count - 200)) }
}
Add-Line ''
Add-Line 'ownership: REFUSE = a live process/lock/gate owner references the folder (never removed); RECLAIM = removed only with -Execute, in the order shown (manifested/expired first, unmanifested LAST).'

$listing = $sbOut.ToString()
Write-Host $listing
if ($ListFile) { Set-Content -LiteralPath $ListFile -Value $listing -Encoding UTF8 }
if ($JsonOut)
{
    $jsonEntries = foreach ($row in $decided)
    {
        $e = $row.Entry
        [ordered]@{
            action = $row.Decision.Action; reason = $row.Decision.Reason; group = $row.Decision.Group
            root = $e.Root; area = $e.Area; name = $e.Name; path = $e.Path; kind = $e.Kind; bytes = $e.Bytes; files = $e.Files
            newestMtime = $e.Newest; links = $e.Links; owner = (Get-OwnerText $e); manifested = $e.Manifested; unmanifestedReason = $e.Reason
        }
    }
    $doc = [ordered]@{
        at = ([DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ')); mode = $mode; source = $source; sourceNote = $sourceNote
        buildRoot = $BuildRoot; worktreesRoot = $WorktreesRoot; protectedSlugs = $protectedSlugs
        totals = [ordered]@{ entries = $entries.Count; bytes = $sumAll; remainderBytes = $remainderTotal; remainderByRoot = $remainders
            reclaimBytes = $byAction['RECLAIM'][1]; reclaimEntries = $byAction['RECLAIM'][0]; refuseEntries = $byAction['REFUSE'][0]; keepEntries = $byAction['KEEP'][0] }
        drift = @($drift)
        entries = @($jsonEntries)
    }
    ($doc | ConvertTo-Json -Depth 6) | Set-Content -LiteralPath $JsonOut -Encoding UTF8
}

# ---------------------------------------------------------------------------------------------------
# Removal: the ONLY code that deletes anything. Reached only from the -Execute branch below.
# ---------------------------------------------------------------------------------------------------
$script:removeCalls = 0

function Remove-ReapFolder
{
    param([Parameter(Mandatory)] $Row)
    # defence in depth: this function can only run in a real run, whoever calls it
    if (-not $realRun) { throw 'Remove-ReapFolder called outside a real run (-Execute without -WhatIf): refusing' }
    $script:removeCalls++
    $e = $Row.Entry
    $path = $e.Path
    $res = [pscustomobject]@{ Removed = $false; Freed = [uint64]0; Note = ''; Links = 0 }

    # containment: strictly inside the build root, at the census depth for its area, never the root itself
    $rootN = ConvertTo-Norm $BuildRoot
    $pathN = ConvertTo-Norm $path
    if (-not $pathN.StartsWith($rootN + '/')) { $res.Note = 'REFUSED: path is not inside the build root'; return $res }
    $rel = $pathN.Substring($rootN.Length + 1)
    $depth = ($rel -split '/').Count
    $expectedDepth = if ($e.Area -eq '') { 1 } else { (($e.Area -split '/').Count + 1) }
    if ($depth -ne $expectedDepth) { $res.Note = "REFUSED: path depth $depth does not match its area ($($e.Area))"; return $res }
    if ($rel -eq 'evidence' -or $rel.StartsWith('evidence/')) { $res.Note = 'REFUSED: evidence is never removed'; return $res }
    if (-not (Test-Path -LiteralPath $path)) { $res.Note = 'already gone'; return $res }
    if ([KaarneReap.Native]::IsReparse($path)) { $res.Note = 'REFUSED: it is a junction/symlink now'; return $res }

    # re-read the manifest; the decision must be the same
    Update-LiveSnapshot -MaxAgeSec 20
    $fresh = Get-ScanEntryObjectsFor -Path $path -Template $e
    if ($null -eq $fresh) { $res.Note = 'REFUSED: could not re-read the folder'; return $res }
    $d2 = Get-Decision -E $fresh
    if ($d2.Action -ne 'RECLAIM') { $res.Note = ("REFUSED: re-check says {0}: {1}" -f $d2.Action, $d2.Reason); return $res }
    if ($e.Newest -gt 0 -and $fresh.Newest -gt $e.Newest + 2) { $res.Note = 'REFUSED: written since the listing'; return $res }

    $before = $fresh.Bytes
    if (-not $NoPreUnlink)
    {
        $w = [KaarneReap.Native]::Walk($path)
        foreach ($lp in $w.LinkPaths)
        {
            $err = [KaarneReap.Native]::Unlink($lp)
            if ($err) { $res.Note = "REFUSED: could not unlink junction $lp ($err)"; return $res }
            $res.Links++
        }
    }
    $target = $path
    if ($target.Length -gt 240) { $target = '\\?\' + $target }
    $out = & cmd.exe /c rd /s /q $target 2>&1
    $code = $LASTEXITCODE
    if (Test-Path -LiteralPath $path)
    {
        $left = [KaarneReap.Native]::Walk($path)
        $res.Freed = [uint64]([math]::Max(0, [int64]$before - [int64]$left.Bytes))
        $res.Note = ("PARTIAL: cmd rd exit {0}, {1} byte(s) left: {2}" -f $code, $left.Bytes, (($out | Out-String).Trim()))
        return $res
    }
    $res.Removed = $true
    $res.Freed = [uint64]$before
    $res.Note = 'removed with cmd /c rd /s /q'
    return $res
}

function Get-ScanEntryObjectsFor
{
    # one folder, re-walked and re-read right now, in the same shape as an entry
    param([string]$Path, $Template)
    try
    {
        $info = Get-Item -LiteralPath $Path -Force -ErrorAction Stop
        $w = [KaarneReap.Native]::Walk($Path)
        $problem = ''
        $text = [KaarneReap.Native]::ReadManifestText($Path, [ref]$problem)
        $kind = 'unmanifested'; $manifest = $null; $manifested = $false; $reason = ''; $detail = ''
        $parsed = ConvertFrom-ManifestText -Text $text -Problem $problem
        if ($parsed.Ok) { $manifested = $true; $manifest = $parsed.Manifest; $kind = $parsed.Manifest.kind } else { $reason = $parsed.Reason; $detail = $parsed.Detail }
        $newest = if ($w.Files -gt 0) { $w.Newest } else { [DateTimeOffset]::new($info.LastWriteTimeUtc).ToUnixTimeSeconds() }
        return [pscustomobject]@{
            Root = $Template.Root; Area = $Template.Area; Name = $Template.Name; Path = $Template.Path; Dir = $true; Link = $false
            Bytes = [uint64]$w.Bytes; Files = [uint64]$w.Files; Errors = [uint64]$w.Errors; Newest = [long]$newest; Links = [int]$w.Links
            HasGit = $false; Kind = $kind; Manifested = $manifested; Reason = $reason; ReasonDetail = $detail; Manifest = $manifest
            Worktree = $Template.Worktree; SiblingOf = $Template.SiblingOf; ManifestSha = ''; Gone = $false
        }
    }
    catch { return $null }
}

$reclaim = @($ordered | Where-Object { $_.Decision.Action -eq 'RECLAIM' })
if ($reclaim.Count -eq 0)
{
    Write-Host ("reap-build-dirs: nothing to reclaim (removal function calls this run: {0})." -f $script:removeCalls)
    exit 0
}

if (-not $realRun)
{
    Write-Host ("reap-build-dirs: DRY RUN -- {0} folder(s), {1}, would be reclaimed with -Execute. Nothing was deleted (removal function calls this run: {2}, folders removed: 0)." -f $reclaim.Count, (Format-Size $byAction['RECLAIM'][1]).Trim(), $script:removeCalls)
    exit 0
}

# ---- real run ------------------------------------------------------------------------------------
$freeBefore = $null
try { $freeBefore = (Get-PSDrive -Name ((Split-Path -Qualifier $BuildRoot).TrimEnd(':')) -ErrorAction Stop).Free } catch { }
if ($freeBefore) { Write-Host ("reap-build-dirs: free space before: {0:N2} GB" -f ($freeBefore / 1GB)) }
$removed = 0; $refused = 0; $freedTotal = [uint64]0; $linksTotal = 0
for ($i = 0; $i -lt $reclaim.Count; $i += $BatchSize)
{
    $last = [math]::Min($i + $BatchSize - 1, $reclaim.Count - 1)
    $batch = @($reclaim[$i..$last])
    $batchBytes = [uint64]0
    foreach ($b in $batch) { $batchBytes += [uint64]$b.Entry.Bytes }
    $desc = ("Remove {0} folder(s) under {1}, about {2}, first: {3}" -f $batch.Count, $BuildRoot, (Format-Size $batchBytes).Trim(), $batch[0].Entry.Path)
    if (-not $PSCmdlet.ShouldProcess($desc, 'cmd /c rd /s /q')) { continue }
    # a fresh process snapshot per batch is not needed for correctness (every folder is re-checked against the
    # snapshot taken at start AND its own locks), but refresh the snapshot-derived tables if a batch is slow
    foreach ($row in $batch)
    {
        $r = Remove-ReapFolder -Row $row
        if ($r.Removed)
        {
            $removed++; $freedTotal += $r.Freed; $linksTotal += $r.Links
            Write-Host ("reap-build-dirs: removed {0} ({1}, {2} link(s) unlinked first): {3}" -f $row.Entry.Path, (Format-Size $r.Freed).Trim(), $r.Links, $r.Note)
        }
        else
        {
            $refused++
            Write-Host ("reap-build-dirs: REFUSED/not removed {0}: {1}" -f $row.Entry.Path, $r.Note)
        }
    }
}
foreach ($row in @($ordered | Where-Object { $_.Decision.Action -eq 'REFUSE' }))
{
    Write-Host ("reap-build-dirs: refused (live) {0}: {1}" -f $row.Entry.Path, $row.Decision.Reason)
}
Write-Host ("reap-build-dirs: summary -- {0} folder(s) removed, {1} not removed (re-check), {2} refused as live, {3} freed, {4} link(s) unlinked first" -f $removed, $refused, $byAction['REFUSE'][0], (Format-Size $freedTotal).Trim(), $linksTotal)
if ($freeBefore)
{
    try
    {
        $freeAfter = (Get-PSDrive -Name ((Split-Path -Qualifier $BuildRoot).TrimEnd(':')) -ErrorAction Stop).Free
        Write-Host ("reap-build-dirs: free space after:  {0:N2} GB (was {1:N2} GB)" -f ($freeAfter / 1GB), ($freeBefore / 1GB))
    }
    catch { }
}
exit 0
