# Running kaarne on Windows

> The packaged `kaarne.exe` and its installer are available with the first tagged release; none is published yet.
> Until then, build kaarne from source (see the top-level `README.md`).

Kaarne has no Windows service registration. A long-lived daemon is started
and stopped with two built-in flags, so no terminal has to stay open and no
service wrapper is needed (`kaarne.exe` below is the installed `<INSTALL>\current\kaarne.exe`, the path the installer printed as `Installed ... to`; inside a packaged app it is `%USERPROFILE%\.kaarne\app\current`):

- **Start**: `kaarne.exe --detach [--port N]` starts the http daemon with no
  window, detached from the console you ran it in (closing that console
  cannot stop it). Its output goes to `<KAARNE_HOME>/daemon-stdout.log`. The
  port comes from `--port` or `KAARNE_HTTP_PORT`. The working directory does
  not matter: the dashboard's `web` directory is looked up in this order,
  first hit wins: `KAARNE_WEB_ROOT` (when set, taken as given, even if it is
  not a directory) -> `./web` (the working directory's own `web`) -> `web`
  beside `kaarne.exe` (`<exe dir>/web`, which is where the release archive
  puts it). `GET /api/status` (with a token) reports the chosen path as
  `webRoot`; `null` means no dashboard is mounted, and the daemon's
  `server.log` then carries one `web root: ...` line that names the three
  places it looked at (or, when `KAARNE_WEB_ROOT` points at a missing
  directory, that value).
- **Stop**: `kaarne.exe --stop [--port N]` stops that daemon cleanly and
  waits for it to exit. `--detach` refuses to start a second daemon on a
  port that already has one (foreground or detached).
- **Restart**: `kaarne.exe --restart [--port N] [--json]` stops that daemon
  and starts it again the way it was launched. A daemon that is frozen
  (not stopping and not making progress after 30 s) is terminated by its
  recorded pid only, never by name.
- **At log-on**: a Scheduled Task whose action is `kaarne.exe --detach` with
  "Start in" = the install directory. No admin rights beyond creating your
  own task.

The release archive's `kaarne-interrupt-helper.exe` must stay in the same
directory as `kaarne.exe` — it is how kaarne interrupts a running session. So must `kaarne-agent-host.exe`
(the per-session agent host): keep it beside `kaarne.exe`, and note that a RUNNING host locks its image file, so
an upgrade renames the old file aside (`kaarne-agent-host.exe.old-<yyyymmddHHMMSS>`) before copying the new one.
`MANIFEST.json` at the archive root lists every shipped file with its
sha256; `scripts/verify-package.ps1 <archive.zip>` (in the source tree)
checks an archive against it.

`install.ps1` never sets any of this up itself — download, verify, unpack,
and PATH are as far as the bootstrap script's job goes (it carries no
logic beyond delivery); `kaarne setup` is the interactive wizard.

## Building a packageable release tree through the build tool (`config=release-package`)

`.kaarne/build.json` declares a `release-package` configuration beside `release` (the Windows top level and the
`linux` platform block). It is the same configure line as `release` plus `-DKAARNE_RELEASE_BUILD=ON
-DKAARNE_ENABLE_DEBUG_TOOLS=OFF`, so a tree configured through the build tool reports `<x.y.z>-beta` (not `-dev`)
and compiles the debug tool out, which is what `scripts/package-release.ps1 -SkipBuild` requires.
Use `build(action="configure", config="release-package")`, then
`build(action="build", config="release-package", targets=[...])`; the tree lands in the sibling dir
`<central build dir>-release-package`, and its configure log shows `KAARNE_RELEASE_BUILD=ON`. Then
`scripts/package-release.ps1 -SkipBuild -BuildDir <that dir>` packages it. No cache file is edited by hand, and
`release` and the default Debug configuration are unchanged.

## Model host (`kaarne.exe model-host`)

