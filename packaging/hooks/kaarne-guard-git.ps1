# SPDX-License-Identifier: AGPL-3.0-or-later
# kaarne-guard-git.ps1 -- PreToolUse guard hook.
#
# Faithful PowerShell port of kaarne-guard-git.sh (that file's own header
# comment carries the full "why" -- not repeated here).
# NOT wired into any settings.json entry kaarne writes today
# (KaarneInitHooks.cpp always emits the .sh path, since Claude Code's own
# default Windows hook resolution runs a shell-form "command" through Git
# Bash's `sh -c` -- see code.claude.com/docs/en/hooks).
# Shipped anyway, same logic, for an operator who explicitly
# sets a hook group's `"shell": "powershell"` (forcing PowerShell instead
# of Git Bash) and for standalone inspection/testing.
#
# CONTRACT: stdin carries one JSON object with (at least) `tool_name` and
# `tool_input.command`. Exit 2 blocks the tool call; with nothing parseable
# as hook-decision JSON on stdout, the blocking message comes from stderr.
#
# FAILS CLOSED:
# any exit code other than 2 is an allow, and an unhandled PowerShell error
# ends a -File script with exit 1 -- so every error is terminating (Stop)
# and the trap below turns it into exit 2 with a "guard could not run: ..."
# denial message. An input that cannot be
# parsed is denied when it mentions git at all (a raw scan
# misses a JSON-escaped `C:\\Projects\\kaarne`). Every deliberate `exit 0`
# below is a decision, not a failure. This twin needs no scratch directory.

$ErrorActionPreference = 'Stop'

$GuardName = 'kaarne-guard-git'
$GuardDash = [char]0x2014 # kept out of the file itself: PowerShell 5.1 reads a BOM-less .ps1 as ANSI

trap {
    [Console]::Error.WriteLine("${GuardName}: guard could not run: unexpected error ($($_.Exception.Message)) $GuardDash command denied; retry or ask the owner")
    exit 2
}

# Same rule as the .sh twin: who the caller is, what it may do, which daemon it talks to and
# which primary checkout it protects come from the KAARNE_* names only (no old name is a source
# any more). Windows has no set-but-empty variable.
function Get-BrandEnv([string]$Name) {
    return [Environment]::GetEnvironmentVariable("KAARNE_$Name")
}

$role = Get-BrandEnv 'AGENT_ROLE'
if ($null -eq $role) { $role = '' }
$caps = Get-BrandEnv 'AGENT_CAPS'
if ($null -eq $caps) { $caps = '' }
$primary = Get-BrandEnv 'PROJECT_ROOT'
if ($null -eq $primary) { $primary = '' }
$commandText = ''

# Best-effort audit line via the daemon (POST /internal/agent-session-
# guard-refusals) -- never lets a network failure change the outcome; the
# decision is already made when this runs. Used for every deny AND for the
# LEGACY ALLOW line (same as the .sh twin's post_guard_log).
function Send-GuardLog([string]$logReason) {
    $logUrl = Get-BrandEnv 'DAEMON_URL'
    $logToken = Get-BrandEnv 'DAEMON_TOKEN'
    if ([string]::IsNullOrEmpty($logUrl) -or [string]::IsNullOrEmpty($logToken)) { return }
    try {
        $payload = @{
            sessionId = Get-BrandEnv 'AGENT_SESSION_ID'
            role      = $role
            reason    = $logReason
            command   = $commandText
        } | ConvertTo-Json -Compress
        Invoke-RestMethod -Method Post -Uri ($logUrl.TrimEnd('/') + '/internal/agent-session-guard-refusals') `
            -Headers @{ Authorization = "Bearer $logToken"; 'X-Kaarne-Client-Build' = 'hooks/kaarne-guard-git.ps1'; 'X-Kaarne-Client-Protocol' = '1' } `
            -ContentType 'application/json' -Body $payload -TimeoutSec 5 | Out-Null
    } catch {
        # Audit trail only -- never blocks/changes the decision.
    }
}

# The guard itself could not reach a decision -- never an allow.
function Deny-Infra([string]$why) {
    $infraReason = "${GuardName}: guard could not run: $why $GuardDash command denied; retry or ask the owner"
    [Console]::Error.WriteLine($infraReason)
    Send-GuardLog $infraReason
    exit 2
}

