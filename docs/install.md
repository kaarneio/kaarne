# Installing kaarne 1.4.0-beta on Windows (instructions for an agent)

This file is the complete, unattended install of kaarne 1.4.0-beta on Windows 10/11 x64. It is written for an
AI agent (Claude Code or Codex) to execute step by step, and for a human to read. It ships inside the release
zip as `INSTALL.md`.

> The package (the zip), its checksum file and the installer script that this guide installs are available with the
> first tagged release; none is published yet. Until then, build kaarne from source (see `README.md`).

(Linux: the tarball ships the binary as `kaarne`. The Linux tarball carries its own guide, `docs/install-linux.md`, as its `INSTALL.md`; this file is the Windows guide.)

How to read it:

- Every step has **a command**, **the output it must produce**, and **what to do if the output differs**.
- Run the commands exactly as written, in order, in Windows PowerShell 5.1 (or newer). Do not improvise.
- Output is compared **line by line**. Text in `<ANGLE BRACKETS>` is a per-run value (a path, a pid, a
  timestamp, a commit id); the line after each output block says which placeholders vary and what shape they
  have. Everything else must match character for character, with one exception: where a line below shows an
  em dash (U+2014, `—`), kaarne prints that character but a redirected Windows PowerShell 5.1 host may deliver it as an
  ASCII hyphen `-`. Either one counts as a match; any other difference does not.
- If any step's output differs from what is shown: **stop, change nothing else, and report** the step number,
  the command, the expected output and the actual output. Do not try to repair the install and carry on.

## 0. Rules (read these before touching anything)

1. **Secrets are environment-variable NAMES, never values.** The kaarne token is held in the environment
   variable `KAARNE_TOKEN`. Provider keys are read from environment variables named in the steps
   (`ANTHROPIC_API_KEY`, `OPENAI_API_KEY`). A secret value is never written into a file you create, a command
   line, a log, a transcript or a report. Where a command prints a token, the step below captures the output
   into a variable and shows it redacted. If you ever see a token in plain text in your own output, say so in
   your report and treat that token as burned (see section 10, "Lost or leaked token").
2. **Nothing is interactive.** Every command below runs to completion without a prompt. The setup wizard is
   always run with `--yes`. If a command waits for input, stop and report.
3. **Stop at the first difference.** See above. A "mostly the same" output is a difference.
4. **No judgement calls.** Where a value depends on the machine, a rule below picks it. If no rule applies, stop
   and report.
5. **Each block is self-contained.** Every command block after step 1 begins by loading the variables file that
   step 1 writes, so each block can be run in its own PowerShell process (an agent tool that starts a new process
   per command is fine). The one exception is scratch mode (step 1), where every block must run in the same process.
6. **Only what is listed.** Do not install anything else, do not change firewall or other security settings
   (kaarne binds `127.0.0.1` only and needs no change), do not touch another kaarne installation on this machine.

## 1. Prerequisites and what you must be handed

| Needed | How to check |
| --- | --- |
| Windows 10 or 11, x64 | `[Environment]::Is64BitOperatingSystem` prints `True` |
| Windows PowerShell 5.1 or newer | `$PSVersionTable.PSVersion.Major` prints `5` or higher |
| `git`, and a git repository to wire kaarne to | `git --version` prints a version; `git -C <repo> rev-parse --git-dir` succeeds |
| Claude Code (`claude`) and/or Codex CLI (`codex`) | `claude --version` / `codex --version` print a version |
| No compiler, no Node, no administrator rights, no Visual C++ redistributable (the binaries link the MSVC runtime statically) | nothing to check |

What each optional tool is needed for, and what to do when it is absent (a fresh VM has none of the three):

| Tool | Needed for | When absent |
| --- | --- | --- |
| `git` | the project you wire: step 1 (`$Project` must be a git repository), registering it (step 6) and wiring it (step 9); kaarne's repository discovery and doctor read git | install git first. Without it, stop at step 1 and report; do not make up a project folder. Steps 6 and 9 are the project wiring and cannot be done without a repository |
| `claude` (Claude Code) | step 14b only (the harness round trip); step 9 writes `.mcp.json` / `CLAUDE.md` / hooks as plain files and does not run it | skip step 14b; 14a still proves the MCP path |
| `codex` (Codex CLI) | step 14c only; step 10 writes `.codex\config.toml` as a plain file and does not run it | skip step 14c (and step 10 if the owner does not use Codex); 14a still proves the MCP path |

**What success looks like:** the installed binary run with `--version` (`<printed path>\kaarne.exe`, where `<printed path>` is the
path the installer printed as `Installed ... to`: it ends in `\current`, and the folder that holds `current` is `%LOCALAPPDATA%\Kaarne`
from a plain PowerShell, `%USERPROFILE%\.kaarne\app` inside an app packaged as MSIX) prints `kaarne 1.4.0-beta (<COMMIT>, built <TIMESTAMP>)`. If it prints
anything else (a `-dev` version, nothing, or the process exits with `0xC0000135`), the install is broken: stop and
report. Step 3 checks it formally.

The owner hands you **three files in one folder** (there is no public download and no installer token path in
1.4.0-beta):

1. `kaarne-1.4.0-beta-windows-x64.zip` — the package.
2. `kaarne-1.4.0-beta-windows-x64.zip.sha256` — its SHA-256 (the installer verifies it; step 2 shows it).
3. `install.ps1` — the installer script of the same release. It is **not** a GitHub Release asset and is not in the
   zip (the release assets are the zip, its `.sha256` and `MANIFEST.json`); it lives at the root of the tagged
   commit (`git show 1.4.0-beta:install.ps1`), so the owner copies it beside the zip.

If any of the three is missing, stop and report.

## 2. Roles: which sections you follow

Kaarne runs in combinable roles. Pick by the owner's instruction; if none was given, use **server + client on one
machine**, which is what the numbered steps below install.

| Role | What it is | Sections |
| --- | --- | --- |
| `server` | The long-lived daemon (`kaarne.exe --detach`): database, dashboard, REST and MCP over HTTP on `127.0.0.1:8779` by default. | steps 1-8, 8b, 11-13; sections 8, 11 |
| `client` | A machine that talks to a server over HTTP: only the project files (`.mcp.json`, `CLAUDE.md`, hooks) and a token. | steps 1-3, step 9a, step 14; section 7 |
| `local` | kaarne runs as a per-session stdio child of the agent, no daemon, no token. | section 7 |
| `dashboard` | The browser (or the optional desktop shell) pointed at a server. | section 7 |
| `model-host` | Runs a local model server for kaarne agents. | not covered here: see `docs/model-host.md` in the source repository; run `kaarne.exe model-host detect` for what this machine offers. |

The numbered steps install **server + client on one machine** (one daemon, the project wired to it over HTTP).

## 3. Install (steps 1-4)

### Step 1. Write the variables file

Replace the three `<...>` values below with real absolute paths (the folder the owner gave you, and the git
repository to wire), then run the block. Nothing else in the block may be edited.

- `$Port`: 8779 is the default. If something already listens on 8779 the block picks the next free port by
  itself (8780, 8781, ...). **Testing only:** set `$Port = 18779` on a line before this block and the block
  keeps it unless it is busy.
- `$Project` must be an existing directory that is a git repository, with no trailing backslash.
- **Inside an app packaged as MSIX (the Claude desktop app, for one):** on a machine where `%LOCALAPPDATA%\Kaarne`
  does not exist yet, what that app's PowerShell writes there lands in the app's private store, which nothing outside
  the app can see. Set `$env:KAARNE_INSTALL_DIR = Join-Path $env:USERPROFILE '.kaarne\app'` on a line before the block: the
  `.kaarne` folder that also holds the database, logs and control files (`$KaarneHome` below, and `<DATA-ROOT>` in step 7).
  Without it step 2 stops and names the real path (see step 2).
- **Scratch mode (testing only, never for a real install):** before the block, set `$env:KAARNE_HOME`,
  `$env:KAARNE_INSTALL_DIR`, `$env:TEMP` and `$env:TMP` to empty scratch directories. With `KAARNE_HOME` set, the token stays
  in the current PowerShell process only (it is not stored for later processes), so run every step in that one
  process.

```powershell
$Zip        = '<ABSOLUTE PATH of kaarne-1.4.0-beta-windows-x64.zip>'
$InstallPs1 = '<ABSOLUTE PATH of install.ps1>'
$Project    = '<ABSOLUTE PATH of the git repository to wire>'
if (-not $Port) { $Port = 8779 }
while (Get-NetTCPConnection -LocalPort $Port -State Listen -ErrorAction SilentlyContinue) { $Port++ }
$template = @'
$ErrorActionPreference = 'Continue'
try { [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding $false } catch { }
$Zip        = '@ZIP@'
$InstallPs1 = '@INSTALLPS1@'
$Project    = '@PROJECT@'
$Port       = @PORT@
$Workspace  = 'main'
$RepoKey    = ((Split-Path -Leaf $Project).ToLowerInvariant() -replace '[^a-z0-9._-]', '-')
$Keep = 'KAARNE_HOME', 'KAARNE_INSTALL_DIR', 'KAARNE_TOKEN'
Get-ChildItem Env: | Where-Object { $_.Name -like 'KAARNE_*' -and $Keep -notcontains $_.Name } | ForEach-Object { Remove-Item ('Env:' + $_.Name) }
Remove-Item Env:CLAUDE_PROJECT_DIR -ErrorAction SilentlyContinue
$Install  = if ($env:KAARNE_INSTALL_DIR) { $env:KAARNE_INSTALL_DIR } else { Join-Path $env:LOCALAPPDATA 'Kaarne' }
$Data     = Join-Path $Install 'data'
$Kaarne    = Join-Path $Install 'current\kaarne.exe'
$KaarneHome = if ($env:KAARNE_HOME) { $env:KAARNE_HOME } else { Join-Path $env:USERPROFILE '.kaarne' }
$PersistToken = -not $env:KAARNE_HOME
$DataHolder = if ($env:KAARNE_HOME) { $env:KAARNE_HOME } else { $env:USERPROFILE }
$env:KAARNE_INSTALL_DIR  = $Install
$env:KAARNE_SKIP_PATH    = '1'
$env:KAARNE_SKIP_SETUP   = '1'
if ($PersistToken -and -not $env:KAARNE_TOKEN) { $env:KAARNE_TOKEN = [Environment]::GetEnvironmentVariable('KAARNE_TOKEN', 'User') }
function kaarne { & $Kaarne @args 2>&1 | ForEach-Object { "$_" }; $global:KaarneExit = $LASTEXITCODE }
'@
$text = $template.Replace('@ZIP@', $Zip).Replace('@INSTALLPS1@', $InstallPs1).Replace('@PROJECT@', $Project).Replace('@PORT@', "$Port")
Set-Content -Path (Join-Path $env:TEMP 'kaarne-install-vars.ps1') -Value $text -Encoding UTF8
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
"project=$RepoKey workspace=$Workspace port=$Port"
```

Expected output:

```text
project=<REPO-KEY> workspace=main port=<PORT>
```

`<REPO-KEY>` is the last folder name of `$Project`, lower-cased, with every character outside `a-z 0-9 . _ -`
replaced by `-`. `<PORT>` is `8779` (or the port you preset, or the next free one).

If it differs: the block did not run; stop and report the PowerShell error text.

The file written is `%TEMP%\kaarne-install-vars.ps1`. It holds paths and the port, never a secret. Every later block
starts with `. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')`, which defines `$Kaarne` (the installed `kaarne.exe`),
`$Install`, `$Port`, `$Project` and a function `kaarne` that runs it and merges its error stream into its output.
After each `kaarne ...` call the variable `$KaarneExit` holds its exit code.

### Step 2. Verify the package and install it

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
$expected = ((Get-Content -Path "$Zip.sha256" -TotalCount 1) -split '\s+')[0].ToLowerInvariant()
$actual   = (Get-FileHash -Algorithm SHA256 -Path $Zip).Hash.ToLowerInvariant()
"zip=$(Split-Path -Leaf $Zip)"
"sha256-match=$([bool]$expected -and ($expected -eq $actual))"
powershell.exe -NoProfile -ExecutionPolicy Bypass -File $InstallPs1 -Source $Zip 2>&1 | ForEach-Object { "$_" }
"exit=$LASTEXITCODE"
```

Expected output:

```text
zip=kaarne-1.4.0-beta-windows-x64.zip
sha256-match=True
==> Installing kaarne from local source <ZIP> into <INSTALL>
==> Verifying checksum
==> Checksum OK (<SHA256>)
==> Unpacking <ZIP>
==> Installing into <INSTALL>\versions\1.4.0-beta
==> Verifying the installed binary: <INSTALL>\current\kaarne.exe --version
==> Verified: kaarne 1.4.0-beta (<COMMIT>, built <UTC>)
==> KAARNE_SKIP_PATH=1 set - leaving the user PATH alone
==> Installed kaarne 1.4.0-beta to <INSTALL>\current
==> KAARNE_SKIP_SETUP=1 set - skipping kaarne setup. Run it yourself with: kaarne.exe setup
exit=0
```

`<ZIP>` is `$Zip`, `<INSTALL>` is `$Install` (default `%LOCALAPPDATA%\Kaarne` from a plain PowerShell; `%USERPROFILE%\.kaarne\app` when the installer redirects, see below), `<SHA256>` is 64 lower-case hex
characters equal to the first word of the `.sha256` file.

The installer runs the binary it installed (`kaarne.exe --version` through `current`) before it prints the `Installed` line:
it must exit 0 and print the version in the package's `VERSION` file. If it does not, there is no `Installed` line, the
script exits non-zero and says why - exit `0xC0000135` means a required runtime DLL (VCRUNTIME140.dll) is missing, any
other non-zero code is shown with the first lines the binary wrote to stderr. When `KAARNE_SKIP_SETUP` is not set, a
`setup` that exits non-zero also fails the install. The user `PATH` is written only after this check has passed, and
names the same `current` the check ran the binary through.

**Redirected installs (an app packaged as MSIX).** PowerShell started inside such an app, the Claude desktop app for one,
can have new folders under `%LOCALAPPDATA%` written to `%LOCALAPPDATA%\Packages\<package>\LocalCache\Local\...`, a store
only that app sees, while every path still reads as `%LOCALAPPDATA%`. Through a junction such a path then fails with
`The system cannot find the path specified`. The installer writes a probe file in the install root and asks Windows where
it really is:

- Default root redirected: the install goes to `%USERPROFILE%\.kaarne\app` instead (`<INSTALL>` is then that folder), with a
  warning naming both. The default root's `current` comes off the user `PATH`, so an install there cannot shadow
  this one. Later runs, from inside or outside the app, upgrade `%USERPROFILE%\.kaarne\app` in place. An earlier install stuck
  in the private store is named and left alone; nothing uses it, so it can be deleted.
- `KAARNE_INSTALL_DIR` redirected: the installer never moves a folder you named. It stops before installing, names the real
  path, and exits non-zero. Set `KAARNE_INSTALL_DIR` to a folder outside AppData, or run from a PowerShell started outside
  the app.

A root behind an ordinary junction or a `subst` drive is not a redirection: every process sees it, and it is used as named.

If it differs: stop and report. `sha256-match=False` means the zip is corrupt or does not belong to that
`.sha256`: do not install, ask the owner for the files again. This check is integrity only, not a signature.

The installer unpacks into `<INSTALL>\versions\1.4.0-beta` and points the junction `<INSTALL>\current` at it.
The steps never use `PATH`; they call `$Kaarne` by full path. (Adding `<INSTALL>\current` to the user `PATH` is
optional and is the owner's decision: `[Environment]::SetEnvironmentVariable('Path', ([Environment]::GetEnvironmentVariable('Path','User') + ';' + (Join-Path $Install 'current')), 'User')`.)

### Step 3. Check the version and the package contents

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
kaarne --version
"exit=$KaarneExit"
(Get-Content -Path (Join-Path $Install 'current\VERSION') -TotalCount 1)
$names = [string[]]@(Get-ChildItem -Path (Join-Path $Install 'current') | ForEach-Object Name)
[Array]::Sort($names, [StringComparer]::OrdinalIgnoreCase)
$names -join ','
```