The model host is a second long-lived role of the same `kaarne.exe`: it keeps the Ollama / llama-server processes named
in `<KAARNE_HOME>/model-host.json` running with the context you chose. It follows the same rules as the daemon
(no service registration, no window, one per `KAARNE_HOME`):

- **Start**: `kaarne.exe model-host run --detach`. Output goes to `<KAARNE_HOME>/model-host-stdout.log`, the process is
  recorded in `<KAARNE_HOME>/model-host-process.json`, and each server's own output in
  `<KAARNE_HOME>/model-host-logs/<name>.log`.
- **Check**: `kaarne.exe model-host status` prints `<KAARNE_HOME>/model-host-status.json`.
- **Stop**: `kaarne.exe model-host stop` stops the host and the servers it started, never one it did not.
- **At log-on**: a Scheduled Task whose action is `kaarne.exe model-host run --detach`, same as the daemon's.
- **Run it from the unpacked package**, not from a development `build\kaarne.exe`: the redeploy script stops every
  process running from that file, which would restart the model server and reload the model.

The file format, the commands and what is not built yet are in `docs/model-host.md` in the source tree.

## Desktop shell (kaarne.exe / kaarne-desktop.exe) — uninstall cleanliness

The desktop shell (`desktop/src-tauri`, NSIS-bundled per its own
`tauri.conf.json`) has nothing this file's install/service story
covers — it's a thin webview pointed at a `kaarned` it doesn't bundle,
not a service. Its installer is the Tauri NSIS bundle, not a script in this
folder; the installer, uninstaller and `kaarne-desktop.exe` icons all come from
`desktop/src-tauri/icons/icon.ico` (generated from the brand SVG by
`tools/brand/render.mjs`, wired in `tauri.conf.json`; see `desktop/README.md`,
"Icon"). The one thing worth knowing for a clean uninstall: plan
version-aware cache/launch-guard layers persist a small state
file outside both the install directory and the WebView2 profile
folder, so removing the shell's install directory alone does not
remove it. It lives in `app.path().app_data_dir()` (Tauri's own
resolver) — on Windows that
resolves through the `dirs` crate's roaming `data_dir()`
(`FOLDERID_RoamingAppData`), i.e.
**`%APPDATA%\io.kaarne.desktop\`** — distinct
from the WebView2 profile/cache itself, which lives under
**`%LOCALAPPDATA%\io.kaarne.desktop\EBWebView`**. Neither directory is
removed automatically today; an operator doing a full manual cleanup
after uninstalling the shell should delete both
`%APPDATA%\io.kaarne.desktop` and `%LOCALAPPDATA%\io.kaarne.desktop`.
See `desktop/README.md`'s "Cache, versions and recovery" section for
what the state file is for and its exact shape.

## Kaarne's own sccache server port (default 4227)

Kaarne pins every
build it provisions to its **own** sccache server port, separate from
sccache's own default (`4226` — a manual build, or the operator's own IDE,
might already have a server listening there) so kaarne's `SCCACHE_DIR`/
`SCCACHE_CACHE_SIZE` are never silently inherited from whichever server
happened to start first. That port used to be a hardcoded `4227`; it is
now resolved the same env > `config.json` > default precedence as every
other kaarne setting (`Orchestrator::RootsConfig`):

- `KAARNE_SCCACHE_SERVER_PORT` (env), highest precedence.
- `sccache_server_port` in `config.json` (no `kaarne --set-*` CLI for this
  one yet — hand-edit the file, or set the env var instead).
- `4227` (default).

Every consumer (`CMakeUserPresets.json`, `kaarne-build.bat`/`.sh`,
`cache_stats()`'s board query, the daemon's own self-heal call inside
`provision_worktree`) derives the port from this ONE resolver
(`Worktree.cpp`'s `sccache_environment()`), so changing it takes effect
for every worktree re-provisioned afterward — an already-provisioned
worktree's generated files keep whatever port they were written with
until re-provisioned. Only ever change this if you're running more than
one kaarne-owned sccache server on the same machine (e.g. two independent
Kaarne installs) and need to keep them from colliding on the same port —
the shared server at `<cache root>\bin\sccache.exe`, under the configured
cache root (port `4227`,
started by `scripts/dev/run-live-server.bat`/`ensure_kaarne_sccache_server`) is the
one every worktree talks to by default.

### `<cache root>\bin` hygiene (operator-run, manual today)

The install steps that put kaarne's own `/d1trimfile`-patched sccache fork
at `<cache root>\bin\sccache.exe` are a manual,
operator-run procedure — there is no installer code in this repo that
rotates/cleans up old copies automatically, so a rebuild-and-replace
pass can leave several stale copies behind (`sccache.exe.old-*`,
`sccache.exe.replaced-*`, `.debug-temp`, `.release-*-temp`) alongside the
live `sccache.exe`. None of these are read by kaarne (only the literal
`sccache.exe` name is ever resolved — see `resolve_sccache_executable()`'s
own header comment on why a fork must keep exactly that name), so they're
pure disk waste, not a correctness risk. Check for stragglers with a
read-only listing (`ls -la <cache root>/bin`) after any manual
install/replace pass and remove anything other than `sccache.exe` and
the fork's provenance note by hand.

## Installing the fixed fork

A fix in kaarne's own sccache fork removed the root cause that an earlier
workaround only contained: the fork used to replay
a cache HIT's originally-captured MSVC `/showIncludes` stdout verbatim, so
a hit born in one worktree could hand a DIFFERENT worktree's ninja
invocation the wrong absolute header paths, corrupting its deps log (the
stale-header and crash incidents it caused). The earlier mitigation
made the `/d1trimfile` replacement worktree-unique instead of
shared-empty, closing the correctness gap at the cost of most of
the cross-worktree cache-hit-rate gain. The fix in the
fork (built and independently re-proven) fixes the actual
defect: on a hit, `compiler.rs` now splices THIS invocation's own real
`/showIncludes` notes into the returned stdout instead of replaying the
cache entry's, forcing a MISS instead when it has no local output to
splice in. That makes the shared-empty replacement safe again.

**Order of operations (do not reorder — see the kaarne-side revert commit's
own message for why):**

1. **Install** the fixed fork binary with
   [`install-sccache-fork.ps1`](install-sccache-fork.ps1) (OWNER-RUN, no
   admin rights needed — run `-WhatIf` first if you want a dry run):
   ```powershell
   .\packaging\windows\install-sccache-fork.ps1
   ```
   Defaults: `-Source` is the proven build artifact of the fix,
   `-Dest` is `<cache root>\bin\sccache.exe`, the cache root resolved as
   the daemon does it (`$env:KAARNE_CACHE_ROOT`, else the `cache_root` in
   `config.json`, else the default under the home directory; no path is built
   in — this is
   `<cache root>\bin\sccache.exe`),
   `-ExpectedSha256` is the hash recorded in that build's own
   `provenance.txt`. The script refuses to install if the hash doesn't
   match, refuses (without touching anything) if `kaarne_tests.exe`/
   `cl.exe`/`ninja.exe` is currently running, keeps exactly one
   `sccache.exe.previous` backup, and is idempotent (re-running it when the
   same hash is already installed is a no-op).
2. **Verify** — the script prints the exact commands
   (`sccache.exe --version`, `Get-FileHash`); confirm the hash matches
   before doing anything else.
3. **Restart ONLY the port-4227 server** (never 4226 — that may be your
   own IDE's or a manual build's server) via `kaarne-build.bat`'s own
   self-heal path, with that script's `%KBLD_COMPILER_LAUNCHER%` written
   out for the owner's configured cache root (use the `-Dest` path the
   installer printed):
   ```
   set "SCCACHE_SERVER_PORT=4227"
   "<cache root>\bin\sccache.exe" --stop-server
   ```
   The next build's compiler-launcher invocation auto-spawns a fresh
   server from the binary just installed — there is no separate "start"
   step. `kaarne-build.bat`'s own self-heal check (the `findstr` block near
   its top) only catches "wrong binary entirely" or "no basedirs" — it does NOT detect "same fork, newer
   commit already running", which is exactly this case, so the explicit
   `--stop-server` above is required rather than just re-running
   `kaarne-build.bat` and trusting its self-heal.
4. **Merge** the kaarne-side revert commit that switches
   `build_cmake_user_presets_content`'s `/d1trimfile` replacement back to
   shared-empty. **This step must not happen before step 1** — reverting
   to shared-empty while the OLD (unfixed) fork is still installed
   re-opens the exact stale-deps hazard the fix exists to close.
5. **Redeploy** the daemon. New worktrees provisioned after redeploy get
   the shared-empty preset immediately (`provision_worktree` always writes
   the current `write_cmake_user_presets` content at creation).

**What happens to an already-provisioned worktree?** It keeps its OLD
(worktree-unique) `CMakeUserPresets.json` until something calls
`refresh_worktree_presets` for it — that function does a byte-diff of the
CURRENT `build_cmake_user_presets_content` output against what's on disk
and rewrites (plus strips the now-stale `CMAKE_CXX_FLAGS`/`CMAKE_C_FLAGS`
cache entries so the next reconfigure re-seeds them) whenever they differ.
That check runs automatically on every one of kaarne's own
launch/respawn/resume paths (`ToolsOrchestrator.cpp`'s launch handler,
`ApiRoutes.cpp`'s launch/interrupt-respawn/resume-restart handlers) — so
an existing worktree self-heals to shared-empty the next time ANY session
is launched, respawned, or resumed into it, with no operator action
needed. A worktree that never goes through one of those paths again (e.g.
one nobody launches into after the redeploy) keeps its stale, worktree-
unique preset indefinitely; the operator can force the refresh by
launching, resuming, or respawning any session in it. (A PRIMARY checkout,
including the main repository checkout itself, is never touched by `refresh_worktree_
presets` at all — `is_kaarne_provisioned_linked_worktree`'s own guard only
matches a kaarne-provisioned LINKED worktree under the configured worktrees
root, by design.)

## Before restarting a frozen kaarne (capture a dump first)

A daemon wedged on a permanently-held internal
lock now names itself: once a hold lasts longer than
`KAARNE_HANG_WATCHDOG_MS` (default 30000ms), a background watchdog thread
writes one `dispatch_mutex STILL-HELD ...` line to `.kaarne/server.log`
(repeated at most once a minute while it stays held) **and** a minidump to
`.kaarne/hang-<utc>.dmp` in that same process's own working directory (the
daemon's own `.kaarne`, or — for a nested per-session `kaarne.exe` — that
session's own worktree `.kaarne`), keeping the 3 newest such dumps. The
watchdog never terminates anything; a wedged process stays running,
serving what it still can, until an operator acts.

If kaarne still looks frozen (the dashboard hangs, `orchestrator stop`
never returns) and a `.kaarne/hang-*.dmp` already exists, **attach that
file** — it already has what a debugger needs (`MiniDumpWithThreadInfo |
MiniDumpWithDataSegs`: every thread's own stack, not a full-memory dump)
and was captured automatically, before anyone had to act.

If no dump exists yet (the hold hasn't crossed the threshold, or this is a
version without F7), capture one **before** killing the process:

1. Task Manager → find `kaarne.exe` → right-click → **Create dump file**
   (writes next to `%TEMP%`; Task Manager reports the exact path when it
   finishes). Or, from an elevated terminal: `procdump -ma <pid>
   <workspace>\build\hang.dmp` (any writable folder will do;
   [Sysinternals procdump](https://learn.microsoft.com/sysinternals/downloads/procdump),
   `-ma` = full dump — procdump has no thread-info-only mode, so this one
   IS larger than the watchdog's own automatic dumps).
2. Attach the `.dmp` file to the incident/task report.
3. Only then restart kaarne (close the frozen process, relaunch).

Never `taskkill /IM kaarne.exe /F` or any other name-based kill before a
dump is captured — it matches every process with that image name
machine-wide, including ones that aren't actually frozen, and once the
process is gone there is nothing left to dump.

## Reaping the build root (owner-run, no admin)

**Ready-to-click version:** double-click `packaging\windows\reap-build-dirs.cmd`
— it dry-runs, shows the list, asks for the exact uppercase word YES, then
deletes (it passes `-Execute -Confirm:$false` for you); log beside it.

`packaging/windows/reap-build-dirs.ps1` is the
**owner's** careful, manual twin of the daemon's reaper. It reads the folder
manifests (`.kaarne-dir.json`) and the folder census, never the database, and it
looks at EVERY top-level folder of the build root and the worktrees root (not
only `session-<hex>`): `t\`, `tmp\`, `scratch\`, `jobs\`, `evidence\`, every repo
slot, `cargo-target-*`, loose files. An agent never runs it with `-Execute`.

```powershell
# 1. Dry run (the default, with or without -WhatIf): prints every folder, deletes nothing.
.\packaging\windows\reap-build-dirs.ps1