$stdinText = ''
$stdinReadOk = $true
try {
    $stdinText = [Console]::In.ReadToEnd()
} catch {
    $stdinReadOk = $false
}
if ($null -eq $stdinText) { $stdinText = '' }

# --- Role capabilities.
# Same as the .sh twin: the authority is
# KAARNE_AGENT_CAPS, the daemon-computed gate bits of the session's role
# binding (src/kaarne/Orchestrator/PolicyGates.hpp, policy key x harness
# family); KAARNE_AGENT_ROLE is the audit label only. One marked line per bit,
# checked against the C++ enum by tests/guard_git_script_test.cpp. Deny by
# default: unset/empty/non-numeric caps = no bits.
$GuardCapPrimaryWriteAny = 4
$GuardCapPrimaryMergeFfGated = 8

function Test-Cap([int]$bit) {
    if ([string]::IsNullOrEmpty($caps) -or $caps.Length -gt 9 -or $caps -notmatch '^[0-9]+$') { return $false }
    return (([int64]$caps) -band $bit) -ne 0
}

# Checked before anything that could fail, so the Chief is never
# locked out by the guard's own infrastructure (same order as the .sh).
if (Test-Cap $GuardCapPrimaryWriteAny) {
    exit 0
}

if ([string]::IsNullOrEmpty($primary)) {
    # Can't identify what to protect -- allow (see the .sh script's own
    # comment on why this direction, not the ReportGate.cpp fail-closed
    # direction, is correct here; a scope decision, not an infra failure).
    exit 0
}

if (-not $stdinReadOk) {
    Deny-Infra 'could not read the hook input on stdin'
}

# Quick path (same as the .sh): no "git" anywhere in the raw input means no
# git invocation -- decided before parsing, so an infrastructure failure can
# only ever affect git-bearing commands.
if ($stdinText.IndexOf('git', [StringComparison]::OrdinalIgnoreCase) -lt 0) {
    exit 0
}

$toolName = ''
$parseOk = $false
try {
    $data = $stdinText | ConvertFrom-Json
    if ($data -is [System.Management.Automation.PSCustomObject]) {
        if ($null -ne $data.tool_name) { $toolName = [string]$data.tool_name }
        if ($null -ne $data.tool_input -and $null -ne $data.tool_input.command) {
            $commandText = [string]$data.tool_input.command
        }
        $parseOk = $true
    }
} catch {
    $parseOk = $false
}
if (-not $parseOk) {
    Deny-Infra 'could not parse the hook input (not a JSON object), so this git command cannot be checked'
}
if ([string]::IsNullOrEmpty($commandText)) {
    # Genuinely no command text -- scan the raw blob (over-inclusive on
    # purpose, same as the .sh).
    $commandText = $stdinText
}

if (-not [string]::IsNullOrEmpty($toolName) -and $toolName -ne 'Bash') {
    exit 0
}