Expected output:

```text
kaarne 1.4.0-beta (<COMMIT>, built <UTC>)
exit=0
1.4.0-beta
briefs,charts,codex,hooks,INSTALL.md,kaarne-agent-host.exe,kaarne-index.exe,kaarne-interrupt-helper.exe,kaarne.exe,MANIFEST.json,profiles,service,VERSION,web
```

The archive holds `kaarne-index.exe` and `kaarne-interrupt-helper.exe`. It may also hold extra copies of some programs under
former file names; they are not checked and not used by this guide. Order not verified by a run: the names are
placed by the ordinal, case-insensitive sort of the command above, not read off a recorded listing.

`<COMMIT>` is 7-40 lower-case hex characters, `<UTC>` is `YYYY-MM-DDTHH:MM:SSZ`. A build that prints
`1.4.0-dev` (or any `-dev` suffix) is a development build, not the release: stop and report.

If it differs: stop and report. A missing `kaarne-interrupt-helper.exe` or `kaarne-agent-host.exe` means the package is incomplete. (`kaarne-interrupt-helper.exe` is the required
helper.)

`kaarne-agent-host.exe` is the per-session agent host: kaarne starts one beside each agent session so that the session
survives a daemon restart, and finds it as a sibling of `kaarne.exe`, so it must stay in the same folder as
`kaarne.exe` (always run `<INSTALL>\current\kaarne.exe`). A running host keeps its image file open: when you upgrade
while sessions are running, the upgrade renames the old file aside as `kaarne-agent-host.exe.old-<yyyymmddHHMMSS>`
and copies the new one in; the old image stays until its session ends and `kaarne doctor` (step 13) lists it under
`agent_hosts` once nothing uses it, when it is safe to delete.

### Step 4. Choose where kaarne keeps builds, caches and worktrees

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
foreach ($d in 'worktrees', 'build', 'cache') { New-Item -ItemType Directory -Force -Path (Join-Path $Data $d) | Out-Null }
kaarne --set-root worktrees (Join-Path $Data 'worktrees')
kaarne --set-root build (Join-Path $Data 'build')
kaarne --set-root cache (Join-Path $Data 'cache')
kaarne --show-roots | Select-Object -First 3
"exit=$KaarneExit"
```

Expected output:

```text
<DATA>\worktrees
<DATA>\build
<DATA>\cache
build	<DATA>\build	config
cache	<DATA>\cache	config
worktrees	<DATA>\worktrees	config
exit=0
```

`<DATA>` is `<INSTALL>\data`. The columns of the `--show-roots` lines are separated by a tab; `config` means the
value is stored in `<KAARNE_HOME>\config.json` (default `%USERPROFILE%\.kaarne`, or the scratch `KAARNE_HOME`).
(`--show-roots` prints more lines below these three — limits and intervals, all `default`; they are not part of
this check.)

If it differs: stop and report.

## 4. The daemon (steps 5-8)

### Step 5. Create the first administrator and keep its token

This prints a bearer token **once**. The block captures the output, stores the token in `KAARNE_TOKEN` and prints
only a redacted copy. In a real install (no scratch `KAARNE_HOME`) the token is also stored in your **user**
environment variable `KAARNE_TOKEN`, so later PowerShell processes and the harness can read it; this is the one
place a secret is kept. Never print `$env:KAARNE_TOKEN`.

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
$out  = kaarne --add-principal admin --admin --label 'Install admin'
$code = $KaarneExit
$line = @($out | Where-Object { $_ -match '^\s{2}[0-9a-f]{64}\s*$' })
if ($code -eq 0 -and $line.Count -eq 1) {
    $env:KAARNE_TOKEN = $line[0].Trim()
    if ($PersistToken) { [Environment]::SetEnvironmentVariable('KAARNE_TOKEN', $env:KAARNE_TOKEN, 'User') }
}
$out | ForEach-Object { $_ -replace '[0-9a-f]{64}', '<TOKEN>' }
"exit=$code"
"token-length=$($env:KAARNE_TOKEN.Length)"
```

Expected output:

```text
Principal "admin" created (admin).
Token (shown once). IMPORTANT: it won't be shown again. Make sure to store it securely.

  <TOKEN>

Add it to your MCP client config, e.g. .mcp.json's headers:
  "Authorization": "Bearer <TOKEN>"
exit=0
token-length=64
```

`<TOKEN>` is literal here (the block replaced the real 64 hex characters with it). The dash in the second line is
the em dash of the reading rule at the top: `—` or `-` both match.

If it differs: stop and report. In particular `token-length=0` means no token was captured; do not mint further
principals to retry (see section 10, "Lost or leaked token").

### Step 6. Create the workspace, register the repository, make the administrator a member

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
kaarne --add-workspace $Workspace --label 'Main'
"exit=$KaarneExit"
kaarne --add-repo $Workspace $RepoKey
"exit=$KaarneExit"
kaarne --set-member $Workspace admin --role maintainer
"exit=$KaarneExit"
kaarne --list-principals | ForEach-Object { ($_ -split "`t")[0..1] -join ' ' }
```

Expected output:

```text
Workspace "main" created.
exit=0
"main/<REPO-KEY>" registered.
exit=0
"admin" is now maintainer in workspace "main".
exit=0
admin admin
```

(The database is created at `<DATABASE>` by the first of these commands: `%USERPROFILE%\.kaarne\kaarne.db`, or in scratch
mode `<KAARNE_HOME>\.kaarne\kaarne.db` (a scratch `KAARNE_HOME` gets its own database). The last line is the
principal's slug and its kind, `admin admin`.)

If it differs: stop and report. `constraint failed` on `--add-workspace` or `--add-repo` means the database
already holds that name: this is not a clean install. Do not continue.

### Step 7. Start the daemon

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
kaarne --detach --port $Port
"exit=$KaarneExit"
```

Expected output:

```text
Kaarne data root: <DATA-ROOT> (source=default)
Kaarne daemon detached: pid=<PID> port=<PORT> (http://127.0.0.1:<PORT>/api/status answered HTTP 401)
  server.log:            <DATA-ROOT>\logs\recent\server.log
  stdout/stderr:         <KAARNE_HOME>\daemon-stdout.log
  record:                <KAARNE_HOME>\daemon-process.json
  stop it with:          kaarne --stop --port <PORT>
exit=0
```

`<DATA-ROOT>` is `%USERPROFILE%\.kaarne`, the same folder as `<KAARNE_HOME>`, on the default install and on one relocated to
`%USERPROFILE%\.kaarne\app` (step 2). Where the binaries sit does not change it. In scratch mode (`KAARNE_HOME` set to a scratch directory, step 1) `<DATA-ROOT>` is `<KAARNE_HOME>\.kaarne` (`source=KAARNE_HOME`) and the `server.log` line reads
`<KAARNE_HOME>\.kaarne\logs\recent\server.log` instead: a daemon whose `KAARNE_HOME` is set to anything other than the
default `%USERPROFILE%\.kaarne` logs under that home, and `freeze.log` sits in `<KAARNE_HOME>\.kaarne` too.

**Never start a daemon from the development tree or from an agent session without a scratch home.** A daemon mode
(`kaarne --detach`, `kaarne --restart`, or the plain foreground daemon) started from the kaarne source checkout, from an agent
session's shell, or from any shell that inherited kaarne's session environment needs, in that shell:

- a scratch `KAARNE_HOME` (an empty directory of its own),
- a free `KAARNE_HTTP_PORT`, passed again as `--port <PORT>` on every `--detach`, `--stop` and `--restart`,
- `KAARNE_PROJECT_ROOT`, `KAARNE_REPO_ROOT`, `KAARNE_WORKTREES_ROOT` and `KAARNE_AGENT_SESSION_ID` unset.

Without the scratch `KAARNE_HOME`, the daemon rewrites `.kaarne\daemon.json` (its URL and token) in every running
session's working directory, in `KAARNE_PROJECT_ROOT` and in every worktree under `KAARNE_WORKTREES_ROOT`, logs into
`KAARNE_PROJECT_ROOT\.kaarne`, and its `--stop` restores none of it: every later launch that reads those files reaches
a dead daemon. With `KAARNE_HOME` set the daemon writes only `<KAARNE_HOME>\daemon.json` and logs under the home. The project variables still have to be unset: the database is chosen from `KAARNE_REPO_ROOT` /
`KAARNE_PROJECT_ROOT`, so with them inherited the scratch daemon opens that project's database.

A line starting `kaarne --detach: warning -- this shell runs inside a job object that does not allow breakaway`
may appear **before** the first line when the shell was started by a job-object-controlled parent (an agent
tool, a CI runner). It is harmless for this install; if it is present, the daemon ends when that parent ends, so
for a daemon that must outlive the agent run the owner starts it from a normal console.

A daemon started with a scratch `KAARNE_HOME` opens its own database, `<KAARNE_HOME>\.kaarne\kaarne.db`, never the one
under an inherited `KAARNE_PROJECT_ROOT` (only an explicit `KAARNE_REPO_ROOT`, which the step 1 block clears, still decides it).

`--port <PORT>` alone is enough to make this a full daemon: the daemon takes the port into its own environment at start, so its `startup` line in `server.log` reads `transport=http`
and it runs the daemon duties with or without a `KAARNE_HTTP_PORT` in the launching shell. The duties are the work only the dashboard process does: periodic backup, worktree reap, the freeze trap, the census refresh,
the daemon proxy token, the agent-host adopt pass and remote vector sync, among others. Every one of them is gated on `has_valid_http_port_env()` in `src/kaarne/Mcp/Server.cpp`, which is where the full list lives.
A daemon of an earlier build started with `--port` alone logged `transport=stdio` and skipped those duties.

`HTTP 401` is correct: `/api/status` needs the token. The web dashboard is mounted from `<INSTALL>\current\web`
without any extra setting.

If it differs: stop and report. Common causes are in section 10 ("Port busy").

