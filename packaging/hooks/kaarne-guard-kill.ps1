# SPDX-License-Identifier: AGPL-3.0-or-later
# kaarne-guard-kill.ps1 -- PreToolUse kill guard.
#
# The PowerShell twin of kaarne-guard-kill.sh (that file's header carries the
# reasoning and the wrapper's four steps). Used by a hook group that
# sets "shell": "powershell"; the settings kaarne writes run the .sh through
# Git Bash. The policy/parser is NOT duplicated here: both wrappers run
# kaarne-guard-kill.py, the single source of truth. Differences from the .sh:
# no MSYS pid map (PowerShell has no MSYS pids -- a bare `kill N` in the
# PowerShell tool is Stop-Process on a Windows pid, which the analyzer checks
# as such).
#
# CONTRACT: stdin = the PreToolUse JSON. Exit 2 + reason on stderr = deny;
# exit 0 = allow. Test seams: KAARNE_GUARD_KILL_PYTHON, KAARNE_GUARD_KILL_SESSION_PID
# (KAARNE_ names only; the old spelling is read only where it adds
# protection -- Get-ProtectiveEnv -- or makes a session stricter -- the agent-session test).
#
# FAILS CLOSED:
# any exit code other than 2 is an allow, and an unhandled PowerShell error
# ends a -File script with exit 1 -- the trap below turns every such error
# into exit 2 with a "guard could not run: ..." denial message, and an analyzer
# that cannot run denies EVERY input that got past the prefilter, not only a
# command that STARTS a kill.
# ErrorActionPreference stays 'Continue' here on purpose: under 'Stop',
# Windows PowerShell 5.1 can turn the analyzer's own stderr (its deny reason)
# into a NativeCommandError whenever this process's stderr is redirected.

$ErrorActionPreference = 'Continue'

$GuardDash = [char]0x2014 # kept out of the file itself: PowerShell 5.1 reads a BOM-less .ps1 as ANSI

# An input that reaches the analyzer only for ADVICE (a
# `timeout ` command word, no kill/gate-removal word) is allowed whenever the analyzer cannot run -- see the .sh.
$advisoryOnly = $false

trap {
    if ($script:advisoryOnly) { exit 0 }
    [Console]::Error.WriteLine("kaarne-guard-kill: guard could not run: unexpected error ($($_.Exception.Message)) $GuardDash command denied; retry or ask the owner")
    exit 2
}

$stdinText = [Console]::In.ReadToEnd()
if ($null -eq $stdinText) { $stdinText = '' }

# --stop/--restart/--detach: kaarne.exe daemon control.
# Gate-lock rule: a removal/move verb AND a word that could name the
# machine-wide gate lock -- see the .sh wrapper's prefilter.
$killish = $stdinText -match '(?i)kill|stop-process|spps|wmic|terminate|remove-ciminstance|remove-wmiobject|rwmi|powershell|pwsh|--stop|--restart|--detach'
# The verb is also tried with every backslash removed: bash reads r-backslash-m as rm.
$removeish = '(?i)(^|[^a-z0-9_-]|\\[ntr])(rm|rmdir|unlink|rd|del|erase|remove-item|ri|shred|mv|move|move-item|mi|ren|rename|rename-item|rni|find)($|[^a-z0-9_-])'

# A source of what this guard PROTECTS (the gate lock): KAARNE_X only (kaarne-guard-kill.py protective_env). Never
# used for identity. Windows has no set-but-empty variable.
function Get-ProtectiveEnv([string]$Name) {
    $value = [Environment]::GetEnvironmentVariable("KAARNE_$Name")
    if ($null -eq $value) { return '' }
    return $value
}

# The directories the daemon's own sources of the gate-lock path name, as candidate lock directories --
# see the .sh wrapper's add_gate_dirs; kaarne-guard-kill.py (gate_lock_sources) is the rule.
function Get-GateDirs {
    $dirs = New-Object System.Collections.Generic.List[string]
    $rootNamed = $false
    $lock = Get-ProtectiveEnv 'GATE_LOCK_DIR'
    if ($lock) { $dirs.Add($lock) }
    $root = Get-ProtectiveEnv 'BUILD_ROOT'
    if ($root) { $dirs.Add("$root/.gate-lock"); $rootNamed = $true }
    $profileDir = [Environment]::GetEnvironmentVariable('USERPROFILE')
    $homes = @("$profileDir/.kaarne")
    $named = Get-ProtectiveEnv 'HOME'
    if ($named) {
        $homes = @($named)
    }
    foreach ($dir in $homes) {
        $text = ''
        try { $text = [IO.File]::ReadAllText("$dir/config.json") } catch { $text = '' } # no config: the other sources count
        foreach ($field in [regex]::Matches($text, '"(gate_lock_dir|build_root)"\s*:\s*"((?:[^"\\]|\\.)+)"')) {
            if ($field.Groups[1].Value -eq 'build_root') {
                $dirs.Add($field.Groups[2].Value + '/.gate-lock')
                $rootNamed = $true
            } else {
                $dirs.Add($field.Groups[2].Value)
            }
        }
    }
    if (-not $rootNamed) {
        $dirs.Add("$profileDir/.kaarne/build/.gate-lock")
    }
    return $dirs
}