function Normalize([string]$s) {
    $s = $s.Replace('\', '/').ToLowerInvariant()
    while ($s.Length -gt 1 -and $s.EndsWith('/')) {
        $s = $s.Substring(0, $s.Length - 1)
    }
    return $s
}

$primaryNorm = Normalize $primary
$commandNorm = Normalize $commandText

# --- Lane branches -- same rule, same order and same message as the .sh twin
# (see its comment): a command naming kaarne/lane- that runs `git
# update-ref|branch|symbolic-ref` is DENIED for every role, whatever path it
# targets; primary-write-any already exited above. Every segment is scanned
# (heredoc bodies included); a `git` word anywhere in a segment counts; the
# verb is the first non-option word after it (-C/-c/--git-dir/--work-tree/
# --namespace/--super-prefix/--config-env take a value); quotes, backticks,
# parentheses and braces are stripped from each word.
function Get-LaneWord([string]$w) {
    return ($w -replace '["''`(){}]', '')
}

function Get-LaneRefVerb([string]$text) {
    foreach ($seg in ($text -split '&&|\|\||;|\||\r?\n')) {
        $toks = @($seg -split '[ \t\r]+' | Where-Object { $_ -ne '' })
        $n = $toks.Count
        $i = 0
        while ($i -lt $n) {
            $tok = Get-LaneWord $toks[$i]
            $i++
            if (-not ($tok -eq 'git' -or $tok -eq 'git.exe' -or $tok.EndsWith('/git') -or $tok.EndsWith('/git.exe'))) { continue }
            while ($i -lt $n) {
                $opt = Get-LaneWord $toks[$i]
                if (@('-c', '--git-dir', '--work-tree', '--namespace', '--super-prefix', '--config-env') -contains $opt) {
                    $i += 2
                } elseif ($opt.StartsWith('-')) {
                    $i++
                } else {
                    break
                }
            }
            if ($i -lt $n) {
                $verb = Get-LaneWord $toks[$i]
                if (@('update-ref', 'branch', 'symbolic-ref') -contains $verb) { return $verb }
            }
        }
    }
    return ''
}

if ($commandNorm.Contains('kaarne/lane-')) {
    $laneRefVerb = Get-LaneRefVerb $commandNorm
    if ($laneRefVerb -ne '') {
        $roleLabelForLane = if ([string]::IsNullOrEmpty($role)) { '<none>' } else { $role }
        $laneReason = "orchestrator-guard (LANE): role=`"$roleLabelForLane`" ran ``git $laneRefVerb`` in a command naming a lane branch (refs/heads/kaarne/lane-*). A lane branch is moved only through the git tool's lane verbs, never from a shell -- in any checkout, your own worktree included."
        [Console]::Error.WriteLine($laneReason)
        Send-GuardLog $laneReason
        exit 2
    }
}

if (-not $commandNorm.Contains($primaryNorm)) {
    exit 0 # doesn't reference the primary checkout at all
}

if ($commandNorm -notmatch '\bgit\b') {
    exit 0 # references the path, but nothing that looks like a git invocation
}

# Per-segment tokenised verb detection
# -- faithful port of the .sh twin's own rewrite; see that file's own long
# comment for the two failure modes this replaces (a bare-substring verb
# match anywhere on the WHOLE line, regardless of which git invocation --
# if any -- it actually belonged to). Split into segments on `;`, `&&`,
# `||`, `|` and newlines; a verb is matched ONLY as the first non-option
# word after a `git` token that STARTS that segment (past any leading
# `NAME=value` prefix), bound to THAT segment's own `-C <path>` or the cwd
# carried forward from the nearest earlier `cd <path>` segment -- never the
# whole line. A heredoc BODY is stdin data, skipped outright, unless it
# feeds a shell that EXECUTES it verbatim (`bash`/`sh`/`pwsh` with no
# `-c`), and `eval`/`... -c "..."` bodies are opaque to this word-splitting
# tokenizer -- both fail CLOSED on a bare `git` mention rather than being
# silently parsed wrong.
$gitWordRegex = '(^|[^a-zA-Z0-9_])git($|[^a-zA-Z0-9_])'

function Test-PathIsPrimary([string]$candidate) {
    $trimmed = $candidate.Trim('"').Trim("'")
    $norm = Normalize $trimmed
    return ($norm -eq $primaryNorm) -or $norm.StartsWith("$primaryNorm/")
}

function Test-WriteVerb([string]$verb) {
    return @('merge', 'checkout', 'reset', 'rebase', 'worktree', 'config', 'stash', 'commit', 'push', 'update-ref', 'branch', 'symbolic-ref') -contains $verb.ToLowerInvariant()
}

$cwdTargetNorm = ''
$dangerousOpaqueBody = ''
$matchedVerbsList = New-Object System.Collections.Generic.List[string]

function Invoke-GuardSegment([string]$seg) {
    $toks = @($seg -split '\s+' | Where-Object { $_ -ne '' })
    if ($toks.Count -eq 0) { return }

    # Skip leading NAME=value env-assignment tokens (`FOO=bar git ...`).
    $head = 0
    while ($head -lt $toks.Count -and $toks[$head] -match '^[A-Za-z_][A-Za-z0-9_]*=') {
        $head++
    }
    if ($head -ge $toks.Count) { return }
    $headLower = $toks[$head].ToLowerInvariant()

    if ($headLower -eq 'cd') {
        $i = $head + 1
        while ($i -lt $toks.Count -and $toks[$i].StartsWith('-')) { $i++ }
        if ($i -lt $toks.Count) {
            if (Test-PathIsPrimary $toks[$i]) {
                $script:cwdTargetNorm = $primaryNorm
            } else {
                $script:cwdTargetNorm = '__not_primary__'
            }
        }
        return
    }

    if ($headLower -eq 'eval') {
        $idx = $seg.IndexOf($toks[$head], [StringComparison]::OrdinalIgnoreCase)
        $rest = if ($idx -ge 0) { $seg.Substring($idx + $toks[$head].Length) } else { $seg }
        if ($rest.ToLowerInvariant() -match $gitWordRegex) {
            $script:dangerousOpaqueBody = "an ``eval`` body mentions ``git``, which cannot be statically verified -- run the git command directly instead of through eval"
        }
        return
    }

    if (@('bash', 'sh', 'pwsh', 'powershell', 'powershell.exe') -contains $headLower) {
        $i = $head + 1
        $sawC = $false
        while ($i -lt $toks.Count) {
            $low = $toks[$i].ToLowerInvariant()
            if ($low -eq '-c' -or $low -eq '/c') { $sawC = $true; $i++; break }
            $i++
        }
        if ($sawC -and $i -lt $toks.Count) {
            $rest = [string]::Join(' ', $toks[$i..($toks.Count - 1)])
            if ($rest.ToLowerInvariant() -match $gitWordRegex) {
                $script:dangerousOpaqueBody = "a ``$($toks[$head]) -c``/``/c`` body mentions ``git``, which cannot be statically verified -- run the git command directly instead of through $headLower -c"
            }
        }
        return
    }

    if ($headLower -ne 'git') { return }

    $i = $head + 1
    $target = ''
    while ($i -lt $toks.Count -and $toks[$i].StartsWith('-')) {
        if ($toks[$i] -eq '-C') {
            $i++
            if ($i -lt $toks.Count) {
                $target = $toks[$i]
                $i++
            }
        } else {
            $i++
        }
    }
    if ($i -ge $toks.Count) { return } # `git` with no subcommand at all -- nothing to check
    $verb = $toks[$i].ToLowerInvariant()

    if ($target -ne '') {
        if (-not (Test-PathIsPrimary $target)) { return }
    } else {
        if ($script:cwdTargetNorm -ne $primaryNorm) { return }
    }

    if (Test-WriteVerb $verb) {
        $script:matchedVerbsList.Add($verb) | Out-Null
    }
}

# Heredoc-aware line walk mirroring the .sh twin's own: a heredoc BODY is
# buffered out of the text handed to segment-splitting (stdin data, not
# more shell syntax) unless it feeds a shell that executes it verbatim.
$inHeredoc = $false
$heredocDelim = ''
$heredocReceiver = ''
$segmentBuffer = New-Object System.Collections.Generic.List[string]

function Invoke-GuardSegmentBuffer {
    if ($script:segmentBuffer.Count -gt 0) {
        $joined = [string]::Join("`n", $script:segmentBuffer)
        $script:segmentBuffer.Clear()
        foreach ($seg in ($joined -split '&&|\|\||;|\||\r?\n')) {
            Invoke-GuardSegment $seg
        }
    }
}

foreach ($rawLine in ($commandText -split "\r?\n")) {
    if ($inHeredoc) {
        if ($rawLine -eq $heredocDelim) {
            $inHeredoc = $false
        } elseif (@('bash', 'sh', 'pwsh', 'powershell') -contains $heredocReceiver) {
            if ($rawLine.ToLowerInvariant() -match $gitWordRegex) {
                $dangerousOpaqueBody = "a heredoc body fed to ``$heredocReceiver`` mentions ``git``, which cannot be statically verified -- run the git command directly instead"
            }
        }
        continue
    }
    $segmentBuffer.Add($rawLine) | Out-Null
    if ($rawLine -match '<<-?\s*[''"]?([A-Za-z_][A-Za-z0-9_]*)[''"]?') {
        $heredocDelim = $Matches[1]
        $inHeredoc = $true
        $firstWordMatch = [regex]::Match($rawLine.TrimStart(), '^\S+')
        $heredocReceiver = if ($firstWordMatch.Success) { $firstWordMatch.Value.ToLowerInvariant() } else { '' }
    }
}
Invoke-GuardSegmentBuffer

if ($dangerousOpaqueBody -ne '') {
    $roleLabelForDanger = if ([string]::IsNullOrEmpty($role)) { '<none>' } else { $role }
    $dangerReason = "orchestrator-guard: role=`"$roleLabelForDanger`" command against the primary checkout (`"$primary`") could not be safely checked -- $dangerousOpaqueBody."
    Send-GuardLog $dangerReason
    [Console]::Error.WriteLine($dangerReason)
    exit 2
}