### Step 8. Check the running daemon

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
$h = @{ Authorization = "Bearer $env:KAARNE_TOKEN" }
$v = Invoke-RestMethod -Uri "http://127.0.0.1:$Port/api/version"
"public-version=$($v.version) schema=$($v.schemaVersion)"
$st = Invoke-RestMethod -Uri "http://127.0.0.1:$Port/api/status" -Headers $h
"version=$($st.version.version)"
"schema=$($st.version.schema)"
"migrationsPending=$($st.version.migrationsPending)"
"principals=$($st.rowCounts.principal) workspaces=$($st.rowCounts.workspace) repos=$($st.rowCounts.repo)"
"database=$($st.database.path)"   # SQLite; on a Postgres backend this key is absent -- read $st.storage.target (admin only)
"webRoot=$($st.webRoot)"
"bind=$($st.bind)"
"dashboard-http=$((Invoke-WebRequest -UseBasicParsing -Uri "http://127.0.0.1:$Port/").StatusCode)"
```

Expected output:

```text
public-version=1.4.0-beta schema=<SCHEMA>
version=1.4.0-beta
schema=<SCHEMA>
migrationsPending=False
principals=1 workspaces=1 repos=1
database=<DATABASE>
webRoot=<INSTALL>\current\web
bind=http://127.0.0.1:<PORT>
dashboard-http=200
```

`<SCHEMA>` is the database schema number of this build (an integer; 108 on the build this document was checked
against); it must be the same number in all three places (here and in step 13's `database` line).

`/api/version` (no token) also returns a JSON object, not a bare version string: `version` (the one this step prints, the
same string as `kaarne --version`'s second word), `commit`, `dirty`, `buildTime`, `pid`,
`schemaVersion`, `startedAt`, `web`, `job` (`inJob`, `breakaway`, ...) and `health`. A script that wants the version reads
`.version` (`$v.version`); every packaged .exe prints the same string for `--version`, and
`kaarne.exe --version` wraps it as `kaarne <version> (<commit>, built <UTC>)`.

`/api/status` returns one JSON object. These are the keys the step reads; other keys (`pid`, `uptimeSeconds`,
`denied`, `embedding`, `backgroundGit`, ...) vary and are not checked: `version.version`, `version.schema`,
`version.migrationsPending`, `version.commit`, `version.buildTime`, `rowCounts.{principal,workspace,repo,...}`,
`database.path` (SQLite) or `storage.target` (Postgres, admin only; `database.path` is absent there), `webRoot`, `bind`.
`dataRoot.path` and `dataRoot.source` name the same `<DATA-ROOT>` and source as the line step 7 printed.

If it differs: stop and report. A `401`/`403` from `/api/status` means `KAARNE_TOKEN` is empty or wrong.

### Step 8b. Check where kaarne keeps its data (SQLite, the default)

**One data root.** The database, `server.log`, `crash.log`, `config.json` and the daemon's control files all live in
`%USERPROFILE%\.kaarne` (`~/.kaarne` elsewhere), from whichever folder kaarne is started: a second shell in another folder
opens the same database, and the token keeps working. A project's own `.kaarne` holds only project wiring (briefs, the daemon
coordinates). What overrides it, first match wins, and `dataRoot.source` in `/api/status` names which one decided:

| `source` | Set by | Database and log go to | `config.json`, control files |
| --- | --- | --- | --- |
| `repo-root` | `KAARNE_REPO_ROOT` | `<it>\.kaarne` (the log follows `KAARNE_PROJECT_ROOT` when both are set) | `<KAARNE_HOME>` |
| `KAARNE_HOME` | `KAARNE_HOME`, naming anything but the default | `<KAARNE_HOME>\.kaarne` | `<KAARNE_HOME>` |
| `project-root` | `KAARNE_PROJECT_ROOT` | `<it>\.kaarne` | `%USERPROFILE%\.kaarne` |
| `claude-project-dir`, `dev-checkout` | `CLAUDE_PROJECT_DIR` or the current folder, only when that folder is a kaarne source checkout (it directly holds `CMakeLists.txt` and `src\kaarne\main.cpp`) | `<it>\.kaarne` | `%USERPROFILE%\.kaarne` |
| `default` | nothing | `%USERPROFILE%\.kaarne` | the same folder |

**Upgrading from a build that kept the database in the current folder or under `<PROJECT>`.** It is not moved, deleted or opened any more. A
start from that folder prints `Kaarne: ignoring the database in the current directory (<path>)`. To keep using it, set
`KAARNE_PROJECT_ROOT=<that folder>` for every kaarne process, or stop the daemon and move that database file to `%USERPROFILE%\.kaarne`.

Kaarne keeps all its data in one SQLite file, `<DATABASE>` (`%USERPROFILE%\.kaarne\kaarne.db`; in scratch mode
`<KAARNE_HOME>\.kaarne\kaarne.db`). SQLite is the default and the only storage
backend that works in this build: there is nothing to decide, no storage flag on `kaarne setup --yes`, and no
setting to write. This step only proves it. `kaarne storage check` needs no token and works with or without a
running daemon; run it any time after step 6 (here the database exists and the daemon is running).

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
kaarne storage check --json
"exit=$KaarneExit"
```

Expected output:

```text
{
  "backend": "sqlite",
  "source": "default",
  "reachable": true,
  "server_version": "<SQLITE-VERSION>",
  "schema_version": <SCHEMA>,
  "features": {
    "fts": true,
    "returning": true,
    "online_backup": true,
    "read_pool": true
  },
  "writable": true,
  "path": "<DB-PATH>",
  "backup": {
    "builtin": "sqlite-online-copy",
    "enabled": {
      "value": true,
      "source": "default"
    },
    "interval_minutes": {
      "value": 60,
      "source": "default"
    },
    "keep": {
      "value": 3,
      "source": "default"
    },
    "dir": {
      "value": "<BACKUP-DIR>",
      "source": "default"
    },
    "quiet_while_gate": {
      "value": true,
      "source": "default"
    },
    "command": {
      "set": false,
      "source": "default"
    }
  }
}
exit=0
```

`<SQLITE-VERSION>` is three dot-separated numbers (`3.53.4` on the build this document was checked against).
`<SCHEMA>` is the same integer as `schema=` in step 8. `<DB-PATH>` is the `database=` path of step 8 **with every
backslash written twice** (JSON escaping): `C:\home\me\.kaarne\kaarne.db` appears as `C:\\home\\me\\.kaarne\\kaarne.db`.
`<BACKUP-DIR>` is the database's own folder plus `backups` (`%USERPROFILE%\.kaarne\backups`), written the same way. The `backup` block shows the automatic backups
(section 11.6). Any of its values may differ when somebody has set them, and that is fine.
The key order is fixed. The check is green when `reachable` and `writable` are both `true`, there is no `error`
key, and the exit code is 0.

If it differs: stop and report. One difference is allowed: on a clean install `"source"` reads `default`; it reads
`config` if somebody ran `kaarne --set-storage` (for example the demonstration in 11.4) and `env` if
`KAARNE_STORAGE_BACKEND` is set. Both are fine **when `"backend"` is still `"sqlite"`** and every other line
matches; with any other backend, go to 11.3. Section 11
explains every field, lists every failure with its one-line fix, and describes the optional PostgreSQL backend
(recognised and refused today: it needs the PostgreSQL driver, which is not in this build).

## 5. Wire the project to the daemon (steps 9-10)

### Step 9. Claude Code: `.mcp.json`, `CLAUDE.md`, hooks, default briefs

This step has two parts. **9a** wires the project for the agent harness with `kaarne setup --yes --role client`: it
merges, never overwrites, three project files: `<PROJECT>\.mcp.json` (the kaarne MCP server, whose token is the text
`${KAARNE_TOKEN}`, expanded by Claude Code from its environment, so no secret is written), `<PROJECT>\CLAUDE.md` (the
`<kaarne>` section) and `<PROJECT>\.claude\settings.json` (the guard and digest hooks). **9b** copies the two default
briefs into `<PROJECT>\.kaarne\briefs` with the `server` role, which is the role that holds the project's `.kaarne`
folder. A project that has none of these files yet (no `.mcp.json`, no `.claude\settings.json`) is fine: the wizard
creates them. This document does not run `--role local` (see section 7).

**9a. Wire the project (`--role client`).**

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
kaarne setup --yes --role client --port $Port --url "http://127.0.0.1:$Port" --token-env KAARNE_TOKEN --project-root $Project --workspace $Workspace --repo $RepoKey | Where-Object { $_ -match '^(kaarne setup:|kaarne-index --init)' }
"exit=$KaarneExit"
```

Expected output:

```text
kaarne setup: detected state —
kaarne setup: probing http://127.0.0.1:<PORT>/api/me ...
kaarne setup: connected as "admin".
kaarne setup: wrote <PROJECT>\.mcp.json
kaarne setup: would create <PROJECT>\CLAUDE.md (0 existing byte(s), all preserved outside the block).
kaarne setup: wrote <PROJECT>\CLAUDE.md
kaarne-index --init --hooks: <PROJECT>\.claude\settings.json.kaarne-setup-preview.tmp now has the digest/capture/steering hook block for "main/<REPO-KEY>".
kaarne-index --init --hooks: <PROJECT>\.claude\settings.json now has the digest/capture/steering hook block for "main/<REPO-KEY>".
kaarne setup: wrote <PROJECT>\.claude\settings.json
kaarne setup: done. Next steps —
exit=0
```

The block shows only the lines starting `kaarne setup:` or `kaarne-index --init`; the wizard also prints the
planned file contents between them. The dash at the end of the `detected state` and `Next steps` lines is the
em dash of the reading rule at the top (`—` or `-` both match). If the project already had a `CLAUDE.md`, the
`would create` line reads `would prepend the <kaarne> block to` (no `<kaarne>` block yet) or
`would replace the Kaarne block (<kaarne>) in place within` (an older block), with the file's size as the
byte count; both are fine.

If it differs: stop and report. `the server has no principals yet` means step 5 did not complete.
`could not reach` / `connection refused` means the daemon is not running (step 7).

*A client on another machine (no daemon there):* run only 9a, with `--url http://<SERVER-HOST>:<PORT>` and the token
already in the `KAARNE_TOKEN` environment variable of that machine. Its expected output is the same.

**9b. Copy the default briefs (`--role server --seed-briefs`).** Run it on the machine that holds the project's
`.kaarne` folder (this one). It does not touch the three files of 9a.

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
kaarne setup --yes --role server --seed-briefs --port $Port --url "http://127.0.0.1:$Port" --token-env KAARNE_TOKEN --project-root $Project --workspace $Workspace --repo $RepoKey | Where-Object { $_ -match '^(kaarne setup:|kaarne-index --init)' }
"exit=$KaarneExit"
```

Expected output:

```text
kaarne setup: detected state —
kaarne setup: copied 2 brief(s) into <PROJECT>\.kaarne\briefs
kaarne setup: done. Next steps —
exit=0
```

(The two dashes are the em dash of the reading rule.) If the briefs are already there (a repeat run), the middle line
reads `kaarne setup: briefs — <PROJECT>\.kaarne\briefs already has every shipped brief, nothing to change.`; that is fine.

If it differs: stop and report.

### Step 10. Codex: merge the kaarne MCP server into `.codex\config.toml`

Skip this step if the owner does not use Codex. Codex starts kaarne itself as a stdio child, so this wiring needs
no token and no daemon port; it needs the installed `kaarne.exe`, the project folder and the kaarne home.

The package carries the template at `<INSTALL>\current\codex\config.toml.example`. Its placeholders are
`/absolute/path/to/kaarne` (the installed `kaarne.exe`), `/absolute/path/to/checkout` (`cwd` and `KAARNE_PROJECT_ROOT`:
the project), `/absolute/path/to/primary-repository` (`KAARNE_REPO_ROOT`: what holds the database's folder, `$DataHolder`
of step 1, so this stdio kaarne opens the daemon's database and not one under the project) and `/absolute/path/to/kaarne-home` (`KAARNE_HOME`: `$KaarneHome` of step 1,
`%USERPROFILE%\.kaarne` unless `KAARNE_HOME` was set). The block below reads that file, replaces the four placeholders
and appends the result to `<PROJECT>\.codex\config.toml`. If that file already contains a `[mcp_servers.kaarne]`
table, or the template is missing, it stops without writing (merge by hand in the first
case: keep the existing table and add any key the template has that it lacks).

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
$dir  = Join-Path $Project '.codex'
$file = Join-Path $dir 'config.toml'
$tplFile = Join-Path $Install 'current\codex\config.toml.example'
New-Item -ItemType Directory -Force -Path $dir | Out-Null
$existing = if (Test-Path -LiteralPath $file) { Get-Content -LiteralPath $file -Raw } else { '' }
if (-not (Test-Path -LiteralPath $tplFile)) {
    'codex-template-missing-STOP'
} elseif ($existing -match '\[mcp_servers\.kaarne\]') {
    'codex-config=already-has-kaarne-STOP'
} else {
    $toml = (Get-Content -LiteralPath $tplFile -Raw).Replace('/absolute/path/to/kaarne-home', $KaarneHome).Replace('/absolute/path/to/kaarne', $Kaarne).Replace('/absolute/path/to/checkout', $Project).Replace('/absolute/path/to/primary-repository', $DataHolder)
    if ($toml -match '/absolute/path/to/[A-Za-z]') {
        'codex-placeholder-left-STOP'
    } else {
        Add-Content -LiteralPath $file -Value ("`r`n" + $toml.TrimEnd() + "`r`n") -Encoding Ascii
        'codex-config=written'
    }
}
(Select-String -LiteralPath $file -Pattern '^\[mcp_servers\.kaarne' | ForEach-Object { $_.Line }) -join ' '
```

Expected output:

```text
codex-config=written
[mcp_servers.kaarne] [mcp_servers.kaarne.env]
```

Codex reads a project's `.codex\config.toml` **only for a trusted project**. Trusting is a one-time decision of the
person who owns the Codex installation (Codex asks on first use in that folder, or the owner adds the project to
`[projects.'<PROJECT>']` with `trust_level = "trusted"` in `%USERPROFILE%\.codex\config.toml`); an agent does not
do it on its own. Without it Codex ignores the file and the kaarne tools are absent (step 14 shows how to tell).

If the first line is `codex-config=already-has-kaarne-STOP`, `codex-template-missing-STOP` or `codex-placeholder-left-STOP`: stop and
report; do not overwrite the existing table.

## 6. Roster, providers, verification (steps 11-14)

### Step 11. Import the shipped agent profiles