# 2. Real run: asks before each batch of 10 (-Confirm:$false skips the question).
.\packaging\windows\reap-build-dirs.ps1 -Execute

# Self-test on a scratch root the test builds for itself (exit code 0 = all checks passed).
.\packaging\windows\reap-build-dirs.ps1 -SelfTest
```

**Roots.** `-BuildRoot` is the build root itself (not a repo slot under it; older
versions of this script wanted the slot) and `-WorktreesRoot` the worktrees root.
No path is built in. Defaults come from `$env:KAARNE_BUILD_ROOT` (and
`..._WORKTREES_ROOT`), else the `build_root` /
`worktrees_root` keys of `config.json` in `KAARNE_HOME` (with no
home named, `%USERPROFILE%\.kaarne\config.json` only; if a root or
`HOME` variable it needs here is not set under the name the script reads, the script
stops before it touches anything), else the default
under the home directory: `%USERPROFILE%\.kaarne\build` and `...\worktrees`.
Pass the roots explicitly to avoid reading config.

**What it prints.** Every entry at the census granularity (`t\`, `tmp\`, `scratch\`,
`evidence\`, each repo slot and `jobs\<repo>\` are expanded one level, everything
else is one entry), sorted `REFUSE`, then `RECLAIM` in removal order, then `KEEP`:
action, kind, owner, size, path and the **reason**. Then totals per area and the
**remainder** (root total minus the sum of the listed entries; zero means every byte
is accounted for). A census-sourced run also lists the drift per folder (gone or new
since the census was written). `-ListFile` / `-JsonOut` keep the listing.

**Where the list comes from.** `<BuildRoot>\census.json`, key `folders` (the daemon's
folder census), when it is there and not older than `-MaxCensusAgeMinutes`
(default 90) or named with `-CensusFile`. A daemon that predates the census folders writes no
`folders`; then (or with `-Rescan`) the script walks both roots itself, read-only, at
the same granularity and with the same manifest rules (schema 1; kinds
`session-build`, `extra-build`, `test-scratch`, `job-logs`, `job-temp`, `scratch`,
`evidence`, `legacy`; a missing, unreadable, corrupt, wrong-schema or invalid
manifest reads as `unmanifested`, with the reason). The walk never enters a junction
or symlink. Whatever the source, a folder is re-read right before it is removed.

**What counts as live (every hit REFUSES the folder; nothing is removed).**

| check | reads | refuses when |
|---|---|---|
| process working directory | each process's PEB `CurrentDirectory` (64-bit PowerShell; a real run refuses to start under 32-bit) | a process's cwd is inside the folder or its owner worktree (this is what a live session looks like: its `claude.exe`, shells and builds run in the worktree) |
| process image / command line | `Win32_Process` `CommandLine` + `ExecutablePath` | a process names the folder, its owner working dir (manifest `ownerWorkingDir`), or its paired worktree |
| lock files | `<folder>\.ninja_lock`, `debug\.cargo-lock`, `release\.cargo-lock` opened exclusively (the daemon's own test) | the open fails |
| gate lock | `<BuildRoot>\.gate-lock\owner.txt` (daemon job id / session / `pid=`) | the owner text names the folder, its owner session or its worktree (held or stale: doubt = keep). A held gate does not blanket-refuse old folders; its own scratch is written to continuously and is kept by the age check |
| age | newest file write in the folder | younger than `-MinIdleHours` (1) or than the kind's retention below |
| manifest | `keepUntil` | in the future |

It cannot see a process it has no right to open (counted and printed); any doubt —
unreadable subtree, unknown write time, a name with characters it will not hand to
`cmd.exe` — is a `KEEP` with the reason printed.

**Retention (each number is a parameter).** A manifest
`keepUntil` wins where set.

| kind | kept until / reclaimed when |
|---|---|
| `session-build` | no process in its owner worktree (`ownerWorkingDir`) or the folder, and idle 24 h; a resumable session keeps its worktree, only build output goes; the worktree itself is never touched here |
| `extra-build` | no live reference and idle 24 h (owner terminal + 24 h), or past `keepUntil` |
| `test-scratch` | idle 24 h, or past `keepUntil`, or 7 d after `createdAt` (hard cap; never with a live reference) |
| `job-logs` | whole folder only when its worktree is gone and idle 14 d (the daemon keeps the newest 20 logs) |
| `job-temp` | idle 24 h and not named by a process or the gate owner |
| `scratch` | idle 7 d |
| `evidence` | never |
| `legacy` (adopted) | past `keepUntil` and idle 24 h |
| `unmanifested` | **listed with the reason, reclaimed last**; only after the retention its place implies and at least `-UnmanifestedIdleHours` (48) idle |

Always kept: the protected slugs and their `-suffix` siblings, `<repo>-main`,
`cargo-target-*`, `desktop`, dot-dirs (`.gate-lock`), loose files, worktree
checkouts, database backups, junctions/symlinks.

**Protected slugs** are parsed at run time from the body of
`is_hardcoded_protected_build_dir_slug` in `src\kaarne\Orchestrator\Worktree.cpp`
(declared in `Worktree.hpp`; the list itself lives in the `.cpp`). There is no copy
in the script; if the source is not found the script stops (`-SourceRoot` points at
the checkout). `-SelfTest` fails if the script's list and an independent extraction
of the source list ever differ.

**How it deletes.** Only with `-Execute` (and not `-WhatIf`), after `ShouldProcess`,
in the order printed (manifested/expired first, unmanifested last). Each folder is
re-checked first (still there, not a link, manifest and decision unchanged, process
snapshot refreshed, nothing written since the listing). Junctions and symlinks inside
it are unlinked first (the link only, never the target), then the folder goes with
`cmd /c rd /s /q`, which does not follow a junction either (the self-test proves both,
including `rd` alone). `Remove-ReapFolder` is the only deleting code and is reachable
only from the `-Execute` branch.

**The daemon's own reaper** (`run_periodic_worktree_reap`, the budget tick, the
session-age sweep) stays opt-in and separate; this script is the owner's catch-up
and the safety net for what the daemon does not manage.

Behaviour changes from the BUILD-DIR-REAP version: it no longer limits itself to
`session-<hex>` folders under one repo slot; `-KeepLogs` and `-MinAgeHours` are gone
(whole folders are removed; retention is per kind); a real run needs `-Execute`.