$matchedVerbs = @($matchedVerbsList)
if ($matchedVerbs.Count -eq 0) {
    exit 0 # no segment's git invocation targets the primary checkout with a write verb -- read-only, allowed
}

$hasFfOnly = $commandText.Contains('--ff-only')
$onlyMerge = ($matchedVerbs.Count -eq 1 -and $matchedVerbs[0] -eq 'merge')

# A Verifier's
# ff-only merge needs a green gate attestation the daemon holds for the
# EXACT sha being merged, taken by THIS session -- see the .sh twin's own
# comment for the fail-closed reasoning. Same steps, same
# order, same messages: extract exactly one ref after `merge`, resolve it
# read-only in the primary checkout, ask GET /internal/gate-attestations,
# allow only on allowed=true.
function Get-MergeRefs([string]$text) {
    $refs = @()
    foreach ($segment in ($text -split '&&|\|\||;|\||\r?\n')) {
        $tokens = @($segment -split '\s+' | Where-Object { $_ -ne '' })
        $seen = $false
        foreach ($tok in $tokens) {
            if ($seen) {
                $t = $tok.Trim('"').Trim("'")
                if ($t -eq '' -or $t.StartsWith('-')) { continue }
                $refs += $t
            } elseif ($tok.ToLowerInvariant() -eq 'merge') {
                $seen = $true
            }
        }
    }
    return ,$refs
}