The package carries nine default role profiles (Chief, Overseer, Planner, Implementer, Senior Implementer,
Investigator, Senior Investigator, Verifier, pre-Legal). They ship with `model` and `effort` blank, so they run on whatever
the endpoint default is. The import skips profiles that already exist, so it is safe to repeat.

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
$profiles = Join-Path $Install 'current\profiles'
kaarne --import-profiles $Workspace $profiles
"exit=$KaarneExit"
kaarne --import-profiles $Workspace $profiles
"exit=$KaarneExit"
```

Expected output:

```text
create    Chief (role Chief)
create    Implementer (role Implementer)
create    Investigator (role Investigator)
create    Overseer (role Overseer)
create    Planner (role Planner)
create    Senior Implementer (role Senior_Implementer)
create    Senior Investigator (role Senior Investigator)
create    Verifier (role Verifier)
create    pre-Legal (role pre-Legal)
Imported: 9 created, 0 overwritten, 0 unchanged, 0 skipped, 0 warning(s).
exit=0
skip      Chief (already exists; use --overwrite to replace)
skip      Implementer (already exists; use --overwrite to replace)
skip      Investigator (already exists; use --overwrite to replace)
skip      Overseer (already exists; use --overwrite to replace)
skip      Planner (already exists; use --overwrite to replace)
skip      Senior Implementer (already exists; use --overwrite to replace)
skip      Senior Investigator (already exists; use --overwrite to replace)
skip      Verifier (already exists; use --overwrite to replace)
skip      pre-Legal (already exists; use --overwrite to replace)
Imported: 0 created, 0 overwritten, 0 unchanged, 9 skipped, 0 warning(s).
exit=0
```

(`kaarne --import-profiles <workspace> <dir> --dry-run` prints what would happen and writes nothing.)

If it differs: stop and report. A release that adds a `suggestedModel` field to the profile files changes the
`create` lines only by that field; the `Imported:` line and the nine names stay the same.

### Step 12. Provider endpoints (only the providers the owner named)

An **endpoint** tells kaarne where a model API is. If the agents will use the machine's own `claude` or `codex`
login (a subscription), create **no** endpoint and go to step 13: the profiles run on the ambient login.

Create one endpoint per provider the owner named, with `POST /api/endpoints` (administrator token). Body fields:
`label` (required), `baseUrl`, `protocols` (any of `anthropic-messages`, `openai-chat`, `openai-responses`,
`ollama-native`), `serverKind` (`generic`, `ollama`, `llama_server`), `defaultModel`, `canAgent`, `canRaw`,
`allowRemote` (false by default: an endpoint on a non-loopback host is not probed unless true). See
[Endpoints and credentials](endpoints-and-credentials.md) for credential custody, pools, and launch recipes.

**Prefer credential rows over the legacy endpoint `token`.** For a personal key, create a `machine_local`
credential using an `env:NAME` reference: only the variable **name** goes in the API request, and the key must be
available to the process that spawns the harness. For a shared or pooled key, an admin creates a `server_held`
credential; its secret is kept in kaarne's per-machine provider secret file, not the database. API responses expose
`secretSet`, not the secret. Do not paste a key into the endpoint body, this document, or a command line. Select
the resulting `credentialId` at launch. [ApiRoutes.cpp:1375-1427](../src/kaarne/Mcp/ApiRoutes.cpp#L1375-L1427),
[ApiRoutes.cpp:28719-28827](../src/kaarne/Mcp/ApiRoutes.cpp#L28719-L28827)

**12a. Anthropic API**

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
$h = @{ Authorization = "Bearer $env:KAARNE_TOKEN" }
$body = @{ label = 'Anthropic'; baseUrl = 'https://api.anthropic.com'; protocols = @('anthropic-messages'); serverKind = 'generic'; defaultModel = 'claude-sonnet-5-5' } | ConvertTo-Json -Compress
$r = Invoke-RestMethod -Method Post -Uri "http://127.0.0.1:$Port/api/endpoints" -Headers $h -ContentType 'application/json' -Body $body
$credential = @{ storageKind = 'machine_local'; ref = 'env:ANTHROPIC_API_KEY_ALICE'; label = 'Alice Anthropic'; principalId = $AlicePrincipalId } | ConvertTo-Json -Compress
$c = Invoke-RestMethod -Method Post -Uri "http://127.0.0.1:$Port/api/endpoints/$($r.endpointId)/credentials" -Headers $h -ContentType 'application/json' -Body $credential
"label=$($r.label) protocols=$($r.protocols -join ',') serverKind=$($r.serverKind) tokenSet=$($r.tokenSet) credentialId=$($c.credentialId)"
```

Set `$AlicePrincipalId` to the intended principal's numeric ID before running this example. Arrange for the
spawning machine to have `ANTHROPIC_API_KEY_ALICE` set through its secret manager. The Anthropic URL is
**host-only**: Claude Code appends `/v1/messages`, so the API refuses a `baseUrl` ending in that path (400).
[HarnessRegistry.cpp:233-249](../src/kaarne/Orchestrator/HarnessRegistry.cpp#L233-L249)

Expected output includes `tokenSet=False` and a `credentialId` (no key value).

**12b. OpenAI-compatible API** (OpenAI, a gateway; change `baseUrl` and `defaultModel` to the provider's;
the base URL is the **host only**, `https://api.openai.com`, with no `/v1`)

`POST`/`PATCH /api/endpoints` answer `400 bad_request` for a `baseUrl` whose path ends in `/v1`, `/v1/messages`,
`/v1/chat/completions` or `/api` (case-insensitive; trailing slashes, query and fragment ignored): "baseUrl must be the
host only, without a path like /v1 (the client appends its own)". A host with another path (for example a
gateway mounted under `/openai`) is accepted; a provider whose only root ends in one of those four paths cannot be
registered by URL. [EndpointStore.cpp `endpoint_base_url_error`](../src/kaarne/Storage/EndpointStore.cpp#L239-L267)

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
$h = @{ Authorization = "Bearer $env:KAARNE_TOKEN" }
$body = @{ label = 'OpenAI-compatible'; baseUrl = 'https://api.openai.com'; protocols = @('openai-chat'); serverKind = 'generic'; defaultModel = 'gpt-5' } | ConvertTo-Json -Compress
$r = Invoke-RestMethod -Method Post -Uri "http://127.0.0.1:$Port/api/endpoints" -Headers $h -ContentType 'application/json' -Body $body
$credential = @{ storageKind = 'machine_local'; ref = 'env:OPENAI_API_KEY_ALICE'; label = 'Alice OpenAI'; principalId = $AlicePrincipalId } | ConvertTo-Json -Compress
$c = Invoke-RestMethod -Method Post -Uri "http://127.0.0.1:$Port/api/endpoints/$($r.endpointId)/credentials" -Headers $h -ContentType 'application/json' -Body $credential
"label=$($r.label) protocols=$($r.protocols -join ',') serverKind=$($r.serverKind) tokenSet=$($r.tokenSet) credentialId=$($c.credentialId)"
```

Set `OPENAI_API_KEY_ALICE` on the spawning machine through its secret manager. Expected output includes
`tokenSet=False` and a `credentialId` (no key value).

**12c. Ollama on this machine** (create it only if Ollama is running: `Invoke-RestMethod http://127.0.0.1:11434/api/version`
answers; `defaultModel` must be a model `ollama list` shows; no token)

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
$h = @{ Authorization = "Bearer $env:KAARNE_TOKEN" }
$body = @{ label = 'Ollama'; baseUrl = 'http://127.0.0.1:11434'; protocols = @('ollama-native'); serverKind = 'ollama'; defaultModel = 'qwen3:8b' } | ConvertTo-Json -Compress
$r = Invoke-RestMethod -Method Post -Uri "http://127.0.0.1:$Port/api/endpoints" -Headers $h -ContentType 'application/json' -Body $body
"label=$($r.label) protocols=$($r.protocols -join ',') serverKind=$($r.serverKind) tokenSet=$($r.tokenSet) id-length=$($r.endpointId.Length)"
```

Expected output: `label=Ollama protocols=ollama-native serverKind=ollama tokenSet=False id-length=32`

**12d. llama-server on this machine** (create it only if `llama-server` is running: `Invoke-WebRequest -UseBasicParsing http://127.0.0.1:8080/health`
answers; no token)

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
$h = @{ Authorization = "Bearer $env:KAARNE_TOKEN" }
$body = @{ label = 'llama-server'; baseUrl = 'http://127.0.0.1:8080'; protocols = @('openai-chat'); serverKind = 'llama_server'; defaultModel = 'local' } | ConvertTo-Json -Compress
$r = Invoke-RestMethod -Method Post -Uri "http://127.0.0.1:$Port/api/endpoints" -Headers $h -ContentType 'application/json' -Body $body
"label=$($r.label) protocols=$($r.protocols -join ',') serverKind=$($r.serverKind) tokenSet=$($r.tokenSet) id-length=$($r.endpointId.Length)"
```

Expected output: `label=llama-server protocols=openai-chat serverKind=llama_server tokenSet=False id-length=32`

If any of these differs: stop and report. `Invoke-RestMethod` errors show the status; `400 bad_request` names the
field (`endpoint protocol must be one of ...`, `an endpoint needs a label`).

**Optional, 12e: make the roster use an endpoint.** Seeded profiles use the ambient default. To point every
profile at the endpoint labelled `Anthropic` (use any label you created):

<!-- noexec -->
```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
$h = @{ Authorization = "Bearer $env:KAARNE_TOKEN" }
$all = Invoke-RestMethod -Uri "http://127.0.0.1:$Port/api/endpoints" -Headers $h
$ep  = ($all | Where-Object { $_.label -eq 'Anthropic' }).endpointId
foreach ($p in 'Chief','Overseer','Planner','Implementer','Senior Implementer','Investigator','Senior Investigator','Verifier') { kaarne --edit-agent-profile $Workspace $p --endpoint $ep }
```

### Step 13. `kaarne doctor` must be green

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
kaarne doctor --port $Port --project-root $Project
"exit=$KaarneExit"
```

Expected output:

```text
kaarne doctor -- kaarne 1.4.0-beta
  [ ok ] binaries           kaarne.exe, kaarne-index.exe, kaarne-interrupt-helper.exe, kaarne-agent-host.exe in <INSTALL>\current
  [ ok ] web_root           <INSTALL>\current\web (from exe_dir)
  [ ok ] home               <KAARNE_HOME> (from <KAARNE_HOME-SOURCE>)
  [ ok ] config             <KAARNE_HOME>\config.json readable; keys: build_root, cache_root, worktrees_root
  [ ok ] database           <DATABASE> (from --project-root; schema v<SCHEMA>, opened read-only)
  [ ok ] daemon             running on 127.0.0.1:<PORT> (port from --port), version 1.4.0-beta, pid <PID>
  [ ok ] agent_hosts        0 host(s) running, each backed by a running session row; no orphan hosts, no orphan spool files; no stale .old-* images
  [ ok ] admins             1 active admin principal(s)
  [ ok ] project_mcp_json   <PROJECT>\.mcp.json registers the kaarne server (http)
  [ ok ] project_claude_md  CLAUDE.md <kaarne> span v12
  [ ok ] project_hooks      .claude/settings.json registers the kaarne hooks
  [ ok ] profiles           main: 9 (Chief 1, Implementer 1, Investigator 1, Overseer 1, Planner 1, Senior Investigator 1, Senior_Implementer 1, Verifier 1, pre-Legal 1)
  [ ok ] briefs             <PROJECT>\.kaarne\briefs: 2 brief(s); all 0 ref(s) the profiles name are present
  <ENDPOINTS-LINE>
all checks passed: 14 ok, 0 warn, 0 failed, 0 skipped
exit=0
```

`<KAARNE_HOME>` is `%USERPROFILE%\.kaarne` (source text `default`) or the scratch `KAARNE_HOME` (source text
`KAARNE_HOME`); `<PID>` is the daemon's process id. The database line names where its path came from the same way: `--project-root`
(the flag decides, unless `KAARNE_REPO_ROOT` or a private `KAARNE_HOME` is set, which are named instead). The `<ENDPOINTS-LINE>` is the last line and depends on step 12:

- no endpoint created: `[skip] endpoints          no endpoints configured`, and the summary line reads
  `all checks passed: 13 ok, 0 warn, 0 failed, 1 skipped`.
- otherwise `[ ok ] endpoints          ` followed by one `<label>: <state>, credential: no` entry per endpoint,
  joined with `; `, in ASCII order of the labels (`Anthropic`, `Ollama`, `OpenAI-compatible`, `llama-server`).
  `<state>` is `remote and allow_remote is off, not probed` for the two cloud endpoints and
  `reachable (HTTP 200 on /api/version)` for Ollama / `reachable (HTTP 200 on /health)` for llama-server.
  Example with 12a-12b only:
  `[ ok ] endpoints          Anthropic: remote and allow_remote is off, not probed, credential: no; OpenAI-compatible: remote and allow_remote is off, not probed, credential: no`
  Example with 12a-12d (the two local servers running):
  `[ ok ] endpoints          Anthropic: remote and allow_remote is off, not probed, credential: no; Ollama: reachable (HTTP 200 on /api/version), credential: no; OpenAI-compatible: remote and allow_remote is off, not probed, credential: no; llama-server: reachable (HTTP 200 on /health), credential: no`

`credential: no` is the normal reading for the endpoints made in step 12: doctor counts credential rows, and the
inline `token` of step 12 is stored separately (the API shows it as `tokenSet`). The summary line is `all checks
passed: <N> ok, <W> warn, 0 failed, <M> skipped` (`<W>` counts the `[warn]` lines; a warning does not fail doctor); any other first word means a failure.

The counts above are for a data root that has a `config.json` (written by `kaarne setup` or the dashboard). On a fresh install
with `KAARNE_SKIP_SETUP=1` and no setup yet there is none, the `config` line reads `[skip] config  no config.json in <KAARNE_HOME> (every setting at its default)`,
and the summary has one more skipped and one fewer ok than the counts quoted for a configured root (a fresh VM run with no project wired printed `18 ok, 0 warn, 5 failed, 3 skipped`).

If it differs: stop and report the failing line(s). Each `[FAIL]` line is followed by a `fix:` line; section 10
lists the five most likely failures with their exact lines.

### Step 14. First round trip from the agent's own harness

A `ping` proves the whole MCP path (project file, token, daemon). Do **A** first (it needs no harness), then the
harness check for the agent you are.