# 0 = none of them is named, 1 = only a bare last name, 2 = a path: the .sh wrapper's gate_dir_match.
function Get-GateMatch([string]$JsonText) {
    $text = $JsonText.ToLowerInvariant()
    $left = '(^|[^a-z0-9_.-]|\\[nrt])'
    $match = 0
    foreach ($dir in (Get-GateDirs)) {
        $path = $dir.ToLowerInvariant().Replace('\', '/') -replace '^/(?:cygdrive/)?([a-z])(?=/|$)', '$1:'
        $parts = New-Object System.Collections.Generic.List[string]
        foreach ($part in $path.Split('/')) {
            if ($part -eq '..' -and $parts.Count -gt 0) { $parts.RemoveAt($parts.Count - 1) }
            elseif ($part -and $part -ne '.') { $parts.Add($part) }
        }
        for ($k = 0; $k -lt $parts.Count; $k++) {
            if ($parts[$k] -match '^[a-z]:$') { continue } # a whole drive
            $name = [regex]::Escape($parts[$k])
            $prev = ''
            if ($k -gt 0) { $prev = [regex]::Escape($parts[$k - 1].TrimEnd(':')) }
            $tail = '([/\\]*($|[^a-z0-9_./\\-]|[a-z0-9_.-]*[*?\[])|\\[nrt"])'
            if ($k -ge $parts.Count - 2) {
                $tail = '($|[^a-z0-9_.-])'
                if ($match -eq 0 -and [regex]::IsMatch($text, $left + $name + $tail)) { $match = 1 }
            }
            if ([regex]::IsMatch($text, $left + $prev + ':?[/\\]+' + $name + $tail)) { return 2 }
        }
    }
    return $match
}

$gateMatch = 0
if (-not $killish -and (($stdinText -match $removeish) -or ($stdinText.Replace('\', '') -match $removeish))) {
    $gateMatch = 2
    if ($stdinText -notmatch '(?i)gate|\.[a-z]*[*?\[]') { $gateMatch = Get-GateMatch $stdinText }
}
if (-not $killish -and $gateMatch -eq 0) {
    # `timeout` as a command word (not --test-timeout, timeoutMs or the tool input's "timeout": field): advice only.
    # `node` and `--test` in an AGENT session's input also reach the analyzer (it refuses
    # an unbounded hand-run `node --test`); a human's shell never does. Routed like advice: fail-open if it cannot run.
    $agentSession = $env:KAARNE_AGENT_SESSION_ID
    $nodeTest = (-not [string]::IsNullOrEmpty($agentSession)) -and ($stdinText -match '(?i)node') -and ($stdinText -match '--test')
    if (($stdinText -notmatch '(?i)(^|[^a-z0-9_.-])timeout\s') -and -not $nodeTest) {
        exit 0
    }
    $advisoryOnly = $true
}

$core = Join-Path $PSScriptRoot 'kaarne-guard-kill.py'

$python = $env:KAARNE_GUARD_KILL_PYTHON
if ([string]::IsNullOrEmpty($python)) {
    foreach ($name in @('python', 'python3', 'py')) {
        # The WindowsApps python/python3 entries are Store-install stubs, not interpreters.
        $found = Get-Command $name -CommandType Application -ErrorAction SilentlyContinue |
            Where-Object { $_.Source -notmatch 'WindowsApps' } | Select-Object -First 1
        if ($null -ne $found) { $python = $found.Source; break }
    }
}

$status = 127
if (-not [string]::IsNullOrEmpty($python) -and (Test-Path -LiteralPath $core)) {
    # Windows PowerShell 5.1 pipes to native programs in $OutputEncoding
    # (ASCII by default) -- a non-ASCII command would reach python as '?'.
    $OutputEncoding = New-Object System.Text.UTF8Encoding($false)
    try {
        $stdinText | & $python $core
        $status = $LASTEXITCODE
    } catch {
        $status = 127
    }
}

if ($status -eq 0 -or $status -eq 2) {
    exit $status
}
if ($advisoryOnly) {
    exit 0 # routed for advice only: advice is not a safety gate
}
if ($gateMatch -eq 1 -and $status -eq 127) {
    exit 0 # only a bare word like `build` brought it here: without an analyzer an ordinary `rm -rf build` stays usable
}

# The analyzer could not run: deny every input that got past the prefilter
# (see the .sh wrapper's step 4 -- same rule, same message).
[Console]::Error.WriteLine("kaarne-guard-kill: DENIED [analyzer-unavailable] guard could not run: the kill guard's analyzer (python + $core) could not run (exit $status), so the target's owner cannot be verified $GuardDash command denied; retry or ask the owner. Standing rule: kill ONLY a PID you captured when YOU spawned it; never by image name, window title or filter; never a console host (WindowsTerminal/OpenConsole/conhost), explorer, kaarne-desktop, a browser/IDE, the live kaarne daemon, or a cmd/powershell/claude/kaarne/kaarne_tests you did not spawn. For a worker's OWN stand-in (a process YOU spawned in THIS shell), the documented pattern is ``kill `$!`` / ``kill `$SP`` on the MSYS pid captured at spawn time -- never ``taskkill //PID <shell-variable>``, which this guard refuses as an unresolved target it cannot verify before it runs. If you cannot prove ownership, leave it running and report the PID. Past cases behind this rule: killing WindowsTerminal.exe took the whole desktop down; taskkill /IM killed 8 daemon processes including production; a tree kill closed a user's Firefox.")
exit 2