$gateReason = ''
if ((Test-Cap $GuardCapPrimaryMergeFfGated) -and $onlyMerge -and $hasFfOnly) {
    $mergeRefs = Get-MergeRefs $commandText
    $sessionId = Get-BrandEnv 'AGENT_SESSION_ID'
    $daemonUrlForGate = Get-BrandEnv 'DAEMON_URL'
    $daemonTokenForGate = Get-BrandEnv 'DAEMON_TOKEN'
    $gatePrefix = "orchestrator-guard (REPORT-GATE-4): Verifier ``merge --ff-only`` into the primary checkout (`"$primary`") refused --"
    if ($mergeRefs.Count -ne 1) {
        $gateReason = "$gatePrefix could not identify exactly ONE ref to merge in the command (found $($mergeRefs.Count)). Run a plain ``git -C <primary> merge --ff-only <branch-or-sha>`` with nothing else merged in the same call."
    } else {
        $mergeRef = [string]$mergeRefs[0]
        $mergeSha = ''
        try {
            $revParseOut = & git -C $primary rev-parse --verify --quiet "$mergeRef^{commit}" 2>$null
            if ($LASTEXITCODE -eq 0 -and $null -ne $revParseOut) { $mergeSha = ([string]$revParseOut).Trim() }
        } catch {
            $mergeSha = ''
        }
        if ([string]::IsNullOrEmpty($mergeSha)) {
            $gateReason = "$gatePrefix `"$mergeRef`" does not resolve to a commit in the primary checkout, so there is no exact sha to check a gate attestation against."
        } elseif ([string]::IsNullOrEmpty($sessionId) -or [string]::IsNullOrEmpty($daemonUrlForGate) -or [string]::IsNullOrEmpty($daemonTokenForGate)) {
            $gateReason = "$gatePrefix this shell has no KAARNE_AGENT_SESSION_ID/KAARNE_DAEMON_URL/KAARNE_DAEMON_TOKEN, so the daemon's gate attestation for $mergeSha cannot be checked. A merge is only allowed with a verifiable green gate."
        } else {
            $uri = $daemonUrlForGate.TrimEnd('/') + '/internal/gate-attestations?commit=' + [uri]::EscapeDataString($mergeSha) + '&session=' + [uri]::EscapeDataString($sessionId)
            $answer = $null
            $httpFailure = ''
            $httpStatus = 0
            try {
                $answer = Invoke-RestMethod -Method Get -Uri $uri -Headers @{ Authorization = "Bearer $daemonTokenForGate"; 'X-Kaarne-Client-Build' = 'hooks/kaarne-guard-git.ps1'; 'X-Kaarne-Client-Protocol' = '1' } -TimeoutSec 10
            } catch {
                $httpFailure = [string]$_.Exception.Message
                if ($null -ne $_.Exception.Response) {
                    try { $httpStatus = [int]$_.Exception.Response.StatusCode } catch { $httpStatus = 0 }
                }
            }
            if ($null -ne $answer -and $answer.allowed -eq $true) {
                exit 0 # a green gate by THIS session on EXACTLY this sha -- the one allowed shape
            }
            # LEGACY ALLOW -- see the .sh twin's
            # own comment: exactly 404 from a daemon that identifies itself
            # on GET /api/version means "this daemon predates the gate-attestation check";
            # allow as the earlier hook did, loudly. Any other 404
            # source, and every other failure, still denies. No flag, no env
            # var -- the path disappears once the daemon carries the route.
            if ($null -eq $answer -and $httpStatus -eq 404) {
                $versionInfo = $null
                try {
                    $versionInfo = Invoke-RestMethod -Method Get -Uri ($daemonUrlForGate.TrimEnd('/') + '/api/version') -TimeoutSec 10
                } catch {
                    $versionInfo = $null
                }
                $daemonVersion = ''
                if ($null -ne $versionInfo -and $null -ne $versionInfo.version) { $daemonVersion = [string]$versionInfo.version }
                if (-not [string]::IsNullOrEmpty($daemonVersion)) {
                    $webNote = ''
                    if ($null -ne $versionInfo.web -and $null -ne $versionInfo.web.fingerprint) {
                        $fingerprint = [string]$versionInfo.web.fingerprint
                        if ($fingerprint.Length -gt 12) { $fingerprint = $fingerprint.Substring(0, 12) }
                        if ($fingerprint.Length -gt 0) { $webNote = " (web $fingerprint)" }
                    }
                    $legacyLine = "kaarne-guard-git: LEGACY ALLOW $([char]0x2014) daemon $daemonVersion$webNote has no gate-attestation route; this merge is NOT attested (arm by redeploying) [ref $mergeRef = $mergeSha, session $sessionId]"
                    [Console]::Error.WriteLine($legacyLine)
                    [Console]::Out.WriteLine($legacyLine)
                    Send-GuardLog $legacyLine
                    exit 0
                }
                $gateReason = "$gatePrefix the daemon at $daemonUrlForGate answered 404 for the gate-attestation route, but GET /api/version did not identify a Kaarne daemon, so this is not the legacy-daemon case. A merge is only allowed with a verifiable green gate."
            } elseif ($null -eq $answer) {
                $gateReason = "$gatePrefix the daemon's gate-attestation check for $mergeSha did not answer ($httpFailure). A merge is only allowed with a verifiable green gate."
            } else {
                $daemonReason = [string]$answer.reason
                if ([string]::IsNullOrEmpty($daemonReason)) { $daemonReason = 'no matching gate attestation for this session' }
                $gateReason = "$gatePrefix `"$mergeRef`" is ${mergeSha}: $daemonReason"
            }
        }
    }
}

$verbList = [string]::Join(' ', $matchedVerbs)
$roleLabel = if ([string]::IsNullOrEmpty($role)) { '<none>' } else { $role }
$reason = "orchestrator-guard: role=`"$roleLabel`" attempted a write-capable git command (verb(s): $verbList) against the primary checkout (`"$primary`"). Merge/write authority there belongs to the Verifier (merge --ff-only only, after a green gate) or the Chief/owner -- never an Implementer/Investigator/Overseer. Submit your work via orchestrator(report) instead of touching the primary checkout's own shell yourself."
if (-not [string]::IsNullOrEmpty($gateReason)) {
    $reason = $gateReason
}

Send-GuardLog $reason

[Console]::Error.WriteLine($reason)
exit 2