**14a. Harness-independent check (MCP over HTTP).**

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
$h = @{ Authorization = "Bearer $env:KAARNE_TOKEN"; Accept = 'application/json, text/event-stream' }
$u = "http://127.0.0.1:$Port/mcp"
$ping = Invoke-RestMethod -Method Post -Uri $u -Headers $h -ContentType 'application/json' -Body '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"ping","arguments":{}}}'
"ping: isError=$($ping.result.isError) pong=$($ping.result.structuredContent.pong) message=$($ping.result.structuredContent.message) version=$($ping.result.structuredContent.version)"
$search = Invoke-RestMethod -Method Post -Uri $u -Headers $h -ContentType 'application/json' -Body '{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"search","arguments":{"query":"kaarne","scope":"all"}}}'
"search: isError=$($search.result.isError) text=$($search.result.content[0].text.Trim())"
```

Expected output:

```text
ping: isError=False pong=True message=pong version=1.4.0-beta
search: isError=False text=0 hit(s) for "kaarne":
```

(`0 hit(s)` is right: nothing is indexed yet.)

**14b. Claude Code.** From the project folder, with `KAARNE_TOKEN` in the environment (step 5), run Claude Code
non-interactively and ask it to call the tool. Claude Code exposes the kaarne tools as `mcp__kaarne__<tool>`:

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
Set-Location -LiteralPath $Project
$o = $null | claude -p 'Call the mcp__kaarne__ping tool once and reply with only the value of its message field.' --allowedTools mcp__kaarne__ping 2>&1 | ForEach-Object { "$_" }
"claude-ping=$((($o -join "`n").Trim()) -eq 'pong')"
```

Expected output: `claude-ping=True`

Interactive Claude Code asks once to approve the project's `kaarne` MCP server (`claude mcp list` shows it as
`kaarne: http://127.0.0.1:<PORT>/mcp (HTTP) - ⏸ Pending approval` until then); approving is a decision for the
person at the keyboard, and the `-p` form above does not need it. After approval, the agent calls
`mcp__kaarne__ping` and `mcp__kaarne__search(query="kaarne", scope="all")` like any other tool; if the tools are
deferred, load them with `ToolSearch(query="select:mcp__kaarne__ping,mcp__kaarne__search")` first.

**14c. Codex.** Codex reads the kaarne server from the project's `.codex\config.toml` (step 10) once the project
is trusted; the check that works with or without trust passes the same keys on the command line, so it proves the
Codex + kaarne side on its own. From the project folder:

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
Set-Location -LiteralPath $Project
$o = $null | codex exec --skip-git-repo-check -c "mcp_servers.kaarne.command='$Kaarne'" -c "mcp_servers.kaarne.cwd='$Project'" -c "mcp_servers.kaarne.env.KAARNE_PROJECT_ROOT='$Project'" -c "mcp_servers.kaarne.env.KAARNE_REPO_ROOT='$DataHolder'" -c "mcp_servers.kaarne.env.KAARNE_HOME='$KaarneHome'" -c "mcp_servers.kaarne.tools.ping.approval_mode='approve'" 'Call the kaarne ping MCP tool once and reply with only the value of its message field.' 2>&1 | ForEach-Object { "$_" }
"codex-ping=$($o -contains 'pong')"
```

Expected output: `codex-ping=True`

(The `$null |` keeps `codex exec` from waiting on standard input.)

To check the file route after the owner has trusted the project, run the same `codex exec` without the `-c`
options; it prints `codex-ping=True` too. If Codex instead says the tool "isn't available", the project is not trusted yet
(or step 10 did not write the file).

If it differs: stop and report. When 14a passes and 14b/14c do not, the daemon is fine and the harness wiring
is not (step 9a / step 10, `KAARNE_TOKEN` missing from the harness's environment, project not trusted).

**The install is complete when steps 1-9 (including 8b) and 11-14a printed exactly the expected output and
`kaarne doctor` exited 0.**

## 7. The other roles

- **client** (this machine runs no daemon): run step 1, then step 2-3 (install), then step 9a with
  `--url http://<SERVER-HOST>:<PORT>`. Set `KAARNE_TOKEN` (a token minted on the server with
  `kaarne --add-principal <slug> [--admin]`) in the user environment first; the server operator gives it to the
  owner, never in a file. Then step 13 with `--port <server port>` (the `daemon` line then reads *not running* if the
  server is another host: that is expected for a client, the other lines must be ok) and step 14.
- **local** (no daemon, no token; the agent starts kaarne itself over stdio): not part of this document, which
  installs and checks a daemon. `kaarne setup --yes --role local` writes the project's `.mcp.json` itself (it also
  works on a project that has none); this document does not run or check it. If the owner asks for the local role:
  stop and report.
- **dashboard**: the dashboard is served by the daemon at `http://127.0.0.1:<PORT>/`; sign in with a token. The
  optional desktop shell (`kaarne-desktop.exe`, not in this zip; a source build is `build action=build targets=["desktop"]`, which
  leaves it and its sha stamp in `<build root>\desktop`, see `docs/build-test-scopes.md` section 9b) is put next to `kaarne.exe`, then
  `kaarne setup --yes --role dashboard --project-root $Project`.
- **model-host**: not part of this install. `kaarne.exe model-host detect` shows what the machine offers; the
  `docs/model-host.md` in the source repository covers `run`, `status`, `stop` and `register`, and, for Linux and
  WSL, the systemd `--user` unit (`service/systemd/kaarne-model-host.service` in the package).

## 8. Upgrade

Upgrading is: stop the daemon, back up the database, run the installer with the new package, start the daemon,
check. The running daemon **must be stopped first**: the installer deletes and re-creates the version folder it
installs into, and a running `kaarne.exe` cannot be deleted (the installer then stops with an error and leaves a
half-removed folder; recover with section 10, "Upgrade failed because the daemon was running"). The database, the
roots, `config.json`, the token and every project file are kept.

**8.1 Stop the daemon** (the old binary, on the port from step 1):

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
kaarne --stop --port $Port
"exit=$KaarneExit"
```

Expected output:

```text
kaarne --stop: this request is logged in <KAARNE_HOME>\daemon-control.log
kaarne --stop: stop command sent to the daemon on port <PORT> (pid(s) <PID>), waiting up to 30 s for it to exit ...
[<UTC> pid=<PID> tid=<TID>] stop-command-received transport=http port=<PORT>
[<UTC> pid=<PID> tid=<TID>] stopped transport=http reason=stop-command
[<UTC> pid=<PID> tid=<TID>] shutdown-complete transport=http reason=stop-command exit_code=0 uptime=<N>s
kaarne --stop: the daemon on port <PORT> stopped -- stopped pid(s): <PID> (exit code 0); after <N> ms
exit=0
```

`<UTC>` is `YYYY-MM-DD HH:MM:SSZ`, `<PID>` and `<TID>` are the daemon's process id and thread id (numbers; the three
lines may carry different `<TID>` values), `<N>` is a number.

If it differs: stop and report. If it says no daemon is running on that port, the daemon is already stopped; go on.

**8.2 Back up the database** (the daemon is stopped):

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
kaarne --backup (Join-Path $Data 'backup-before-upgrade')
"exit=$KaarneExit"
```

Expected output:

```text
Database snapshot: <DATA>\backup-before-upgrade\kaarne-<YYYYMMDD>-<HHMMSS>.db
Memory export (<N> row(s), same-database restore only — see this function's own limitation note): <DATA>\backup-before-upgrade\kaarne-<YYYYMMDD>-<HHMMSS>-memories.json
exit=0
```

`<N>` is a number. The dash in the second line is the em dash of the reading rule at the top (`—` or `-` both
match). (The `.db` file is a consistent copy of the database; keep the folder until the upgrade is verified.)

kaarne also copies a SQLite database itself before it applies a schema step:
`<backup dir>\kaarne.db.pre-migration-v<OLD>-to-v<NEW>.bak` (`storage.backup.dir`, default `<DATA>\backups`; the two
newest are kept). The first start after an upgrade takes as long as that copy. If the copy fails, kaarne refuses to
start and leaves the database as it was; `KAARNE_SKIP_PRE_MIGRATION_BACKUP=1` goes on without one at your own risk.
The Postgres backend has no built-in copy: take your own before upgrading.

**Rolling back means restoring a copy.** A previous release refuses a database a newer one migrated: never
open a migrated database with an older binary. To go back, restore the pre-migration copy.

If it differs: stop and report; do not install over a database you could not back up.

**8.3 Install the new package.** Set `$NewZip` to the new `kaarne-<NEW-VERSION>-windows-x64.zip` the owner handed over (its
`.sha256` must sit beside it; use the `install.ps1` of the same release by setting `$InstallPs1` the same way), then:

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
$NewZip = '<ABSOLUTE PATH of the new kaarne-NEW-VERSION-windows-x64.zip>'
$expected = ((Get-Content -Path "$NewZip.sha256" -TotalCount 1) -split '\s+')[0].ToLowerInvariant()
$actual   = (Get-FileHash -Algorithm SHA256 -Path $NewZip).Hash.ToLowerInvariant()
"zip=$(Split-Path -Leaf $NewZip)"
"sha256-match=$([bool]$expected -and ($expected -eq $actual))"
powershell.exe -NoProfile -ExecutionPolicy Bypass -File $InstallPs1 -Source $NewZip 2>&1 | ForEach-Object { "$_" }
"exit=$LASTEXITCODE"
kaarne --version
(Get-ChildItem -Path (Join-Path $Install 'versions') | ForEach-Object Name | Sort-Object) -join ','
```

Expected output:

```text
zip=kaarne-<NEW-VERSION>-windows-x64.zip
sha256-match=True
==> Installing kaarne from local source <NEW-ZIP> into <INSTALL>
==> Verifying checksum
==> Checksum OK (<SHA256>)
==> Unpacking <NEW-ZIP>
==> Installing into <INSTALL>\versions\<NEW-VERSION>
==> Verifying the installed binary: <INSTALL>\current\kaarne.exe --version
==> Verified: kaarne <NEW-VERSION> (<COMMIT>, built <UTC>)
==> KAARNE_SKIP_PATH=1 set - leaving the user PATH alone
==> Installed kaarne <NEW-VERSION> to <INSTALL>\current
==> KAARNE_SKIP_SETUP=1 set - skipping kaarne setup. Run it yourself with: kaarne.exe setup
exit=0
kaarne <NEW-VERSION> (<COMMIT>, built <UTC>)
<OLD-VERSION>,<NEW-VERSION>
```

`<NEW-VERSION>` is the version in the new zip's name (for example `1.4.1-beta`); the last line lists the version
folders in `<INSTALL>\versions` in ascending order, `<OLD-VERSION>` being the one you upgraded from (every release you installed stays there; delete the old ones
with `Remove-Item -Recurse -Force` on a folder other than `current`'s target when you no longer need them).
`kaarne --version` must print `<NEW-VERSION>`.

If it differs: stop and report. Do not start the daemon from a half-installed folder.

**8.4 Start the daemon and verify**: run step 7 (`kaarne --detach --port $Port`), step 8 (`version=` now reads the
new version; `schema=` may be higher; `migrationsPending=False`) and step 13 (`kaarne doctor` green). Nothing in
steps 4-6 and 9-12 is repeated: they are already in the database and the project.

## 9. Not supported in 1.4.0-beta

- Linux: packaged as a tarball (`kaarne-<version>-linux-<arch>.tar.gz`) with its own guide, `docs/install-linux.md`, which ships as that
  tarball's `INSTALL.md`; agent sessions on Linux are not covered by it. macOS is not supported at all. A model host on Linux runs under the shipped systemd `--user` unit (the
  supervisor; `--detach` and `--stop` also exist on Linux, for a machine without a user
  systemd): see the Linux subsection of `docs/model-host.md` (section 3).
- Windows service (`--service`): not available. The daemon runs with `--detach` and stops with `--stop`; to start it at log-on,
  create a Scheduled Task running `kaarne.exe --detach --port <PORT>` as the same user.
- Signatures: the package carries a SHA-256 for integrity only, no code signature.
- Anonymous or token-based download: the owner hands the files over; the installer has a download mode that is
  not usable for this private release.
- ARM64 Windows.
- A second daemon on the same project database.
- Any storage backend other than SQLite. `postgres` is recognised and refused ("not available in this build");
  the driver is a separate, not yet shipped piece of work (section 11).

## 10. Troubleshooting

Each entry gives the symptom, the **exact `kaarne doctor` line** that names it, the cause and the fix. After any
fix, re-run `kaarne doctor` (step 13) and, if it is green, carry on from the step you were at. `kaarne doctor` prints
a `fix:` line under every `[FAIL]` line; the fixes below are the same actions written out for this install. Paths in
the lines below are per-run values.

### 10.1 Helper missing (`kaarne-interrupt-helper.exe` not beside `kaarne.exe`)

```text
  [FAIL] binaries           missing in <DIR>: kaarne-interrupt-helper.exe
                            fix: install kaarne.exe, kaarne-index.exe, kaarne-interrupt-helper.exe, kaarne-agent-host.exe side by side in one directory (the release archive layout)
```

(The file name may be followed by a note naming an alternative file name for the same program; it does not change the fix.)

Cause: `kaarne.exe` is being run from a folder that does not hold the helper (it was copied out of the install
folder, or the package is incomplete). Without the helper, sessions cannot be interrupted. Fix: always call
`<INSTALL>\current\kaarne.exe`; if the helper is genuinely missing from `<INSTALL>\versions\1.4.0-beta`, stop the
daemon (8.1) and run steps 2-3 again with the owner's zip; if step 3's file list still lacks the helper, the zip is
wrong: report.

### 10.2 Web root not found (the dashboard is not served)

```text
  [FAIL] web_root           web root: not found; dashboard not mounted. Looked at: (1) KAARNE_WEB_ROOT=(unset), (2) <CWD>\web (cwd ./web), (3) <EXE-DIR>\web (<exe dir>/web)
                            fix: install web/ beside the executable, or set KAARNE_WEB_ROOT to the dashboard directory
```

and, when `KAARNE_WEB_ROOT` is set to something that is not a folder:

```text
  [FAIL] web_root           web root: KAARNE_WEB_ROOT=<VALUE> is not a directory; dashboard not mounted
                            fix: install web/ beside the executable, or set KAARNE_WEB_ROOT to the dashboard directory
```

Cause: `kaarne.exe` runs from a folder without `web\` next to it, or `KAARNE_WEB_ROOT` points nowhere. Fix: run
`<INSTALL>\current\kaarne.exe` (its `web\` sits beside it) and make sure `KAARNE_WEB_ROOT` is not set in the
environment that starts the daemon (`Remove-Item Env:KAARNE_WEB_ROOT`); then stop and start the daemon (8.1, step 7).

### 10.3 Port busy (the daemon will not start)

`kaarne --detach` prints (the `server.log` excerpt is from the daemon's own log):

```text
kaarne --detach: the daemon (pid <PID>) exited with code 1 before it served /api/status
---- daemon stdout/stderr (<KAARNE_HOME>\daemon-stdout.log), since launch:
  [<UTC>] kaarne --detach (parent pid <PID>) launching the detached daemon for port <PORT>
---- server.log (<DATA-ROOT>\logs\recent\server.log), since launch:
  ...
  [<UTC> pid=<PID> tid=<TID>] stopped transport=http reason=bind_error bind=127.0.0.1:<PORT>
  [<UTC> pid=<PID> tid=<TID>] shutdown-complete transport=http exit_code=1 uptime=0s
```

and `kaarne doctor` shows (doctor cannot tell a busy port from a daemon that is simply not running; the
`bind_error` line above is the evidence):

```text
  [FAIL] daemon             not running on 127.0.0.1:<PORT> (port from --port)
                            fix: start it: kaarne --detach --port <PORT>
```

(If instead `kaarne --detach` prints `kaarne --detach: already running (pid <PID>) on port <PORT> -- daemon-process.json
names a live daemon on this port; nothing started.`, a kaarne daemon of this home is already running there: that is
fine, go on to step 8.)

Cause: another program listens on `<PORT>` (it appeared after step 1 chose the port). Do **not** stop it. See who
holds it, then move kaarne to a free port:

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
Get-NetTCPConnection -LocalPort $Port -State Listen | ForEach-Object { "port $Port is held by pid $($_.OwningProcess): $((Get-Process -Id $_.OwningProcess -ErrorAction SilentlyContinue).ProcessName)" }
```

Expected output (when something holds the port): `port <PORT> is held by pid <PID>: <PROCESS-NAME>`. No output means
nothing listens on it any more: start the daemon again (step 7).

Fix: set `$Port = <busy port + 1>` on a line **before** step 1's block and run step 1 again (it keeps that port when
it is free, otherwise takes the next free one); then run step 7, step 9a (it rewrites the URL in `.mcp.json`; the
wizard reports `will be updated`), step 8 and step 13. Anything that remembered the old port (the owner's
bookmarks, a Scheduled Task) must be told the new one.

### 10.4 No administrator principal

```text
  [FAIL] admins             0 active admin principals
                            fix: kaarne --add-principal <slug> --admin (prints its token once)
```

and the wizard stops with `kaarne setup: the server has no principals yet` (followed by the instruction to mint one
with `kaarne --add-principal <slug> --admin` and re-run setup). Cause: step 5 was skipped or failed. Fix: run step
5, then step 6 (`--set-member` only; the workspace and repo already exist) and step 9a again.

### 10.5 Endpoint unreachable

```text
  [FAIL] endpoints          <LABEL>: unreachable (Could not establish connection), credential: no; ...
                            fix: start the server behind <LABEL>, or fix its base URL in Settings > Endpoints
```

The detail line lists every endpoint with its state; the failing ones read `unreachable (...)` or
`unhealthy (HTTP 5xx on <path>)`, and the label is the one given in step 12. Cause: the model server behind a local
endpoint (Ollama on `11434`, llama-server on `8080`) is not running, or the base URL is wrong. Fix: start the server
and re-run step 13; or remove the endpoint you do not use:

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
$h  = @{ Authorization = "Bearer $env:KAARNE_TOKEN" }
$all = Invoke-RestMethod -Uri "http://127.0.0.1:$Port/api/endpoints" -Headers $h
$ep  = $all | Where-Object { $_.label -eq 'Ollama' }
if ($ep) { Invoke-RestMethod -Method Delete -Uri "http://127.0.0.1:$Port/api/endpoints/$($ep.endpointId)" -Headers $h | Out-Null; 'endpoint-removed=Ollama' } else { 'endpoint-removed=none' }
```

Expected output: `endpoint-removed=Ollama` (change the label to the endpoint you want gone). A cloud endpoint
(`Anthropic`, `OpenAI-compatible`) is never probed: its entry reads `remote and allow_remote is off, not probed`.

### 10.6 Other doctor lines you may meet

| Line (shape) | Meaning and fix |
| --- | --- |
| `[FAIL] database           missing: %USERPROFILE%\.kaarne\kaarne.db` | The daemon / admin commands ran with a `KAARNE_PROJECT_ROOT`, `KAARNE_REPO_ROOT` or `KAARNE_HOME` this shell does not have, or step 6 never ran. Re-run step 1, then the missing steps. |
| `[FAIL] profiles           main: 0 -- 0 profiles in main` | Step 11 was not run. |
| `[FAIL] briefs             missing: <PROJECT>\.kaarne\briefs` | Step 9b was not run. Run step 9b. |
| `[FAIL] project_mcp_json` / `project_claude_md` / `project_hooks` | Step 9a was not run, or ran against another folder. Re-run step 9a. |
| `[FAIL] agent_hosts        1 orphan host(s) (alive, no running session row): pid <PID> (kaarne-agent-host.exe)` | A host process no running session row names (a leftover of a crashed or abandoned session). Confirm it is not wanted (`kaarne orchestrator processes`), then stop that exact PID. Orphan spool files are listed the same way (delete them from `<KAARNE_HOME>\agent-spool`); `stale image(s)` are old `kaarne-agent-host.exe.old-*` files no host runs any more - safe to delete. |
| `[FAIL] daemon` with a version different from `kaarne --version` | An older daemon is still running: stop it (8.1) and start the new one (step 7). |

### 10.7 Lost or leaked token

A token cannot be shown again. If the token was lost (the PowerShell process ended before step 5 stored it, or
`token-length=0`), or appeared in plain text anywhere, replace it: create a second administrator, store its token,
and revoke the first with the new one. The daemon must be running (step 7). Run this block once; it does not print
the token:

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
$out  = kaarne --add-principal admin-2 --admin --label 'Replacement admin'
$code = $KaarneExit
$line = @($out | Where-Object { $_ -match '^\s{2}[0-9a-f]{64}\s*$' })
$revoked = $false
if ($code -eq 0 -and $line.Count -eq 1) {
    $env:KAARNE_TOKEN = $line[0].Trim()
    if ($PersistToken) { [Environment]::SetEnvironmentVariable('KAARNE_TOKEN', $env:KAARNE_TOKEN, 'User') }
    kaarne --set-member $Workspace admin-2 --role maintainer
    $r = Invoke-RestMethod -Method Post -Uri "http://127.0.0.1:$Port/api/principals/admin/revoke" -Headers @{ Authorization = "Bearer $env:KAARNE_TOKEN" }
    $revoked = [bool]$r.revokedAt
}
"exit=$code token-length=$($env:KAARNE_TOKEN.Length) old-admin-revoked=$revoked"
```

Expected output:

```text
"admin-2" is now maintainer in workspace "main".
exit=0 token-length=64 old-admin-revoked=True
```

The old token no longer works; the new one is in `KAARNE_TOKEN` (and in the user environment variable in a real
install). `kaarne --list-principals` then shows `admin` with a `(revoked <date>)` tag. Re-run step 13 (the `admins`
line then counts `1 active admin principal(s)`). The project files hold only `${KAARNE_TOKEN}`, so they need no
change. (`kaarne --remove-principal <slug>` deletes a principal outright but fails once that principal has
authored endpoints or profiles, which is why this recovery revokes instead.)

### 10.8 The upgrade failed because the daemon was running

Running the installer while `kaarne.exe` is running stops with the error below (the path is the version folder being
replaced). PowerShell wraps this error text at the width of the console, so the first line may be broken across
several lines at a different place than shown, and the wrapped pieces carry the same words; compare it as running
text, and the `exit=1` line exactly:

```text
Remove-Item : Cannot remove item <INSTALL>\versions\<VERSION>\kaarne.exe: Access to the path 'kaarne.exe' is denied.
At <install.ps1>:187 char:34
...
exit=1
```

The version folder is left half-deleted and `<INSTALL>\current` still points at it. Fix: stop the daemon (8.1) and
run the installer step again with the same zip; it removes what is left and installs a complete folder. Never start
the daemon from the half-deleted folder.

## 11. Storage: SQLite (the default) and PostgreSQL (not in this build yet)

Kaarne keeps all its data in one database. In this build that database is SQLite, it is the default, and there is
**nothing to decide**: no storage flag exists on `kaarne setup --yes`, no setting needs writing, and step 8b is the
whole check. Read the rest of this section only when step 8b differs, when the owner asks for PostgreSQL, or when
`kaarne storage check` is red.

### 11.1 The settings (all optional)

The settings live under the key `storage` in `<KAARNE_HOME>\config.json`. Nothing writes that key unless you run
`kaarne --set-storage`; an absent key means SQLite. Each setting follows the same rule as every other kaarne setting:
an environment variable wins over `config.json`, which wins over the default.

| Setting (`config.json`) | Default | Environment override | Meaning |
| --- | --- | --- | --- |
| `storage.backend` | `sqlite` | `KAARNE_STORAGE_BACKEND` | `sqlite` or `postgres` (any case). Any other value is an error, never a guess. |
| `storage.dsn` | none | `KAARNE_STORAGE_DSN` | PostgreSQL only: a libpq keyword/value string or URI **without a password**. |
| `storage.schema` | `<DEFAULT-SCHEMA>` | `KAARNE_STORAGE_SCHEMA` | PostgreSQL only: the schema kaarne uses (the default, `<DEFAULT-SCHEMA>`, is a name built from the product name and a `{project}` token, which is replaced per project folder). Letters, digits, `_`, at most 63 characters. |
| `storage.password_env` | `KAARNE_STORAGE_PASSWORD` | none | PostgreSQL only: the **name** of the environment variable that holds the database password. |
| `storage.pool.readers` | `4` | none | Read connections (0-64). SQLite ignores it for an in-memory database. |

The password itself is never a setting. It exists only as the value of the environment variable named by
`storage.password_env` (or in libpq's own `PGPASSWORD` / `.pgpass`), supplied by the owner's secret store.
`kaarne --set-storage` has no flag that takes a password and refuses a DSN that contains one (11.3).
`kaarne storage check` never prints a secret.
Moving data between backends (e.g. SQLite to PostgreSQL) is `kaarne storage export` then `kaarne storage import`: see 11.7.

### 11.2 `kaarne storage check`: what each field means

`kaarne storage check --json` is the one validation entry point (the same data is served read-only at
`GET /api/storage`). Without `--json` it prints the same facts as tab-separated lines (`backend<TAB>sqlite`, ...)
and writes any error to the error stream as `kaarne storage check: <error>`. Exit code 0 means reachable **and**
writable; 1 means not.

| Field | Meaning |
| --- | --- |
| `backend` | The backend in force (`sqlite`, `postgres`, or the unknown text you supplied). |
| `source` | Where `backend` came from: `default`, `config` (`config.json`) or `env`. |
| `reachable` | A connection to the database (SQLite: the file, or a place to create it) works. |
| `server_version` | The database engine's version (SQLite's library version). `null` when not reachable. |
| `schema_version` | kaarne's schema number inside that database. `0` on a fresh project whose database file the daemon has not created yet; the check never creates the file. `null` when not reachable. |
| `features` | What the backend can do: `fts` (full-text search), `returning`, `online_backup`, `read_pool`. All `true` on SQLite. |
| `writable` | kaarne can write to it. |
| `path` | SQLite only: the absolute database file. |
| `backup` | The automatic backups in force (section 11.6): `builtin` (`sqlite-online-copy`, or `none` when the backend has no built-in copy), then `enabled`, `interval_minutes`, `keep`, `dir` and `quiet_while_gate`, each as `{value, source}`. `command` shows only whether a command is set (`{set, source}`), never its text. Present whenever `backend` itself was recognised. |
| `error` | Present only on failure: the reason, in words. |

### 11.3 When the check is red, or a storage command is refused

Every message below was produced by the build this document was checked against, except where marked. Find the
text in `error` (or on the error stream), apply the fix, run `kaarne storage check --json` again, and carry on only
when it matches step 8b.

| What you see | Cause and one-line fix |
| --- | --- |
| `kaarne --set-storage: refused -- no admin principal exists (...)`, exit 77 | The administrator does not exist yet. Run step 5 (and step 6), then repeat. |
| `unknown storage backend "<X>" (from env KAARNE_STORAGE_BACKEND); expected "sqlite" or "postgres"` | The environment variable is set to something else. Fix: `Remove-Item Env:KAARNE_STORAGE_BACKEND`. |
| `unknown storage backend "<X>" (from config.json); ...` | `config.json` holds a bad value. Fix: `kaarne --set-storage sqlite`. |
| `storage backend "postgres" is not available in this build` | PostgreSQL was selected, but this build cannot run it. Fix: `kaarne --set-storage sqlite` (and `Remove-Item Env:KAARNE_STORAGE_BACKEND` if the `source` field says `env`). `kaarne doctor` shows the same text on its `database` line with the same fix, and the daemon refuses to start until it is fixed (11.4). |
| `could not read the schema version (is this a Kaarne database?): ... file is not a database` | `<DATABASE>` is not a kaarne database (wrong file, damaged, or encrypted). Do not delete it. Stop and report the path; the owner decides. |
| `cannot create the database: <DIR> is not writable` (text taken from the source, not run) | The folder holding the database is read-only for this user. Fix: run as the user that owns `<DIR>`, or give that user write access to it. |
| `kaarne --set-storage: set_storage: unknown storage backend "<X>" (expected "sqlite" or "postgres"); nothing written`, exit 1 | A typo in the backend name. Fix: use `sqlite` or `postgres`. |
| `... --dsn must not carry a password (use the env var named by --password-env, or libpq's PGPASSWORD/.pgpass); nothing written`, exit 1 | The DSN contained `password=` or `user:password@`. Fix: remove the password from the DSN and put it in the environment variable instead. |
| `... --password-env must be the NAME of an environment variable (letters, digits, '_'), never the password itself; nothing written`, exit 1 | You passed a value (or something with spaces) where a variable name belongs. Fix: pass only the name, for example `KAARNE_STORAGE_PASSWORD`. If a real password was typed on a command line, it is burned: tell the owner. |
| `... --schema must be letters, digits, '_' and the {project} token (not starting with a digit, at most 63 characters); nothing written`, exit 1 | Fix: choose a plain identifier such as `kaarne_main`, or leave `--schema` out. |
| `usage: kaarne --set-storage <sqlite\|postgres> [...]`, exit 2 | A missing or unknown flag. Fix: use exactly the flags in 11.4. |

`kaarne --set-storage` merges: a flag you leave out keeps its earlier value, and `--dsn ''` clears the DSN. If
`KAARNE_STORAGE_BACKEND` is set in the shell, `--set-storage` prints a final `note` line saying the variable overrides
what was just stored.

### 11.4 PostgreSQL: recognised and refused today (the driver is not in this build)

**This build cannot run on PostgreSQL.** The settings are accepted and stored, so that an install written for
PostgreSQL can be prepared today, but every check refuses them, `kaarne doctor` goes red and the daemon refuses to
start while `postgres` is selected. Do not select it on a machine that must keep working. The SQLite install in
steps 1-9 is the supported path; the PostgreSQL driver (task T6 of the STORAGE-PORTABILITY plan) has not shipped. Everything under "When PostgreSQL
ships" below is the intended behaviour, not yet produced by any build, and says so.

**What this build prints today.** This block selects PostgreSQL, shows the refusal, and puts SQLite back. It leaves
`storage.backend` set to `sqlite` in `config.json`, so `"source"` reads `config` instead of `default` from now on
(harmless; step 8b accepts it). `db.example.com` is a placeholder host; nothing connects to it.

```powershell
. (Join-Path $env:TEMP 'kaarne-install-vars.ps1')
kaarne --set-storage postgres --dsn 'host=db.example.com port=5432 dbname=kaarne user=kaarne sslmode=require' --password-env KAARNE_STORAGE_PASSWORD
"exit=$KaarneExit"
kaarne storage check --json
"exit=$KaarneExit"
kaarne --set-storage sqlite
"exit=$KaarneExit"
kaarne storage check --json | Where-Object { $_ -match '"(backend|source|reachable|writable|error)"' }
```

Expected output (`<TAB>` is a tab character; `<DEFAULT-SCHEMA>` stands for the default schema name, which carries a `{project}` token, see the `storage.schema` row of the settings table):

```text
backend<TAB>postgres
dsn<TAB>host=db.example.com port=5432 dbname=kaarne user=kaarne sslmode=require
schema<TAB><DEFAULT-SCHEMA>
password_env<TAB>KAARNE_STORAGE_PASSWORD
pool_readers<TAB>4
exit=0
{
  "backend": "postgres",
  "source": "config",
  "reachable": false,
  "server_version": null,
  "schema_version": null,
  "features": {
    "fts": false,
    "returning": false,
    "online_backup": false,
    "read_pool": false
  },
  "writable": false,
  "backup": {
    "builtin": "none",
    "enabled": {
      "value": false,
      "source": "default"
    },
    "interval_minutes": {
      "value": 60,
      "source": "default"
    },
    "keep": {
      "value": 3,
      "source": "default"
    },
    "dir": {
      "value": "<BACKUP-DIR>",
      "source": "default"
    },
    "quiet_while_gate": {
      "value": true,
      "source": "default"
    },
    "command": {
      "set": false,
      "source": "default"
    }
  },
  "error": "storage backend \"postgres\" is not available in this build"
}
exit=1
backend<TAB>sqlite
dsn<TAB>host=db.example.com port=5432 dbname=kaarne user=kaarne sslmode=require
schema<TAB><DEFAULT-SCHEMA>
password_env<TAB>KAARNE_STORAGE_PASSWORD
pool_readers<TAB>4
exit=0
  "backend": "sqlite",
  "source": "config",
  "reachable": true,
  "writable": true,
```

(The `dsn` line is still shown after switching back: the stored DSN is kept, unused. `kaarne --set-storage sqlite --dsn ''`
clears it.) The last four lines keep the two-space indent of the JSON. If the third `exit=` is not `0`, or those lines differ, SQLite is not back in force: stop and
report. With `KAARNE_STORAGE_BACKEND` set in the environment, the block ends differently: see the `note` line in 11.3.

**When PostgreSQL ships: the three commands, one check.** Not runnable in this build. The database,
the database user and the password are the owner's; you are handed the host and names, and the password only as the
name of an environment variable.

1. Store the settings (the DSN has no password):

   ```powershell
   kaarne --set-storage postgres --dsn 'host=<HOST> port=5432 dbname=<DATABASE> user=<USER> sslmode=require' --password-env KAARNE_STORAGE_PASSWORD
   ```

2. Make sure the environment variable `KAARNE_STORAGE_PASSWORD` is set, by the owner's secret store, in the
   environment of the process that starts the daemon. Never print it, never write it into a file.
3. Run the check:

   ```powershell
   kaarne storage check --json
   ```

Expected (the shape this build already fixes; real values will be pasted here when the driver ships):

```text
{
  "backend": "postgres",
  "source": "config",
  "reachable": true,
  "server_version": "<POSTGRES-VERSION>",
  "schema_version": <SCHEMA>,
  "features": {
    "fts": true,
    "returning": true,
    "online_backup": <true|false>,
    "read_pool": true
  },
  "writable": true,
  "backup": { "builtin": "none", ... }
}
```

(The `backup` block has the same keys as in the refusal above. On PostgreSQL `builtin` is `none` and the timer is
off by default, see 11.6.)

There is no `path` key for PostgreSQL. The check is green exactly as for SQLite: `reachable` and `writable` both
`true`, no `error` key, exit 0. Then restart the daemon (`kaarne --stop --port <PORT>`, step 7) so that it opens
PostgreSQL; the daemon reads the setting only at start. Data already in the SQLite file is not copied across by this step; 11.7 moves it.

**When PostgreSQL ships: the three failures and their one-line fixes.** The `error` text will carry the database
server's own message, so match on the cause, not on the exact words. `reachable` and `writable` stay `false` and the
exit code is 1 in all three. These causes and fixes follow the design of the setting names above; they have not been
produced by a build yet and will be confirmed with real output when the driver ships.

| Failure | Cause and one-line fix |
| --- | --- |
| `reachable` is `false`; `error` says the host cannot be found, the connection is refused or it timed out | The host or port in the DSN is wrong, or the server does not accept connections from this machine. Fix: `kaarne --set-storage postgres --dsn 'host=<REACHABLE-HOST> port=<PORT> dbname=<DATABASE> user=<USER> sslmode=require'`, and ask the owner to allow this machine in the server's network and `pg_hba` rules. |
| `reachable` is `false`; `error` says password authentication failed (or no password was supplied) | The environment variable named by `password_env` is missing in the daemon's environment, holds a wrong value, or `user=` is wrong. Fix: have the owner set `KAARNE_STORAGE_PASSWORD` (or the name `kaarne --set-storage` printed on its `password_env` line) in the environment that starts the daemon, then run the check again. |
| the connection works but `error` says permission denied for the database or the schema; `writable` is `false` | The database user may not create or write the schema kaarne needs. Fix (run by the database owner, not by you): `GRANT CREATE ON DATABASE <DATABASE> TO <USER>;`. |

To go back to SQLite at any time: `kaarne --set-storage sqlite`, then step 8b.

### 11.5 The paragraph for the project's `CLAUDE.md` (`<kaarne>` block)

The `<kaarne>` section that `kaarne setup` writes into a project's `CLAUDE.md` is generated by the binary, so it is
not edited by hand. The paragraph below is the text of its **Storage** paragraph, which ships in the template from
section version 9 on (the `kaarne-section-version` line); re-run `kaarne setup` (or `kaarne claudemd`) to refresh an older copy.

> **Storage.** kaarne keeps its data in SQLite at `~/.kaarne/kaarne.db` (`%USERPROFILE%\.kaarne\kaarne.db` on Windows) by default; there is nothing to configure. To
> verify it run `kaarne storage check --json`: it is healthy when `"reachable": true`, `"writable": true`, there is no
> `error` key and the exit code is 0. PostgreSQL is not available in this build yet (it is recognised and refused): `kaarne --set-storage postgres
> --dsn '<dsn without password>' --password-env KAARNE_STORAGE_PASSWORD`, then the same check. Passwords are never
> typed on a command line or written to a file; only the name of the environment variable that holds one is. If the
> check is red, `kaarne doctor` repeats the reason on its `database` line with a `fix:` line.

### 11.6 Backups (`storage.backup.*`)

The daemon makes backups by itself. Each setting below is optional. They follow the rule from 11.1 (environment
variable > `config.json` > default) and live in `<KAARNE_HOME>\config.json` under `storage.backup`. A change applies
at the next run without a restart, whether it comes from the dashboard (Settings › Storage), a `config.json` edit
or an environment variable. The daemon reads environment variables only at start, though, so changing one needs a
restart.

| Setting (`config.json`) | Default | Environment override | Meaning |
| --- | --- | --- | --- |
| `storage.backup.enabled` | `true` on SQLite, `false` on PostgreSQL | `KAARNE_STORAGE_BACKUP_ENABLED` (`true`/`false`/`1`/`0`) | Turns the timer on or off. **Back up now** still works when the timer is off. |
| `storage.backup.interval_minutes` | `60` | `KAARNE_STORAGE_BACKUP_INTERVAL_MINUTES` | Minutes between runs, 1-10080. The next run starts this long after the previous run **ended**, so two runs never overlap. |
| `storage.backup.keep` | `3` | `KAARNE_STORAGE_BACKUP_KEEP` | How many of the newest copies stay in `dir` (0-1000). `0` keeps every copy. |
| `storage.backup.dir` | `backups` beside the database (`%USERPROFILE%\.kaarne\backups`) | `KAARNE_STORAGE_BACKUP_DIR` | Where copies go. A relative path is taken relative to the database's folder. |
| `storage.backup.quiet_while_gate` | `true` | `KAARNE_STORAGE_BACKUP_QUIET_WHILE_GATE` | While the machine-wide test-gate lock is held, a timer run waits (rechecked every minute, starts anyway after 30 minutes). **Back up now** never waits. |
| `storage.backup.command` | none | `KAARNE_STORAGE_BACKUP_COMMAND` | Optional. One command line (at most 4096 characters), run after each copy on SQLite, or as the whole backup on PostgreSQL. Typical use: copy the new file to a NAS or cloud bucket. |

**What one run does.**

- **On SQLite** the daemon copies the live database online into `dir\kaarne.db.backup-<YYYYMMDD-HHMMSS>.bak`, in one
  pass. A timer run is skipped when the database has not changed since the last copy. The new copy must then pass
  SQLite's `integrity_check`. If it fails, the copy is deleted and nothing older is removed. Only after the check
  passes are the oldest `kaarne.db.backup-*.bak` files beyond `keep` deleted. Retention never touches any other file
  in `dir`. While the copy is written it has the name `<copy name>.partial`, renamed to its `.bak` name only after
  the check passed; so a `.bak` is always a verified copy, and the dashboard never lists the unfinished one. A
  `.partial` left by a crash is removed when the next run starts.
- **On PostgreSQL** kaarne makes no copy. The database server owns its own backups (`pg_dump`, base backups), and the
  dashboard says so. The timer is off by default. If you set `command`, that command is the backup. With no
  command, **Back up now** is refused with "no backup method" (HTTP 409 `no_backup_method`). The daemon runs
  the command itself, on the same interval (when `enabled` is on) and with **Back up now**, and keeps no copies of
  its own, so `keep` does not apply. The default `dir` (the command's working directory and `KAARNE_BACKUP_DIR`) is
  `backups` in the folder a SQLite database would use (`%USERPROFILE%\.kaarne\backups`).
- **The command** runs through `cmd.exe /d /s /c` (Windows) or `/bin/sh -c` (POSIX), with `dir` as its working
  directory. Kaarne adds these environment variables:
  - `KAARNE_BACKUP_FILE`: the new copy, empty on PostgreSQL
  - `KAARNE_BACKUP_DIR`
  - `KAARNE_BACKUP_BACKEND`: `sqlite` or `postgres`
  - `KAARNE_BACKUP_TRIGGER`: `timer` or `manual`

  A run is successful only when the command exits with `0`. The last-backup status records the exit code and the
  last 4 KB of the command's output. A command still running after 60 minutes, or when the daemon stops, is killed
  together with its child processes. The command does not run when the copy itself failed.

**Where to see it.** These places show the backup state:

- `kaarne storage check --json` shows the effective values (the `backup` block, step 8b).
- `GET /api/storage/backup` serves the Settings › Storage card:
  - the settings, each with its `source`
  - whether a run is in progress and when the timer runs next
  - how many copies are in `dir`
  - the last result: when it ran, how long it took, the bytes copied, `integrity`, how many old copies were
    pruned, and the command's exit code and output tail

  Only administrators see the command text and its output.
- Two administrator actions are refused from any machine other than the daemon's own: changing a setting
  (`PUT /api/storage/backup`) and **Back up now** (`POST /api/storage/backup/run`). Every run also writes
  `periodic-backup started/finished/failed ...` lines to `server.log`. A timer run that does nothing still writes
  one line saying why: `periodic-backup skipped reason=disabled` or `reason=unchanged`.

**Upgrading from an earlier build.** Earlier builds kept 24 copies in `backups` beside the database.
With the default `keep` of 3, the first run after the upgrade deletes all but the 3 newest of them. It does so only
after its own new copy passed `integrity_check`. On a large database that frees a lot of disk. To keep more copies,
set `storage.backup.keep` (for example to `24`, the old behaviour) **before** starting the upgraded daemon.

### 11.7 Moving data between backends: `kaarne storage export` and `kaarne storage import`

These two commands copy everything kaarne holds out of the configured storage and into it again. They are how data
gets from SQLite to PostgreSQL (and back), and they double as a plain archive. Neither takes a token, and neither
needs a running daemon: **stop the daemon that uses the target before an import** (the import holds the write
transaction for its whole run). Neither takes a storage flag: they act on the storage that `kaarne storage check`
reports (environment variable > `config.json` > SQLite default, 11.1).

```text
kaarne storage export <dir|file.jsonl> [--json]
kaarne storage import <dir|file.jsonl> [--replace] [--json]
```

- A path ending in `.jsonl` is one file; anything else is a directory holding `manifest.json`, `tables/<table>.jsonl`
  and `search/<corpus>.jsonl`. The manifest is written last: a directory without it is an incomplete export and is
  refused.
- The manifest records its format (`kaarne-storage-export`), the schema version, the source backend, and a row count per table. Blobs are stored as
  base64. The search engine's own tables are not exported; the search documents are, and the import rebuilds the
  index on the target.
- `--json` prints the same facts as one JSON document instead of tab-separated lines.

**Export.** The source database must already exist. The destination must not exist or must be an empty directory;
otherwise nothing is written and the command exits 1 (`kaarne storage export: refusing to export into <PATH>: it exists
and is not an empty directory`). Expected output on a fresh project (`<TAB>` is a tab; 90 tables at schema version
121, with `kaarne_meta` 1, `principal` 1 and `workspace` 2 rows; the table count and schema version are those of your
build):

```powershell
kaarne storage export .\kaarne-export
"exit=$KaarneExit"
```

```text
exported<TAB><EXPORT-DIR>
database<TAB><DATABASE>
backend<TAB>sqlite
schema_version<TAB>121
tables<TAB>90
rows<TAB>4
search_documents<TAB>0
table<TAB>agent_permission_denial<TAB>0
table<TAB>agent_permission_request<TAB>0
... 88 more table<TAB><name><TAB><rows> lines, then four search<TAB><corpus><TAB><documents> lines
    (symbols, memories, work, file_lines)
exit=0
```

**Import.** The import runs in one transaction on the configured storage. When the target has no kaarne schema yet it
is created (for SQLite, the file too). It refuses, exit 1 and nothing written, in these cases:

| What you see (error stream) | Cause and one-line fix |
| --- | --- |
| `kaarne storage import: refused -- schema version mismatch: the export was written at schema version 120, OLDER than this Kaarne (schema version 121); ...` | The export came from an older kaarne. Open the source database once with this kaarne (it migrates), export it again, then import that. |
| `... the export was written at schema version 122, NEWER than this Kaarne (schema version 121); import it with a Kaarne at schema version 122` | Import with a kaarne at the same version as the export. |
| `kaarne storage import: refused -- the target database is not empty (2 table(s) differ from a fresh schema: principal=1, workspace=2); ... pass --replace to delete every row in it first` | The target already holds data. To overwrite it on purpose, repeat with `--replace`; otherwise point kaarne at an empty database. |
| `kaarne storage import: row count mismatch between the manifest and the export's rows (principal: manifest 1, export file 0); the import was rolled back, nothing was imported` | The export is damaged or was edited. Export again from the source. |

Before it commits, the import compares every table's row count and every search corpus's document count with the
manifest; any difference rolls everything back. Expected output of a successful import into a new SQLite database
(`created_schema` is `true` because the file did not exist; with `--replace` over existing data it prints
`created_schema<TAB>false` and `replaced<TAB>true`):

```powershell
kaarne storage import .\kaarne-export
"exit=$KaarneExit"
```

```text
imported<TAB><EXPORT-DIR>
database<TAB><DATABASE>
source_backend<TAB>sqlite
created_schema<TAB>true
replaced<TAB>false
schema_version<TAB>121
tables<TAB>90
rows<TAB>4
search_documents<TAB>0
table<TAB>agent_permission_denial<TAB>0
table<TAB>agent_permission_request<TAB>0
... the remaining table lines, then the four search lines, as in the export
exit=0
```

Neither command prints a password: on PostgreSQL the target is shown the way `kaarne storage check` shows it, and
the password is only the value of the environment variable that `storage.password_env` names (11.1). With `postgres`
selected on a build that cannot run it, both commands print the same refusal as the check
(`storage backend "postgres" is not available in this build`, exit 1).

**Recipe: SQLite to PostgreSQL.** It needs a build where step 3 below shows `reachable` and `writable` true (11.4 says
what this build does). The same kaarne version, so the same schema version, must run on both sides.

1. On the SQLite instance: `kaarne storage export .\kaarne-export`. Stop the daemon.
2. Store the PostgreSQL settings. The DSN carries no password; the password exists only as the environment variable
   `KAARNE_STORAGE_PASSWORD`, set by the owner's secret store in the environment of the shell that runs these
   commands and of the daemon:
   `kaarne --set-storage postgres --dsn 'host=<HOST> port=5432 dbname=<DATABASE> user=<USER> sslmode=require' --password-env KAARNE_STORAGE_PASSWORD`
3. `kaarne storage check --json`. Carry on only when it is green (11.4).
4. `kaarne storage import .\kaarne-export`. The PostgreSQL schema must be new or empty; the import creates the kaarne
   tables, loads them, then re-adds the foreign keys, which re-validates every row.
5. Start the daemon (step 7). In the dashboard, Settings › Storage shows a read-only summary of the backend, host,
   schema, schema version and last backup, above the backup form (11.6).

The way back is the same with the backends swapped: export from PostgreSQL, `kaarne --set-storage sqlite`, then import
into the new or empty SQLite file. Keep the export: it is a complete archive until you delete it, and it holds every
row kaarne had (token hashes included), so treat it like the database file.

## 12. Job objects and `kaarne --detach` (the `inJob` / `breakaway` / `detachMode` fields)

`kaarne --detach` starts the daemon with no window so that it outlives the shell that started it. On Windows a program
that was started by an app (a desktop assistant, an IDE, a CI runner) usually runs inside that app's **Job Object**.
If the job has `KILL_ON_JOB_CLOSE` set, everything in it is killed when the app closes the job (the session ends), and
if it does not allow *breakaway* a child cannot leave it with the `CREATE_BREAKAWAY_FROM_JOB` flag. This was **measured**
(`scripts/detach-job-harness.sh`): a daemon started by `--detach` inside such a job stayed in the job
and **died when the job closed**. Since this fix `--detach` leaves the job on its own; the fields below tell you which
way it went.

`GET /api/version` (no token needed) carries, under `job`:

| field | meaning |
|---|---|
| `inJob` | `true`: the daemon process is a member of some Job Object. `false`: it is not. |
| `limits` | the job's limit flags as hex (`0x2000` = `KILL_ON_JOB_CLOSE`, `0x800` = breakaway allowed); `null` when not in a job or unreadable. |
| `breakaway` | `ok`: not in a job, or the job allows breakaway. `refused`: in a job that does not. `unknown`: the OS would not say. |
| `detachMode` | how `--detach` started this daemon: `none` (the launcher was not in a job), `breakaway` (the launcher was in a job and the daemon was **checked to be outside every job** before it ran its first instruction), `wmi-relay` (the launcher's job could not be left, so the daemon was started through the WMI relay and is **outside** that job), `in-job` (it could not be left **and** the relay failed or is off: the daemon is in a job). `null` for a daemon not started by `--detach` (a foreground daemon, or one from an older build). |
| `parentPid`, `parentImage` | the process that started the daemon, and its image name. After a `--detach` that went through the WMI relay (`detachMode: wmi-relay`) the starter is the short-lived relay process, and a plain `--detach` launcher usually exits too once the daemon is up. So `parentImage: unknown` (printed as `parentImage=unknown` on the `startup` line of `server.log`, and in the `daemon_job` line of `kaarne doctor`) is **expected** for a detached daemon: the parent has already exited and Windows can no longer name it. It is not a fault, and the daemon does not need its parent. |

**How `--detach` decides.** Jobs can be nested (an app's session job around the job of a shell it started). A
`CREATE_BREAKAWAY_FROM_JOB` create only leaves the jobs that allow it and stops at the first one up the chain that does not,
so the create can succeed while the child is still in a job. `--detach` therefore does not trust the create:

1. It creates the daemon **suspended**, with the breakaway flag, and asks Windows (`IsProcessInJob`, no job handle, so
   any job counts) whether the new process is in a job.
2. Outside every job: it resumes the child. `detachMode: breakaway`, `inJob: false`.
3. Still in a job (the inner job allowed breakaway, an outer one did not), or the question failed, or the resume failed
   (`ResumeThread` returned an error): the child has not run a single instruction, so it is ended through its own creation
   handle (no singleton, no record, and no log line *written by that child*), and the launch goes on as if breakaway had
   been refused: the WMI relay below (`detachMode: wmi-relay`, `inJob: false`). The launcher's own header line is a
   different thing: it writes `[<UTC>] kaarne --detach (parent pid <PID>) launching the detached daemon for port <PORT>`
   into `daemon-stdout.log` once, before the first create, so that line is there even when the suspended child was ended
   unrun. That header is a log record, and its program name need not match the `kaarne --detach` shown on the console.
4. If the relay cannot start the daemon (or `KAARNE_DETACH_RELAY=0`), the daemon is started in the job instead, still
   letting go of any inner job that allows it, with a visible warning (below), and reports `detachMode: in-job`.

So `detachMode: breakaway` is never reported for a daemon that is in a job. The combination `inJob: true` +
`breakaway: refused` + `detachMode: breakaway` (seen once on a Windows VM) cannot happen with this build;
before this fix it could, because the daemon was only assumed to be out of the job when the create succeeded.

**When to worry.** Only `inJob: true` together with `breakaway: refused` (always `detachMode: in-job` now), and above all
with `limits` containing `0x2000`: the daemon ends when whatever owns the job closes it. Everything else is fine -
in particular `inJob: false` with `detachMode: wmi-relay` is the normal result of starting `--detach` from an app's shell.
In the worrying case `kaarne --detach` prints two lines on stderr for the daemon: first
`kaarne --detach: warning -- the WMI relay could not start the daemon (<reason>); starting it in the job instead`, then
`kaarne --detach: warning -- this shell runs inside a job object that does not allow breakaway, so the daemon (pid <PID>) stays in that job; if whatever owns the job kills it on close, the daemon goes with it`
(with `KAARNE_DETACH_RELAY=0` only the second line, as the relay is not tried). A relayed start prints
`kaarne --detach: note -- this shell runs inside a job object that does not allow breakaway; the daemon (pid <PID>) was started through the WMI relay instead, outside that job`.
Once the daemon serves, the same launcher starts the **death witness** (`start_daemon_witness`) through the same launch
path from the same job, so every one of those lines is printed a second time with `the death witness` in place of
`the daemon` (for example `... could not start the death witness (<reason>); starting it in the job instead` and
`... so the death witness (pid <PID>) stays in that job ...`; a relayed witness prints the `note --` line likewise). The
witness line pairs carry the witness's pid, not the daemon's.
`kaarne doctor`'s `daemon_job` check fails for a daemon in a `KILL_ON_JOB_CLOSE` job. The way out: `kaarne --restart` from a
shell that is not inside that job (a normal terminal), or fix the cause below.

**How the relay works, and what it needs.** When breakaway is refused, `--detach` asks the Windows Management
Instrumentation service (`Win32_Process.Create`, called in-process through COM; no PowerShell, no helper executable, no
administrator rights) to start `kaarne.exe --detach-relay <specFile> <resultFile>`. The WMI service creates that process
outside the launcher's job; it starts the daemon (and the death witness) with the same flags as a normal launch, writes
the daemon's pid to `<resultFile>`, and exits. The hand-over files `detach-relay-*.json` live in `KAARNE_HOME` for a moment
and are deleted by the relay (and by `--detach`). Constraints:

- The WMI service ("Windows Management Instrumentation", `winmgmt`) must be running and the user must be allowed to call it
  (the default for a signed-in user). If it is not, or does not answer within 20 s, `--detach` prints
  `warning -- the WMI relay could not start the daemon (<reason>); starting it in the job instead` and falls back to the
  old behaviour (`detachMode: in-job`).
- The relay carries only the launcher's `KAARNE_*` variables and the ones that decide where data goes (`USERPROFILE`,
  `HOME`, `APPDATA`, `LOCALAPPDATA`, `CLAUDE_PROJECT_DIR`), and **not** the secret-looking ones (a name containing TOKEN, PASSWORD,
  SECRET, KEY, DSN, CREDENTIAL). One of those variables that the launcher does not have is removed, so the signed-in user's
  environment cannot decide it. Everything else the daemon sees is the signed-in user's normal environment, not the launching
  shell's. If the daemon needs a secret variable, put it in the user environment or in `config.json`; it is not copied through
  the relay.
- The daemon uses the data root and home `--detach` resolved (the `Kaarne data root:` line it printed). The relay checks this before
  it starts anything; on a difference `--detach` prints `warning -- the WMI relay could not start the daemon (... refused, a daemon
  started here would split from the launcher: ...)`, naming both paths, and starts the daemon in the job (`detachMode: in-job`). If
  a relayed daemon still prints another data root once it is up, `--detach` stops that daemon, names both paths and exits non-zero.
- Same user and same Windows session as the launcher; the working directory is the launcher's.
- Security software that blocks process creation through WMI also blocks the relay (the fallback above applies).
- `KAARNE_DETACH_RELAY=0` (or `off`, `false`, `no`) turns the relay off: the daemon then stays in the launcher's job. Test
  harnesses that rely on the daemon being inside their own job set it.

To reproduce the measurement on a build: `sh scripts/detach-job-harness.sh <path to kaarne.exe> <scratch dir>` (a scratch
`KAARNE_HOME`, port 38641, never the production port); `--no-relay` shows the old behaviour (the daemon dies),
`--breakaway-ok` is the control (a job that allows breakaway). The last line starts `RESULT` and ends
`survivedJobClose=0|1`.
