# Roles and the model host

What a kaarne machine can be, how to start each role, and the one role that runs a model server for kaarne's agents:
the **model host**. Every
command below was run against a build of the tip. Where something is planned but not built, this file says so.

This file does not repeat the unattended install (that is [docs/install.md](install.md), shipped as `INSTALL.md`) or
how a release is cut and published. It is the reference for roles and for `kaarne.exe model-host`.

On Windows the program is `kaarne.exe`; the examples write `kaarne.exe` for the file in the package (or in a build
directory) and `kaarne` is the same program once it is on `PATH`.

## 1. The roles

A **role** is what a machine does. One machine plays several. There are five `setup --role` names
and one desktop launcher word (`desktop` is not a setup role):

| Role | What runs | How to start it | What `kaarne setup` writes for it |
| --- | --- | --- | --- |
| `local` | Nothing long-lived: each agent session starts `kaarne.exe` itself over stdio (no daemon, no token). | The agent does it, from the project's `.mcp.json`. By hand: `kaarne.exe` with no arguments and no `KAARNE_HTTP_PORT` reads JSON-RPC lines on stdin. | `.mcp.json` (stdio form), `CLAUDE.md` `<kaarne>` section, `.claude/settings.json` hooks |
| `server` | The daemon: database, dashboard, REST and MCP over HTTP. | `kaarne.exe --detach --port 8779` (no window; stop with `kaarne.exe --stop --port 8779`). | Prints the next steps; on Linux fills a systemd `--user` unit |
| `client` | Nothing: a machine whose agent talks to another kaarne over HTTP. | Nothing to start. Needs `KAARNE_TOKEN` in the environment and a server URL. | `.mcp.json` (HTTP form, token as `${KAARNE_TOKEN}`), `CLAUDE.md`, hooks |
| `dashboard` | A browser, or the optional desktop shell `kaarne-desktop.exe`, pointed at a server. | Open `http://127.0.0.1:8779/`, or start `kaarne-desktop.exe`. | `kaarne-desktop.json` beside the shell, when the shell is present |
| `model-host` | `kaarne.exe model-host run`: keeps local model servers (Ollama, llama-server) up with the context you chose. | `kaarne.exe model-host run --detach` (section 3). | `<KAARNE_HOME>/model-host.json` (section 4) |
| `desktop` | The local daemon and model host, plus the optional desktop shell. | `kaarne.exe desktop` (`--status` and `--stop`; see below). | A launcher word, not a `setup --role` value; set up `server,model-host,dashboard` separately. |

Combine roles with a comma list: `kaarne.exe setup --role server,dashboard,model-host`. `local` and `client` cannot be
combined (local spawns kaarne directly, client connects to a server). Under `--yes` the roles must be named; setup
never guesses them. The full flag list is the usage text `kaarne.exe setup` prints for a wrong argument (and the
header of `src/kaarne/SetupWizard.cpp`); `setup` has no `--help` flag.

How the roles map to processes:

| Process | Roles it serves | Notes |
| --- | --- | --- |
| `kaarne.exe` stdio (one per agent session) | local | picked when `KAARNE_HTTP_PORT` is not set and there are no arguments |
| `kaarne.exe` HTTP daemon, one per port | server (and everything that talks to a server) | picked when `KAARNE_HTTP_PORT` or `--port` names a port; `--detach` runs it without a window |
| `kaarne.exe model-host run`, one per `KAARNE_HOME` | model-host | its own process: it survives a redeploy of the daemon; a model-only machine runs nothing else |
| `kaarne-desktop.exe` | dashboard, desktop launcher when present | optional; loads the dashboard from a running server; not in the default zip |

A bare word `kaarne.exe` does not know (for example a mistyped role) is refused with the usage text on stderr and
exit code 2; it never starts a server. Only an empty command line starts one.

`kaarne.exe desktop [--port N] [--json]` starts the local daemon and model host and opens the optional shell;
`kaarne.exe desktop --status [--port N] [--json]` inspects them; `kaarne.exe desktop --stop [--port N]
[--json]` stops only owned processes (never closes your shell window). The port is `--port N` when given; otherwise
the port in `KAARNE_HTTP_PORT` when that variable holds a valid port number; otherwise 8779. An invalid
`KAARNE_HTTP_PORT` is ignored silently and 8779 is used (`src/kaarne/Desktop/Launcher.cpp:679`, the default from
`Dc::port_from_env().value_or(kDefaultPort)`; `kDefaultPort` is in `src/kaarne/Desktop/Launcher.hpp:35`; the variable is
read in `src/kaarne/DaemonControl.cpp:994`). The table output begins `kaarne desktop start (port N)` (8779 by default), then lists `piece`, `state`, `pid`, `log`, and ends `exit 0` on success;
`--json` returns `action`, `port`, `exitCode`, and `pieces[]` with `piece`, `state`, `pid`, `log`, `detail`.
`desktop --stop` refuses a daemon belonging to another `KAARNE_HOME`. The launcher is built; a real start/stop on
the owner's PC is not yet recorded. The shared Ollama-layout model store is built; live runtime proof is still open.

## 2. What the package contains

`scripts/package-release.ps1` builds `kaarne-<version>-windows-x64.zip` plus a `.sha256` file; the model host is not a
separate file, it is `kaarne.exe model-host`. The zip holds:

| Path | What it is |
| --- | --- |
| `kaarne.exe`, `kaarne-index.exe` | the server / CLI, and the bulk-ingest CLI (the archive may also hold extra copies under former file names) |
| `kaarne-interrupt-helper.exe` | must stay beside `kaarne.exe`; without it session interrupts fail (the archive may also hold an extra copy under a former file name) |
| `kaarne-agent-host.exe` | the per-session agent host; resolved as a sibling of `kaarne.exe` |
| `web/` | the dashboard, mounted by the daemon |
| `hooks/` | the guard hook scripts that `kaarne setup` registers |
| `profiles/`, `briefs/` | the shipped role profiles and the two worker briefs (`kaarne setup --seed-profiles --seed-briefs`) |
| `codex/config.toml.example` | the Codex project-config template |
| `service/README.md` | the Windows run notes (copy of `packaging/windows/README.md`) |
| `INSTALL.md` | the agent-followable install guide (`docs/install.md`) |
| `VERSION`, `MANIFEST.json` | the version string, and every file with its sha256 |

`kaarne-desktop.exe` is added only by `package-release.ps1 -IncludeDesktop` (an already-built shell; the script never
builds Rust). There is no Linux or macOS package in 1.4.0-beta (docs/install.md section 9).

Check an archive against its manifest (exit 0 = pass):

```powershell
powershell -NoProfile -File scripts/verify-package.ps1 .\dist\kaarne-1.4.0-beta-windows-x64.zip
```

Expected: `verify-package: PASS <archive> (588 files, 13 required present, manifest hashes match)`; the file count
changes with `web/`. Cutting and publishing a release is done by the maintainers and is not described here.

## 3. The model host

### Why it exists

For both Ollama and llama-server the context length is fixed by **whoever starts the server**. Kaarne's preflight
(README, "Local models") can say "raise the context to at least 32768"; only a process that starts the server can do
it. The model host is that process: it reads a small file, starts each server it names with exactly those numbers,
keeps it up, and stops only what it started.

- A server that was already running (your WSL Ollama, the Ollama tray app) is **reported, not adopted or stopped**.
- Windows only for now. Linux has a POSIX process backend (`src/kaarne/Platform/posix/`), and it is proven only as far as
  build and test: the Linux package was built inside WSL Ubuntu 24.04 (GCC 13.3), `verify-package.sh` passed on it, and the Linux per-case test run of `model_host_ollama_admin_test`
  passed 24/24 when each case ran alone (the full Linux sweep was not all green: 3528 pass, 377 fail, 1 crash). That artifact is a build-directory file, not a released one. No model server has yet been started by a
  Linux model host (section 7). 1.4.0-beta ships Windows x64 only.
- Loopback only: a server entry whose `bind` is not a loopback address is refused. Serving another device ("directly on the LAN, key required") is not built.
- Server installation is still manual. The model host does not install Ollama or llama-server, but it can pull a
  model through an already managed Ollama after a `yes` typed on this device (section 3).

### Commands

`kaarne.exe model-host` with no verb prints the usage and exits 2; `help`, `--help` and `-h` print it and exit 0.
None of the verbs needs a running daemon, a database or a token.

```text
usage: kaarne model-host <detect|run|status|stop> [<args>...]
       kaarne model-host register --server <url> --token-env <NAME>
       kaarne model-host pull <link> | pull --confirm <id> | pull --deny <id>
       kaarne model-host serve <name> --kind ollama|llama-server --port P --context-tokens N [--runtime JSON] [--as S]
       kaarne model-host rm <name> | rm --cancel <name> | rm --list
       kaarne model-host key <name> [--rotate] [--config PATH]

  detect    report the model servers found on this machine; changes nothing
  run       start and keep up the model server this machine is set up for
  status    show the model host's state
  stop      stop the model host and the server it started
  register  let a Kaarne server control this model host (the token is read from the variable NAME)
  pull      download a model into the store through this device's Ollama, after a yes typed here
  serve     add a server entry for a model of the store (downloads nothing)
  rm        mark a model for deletion (the model host deletes it after 24 h); --cancel undoes, --list shows
  key       show the key of a LAN llama-server entry ("generateKey": true) once; --rotate makes a new one
```

**`kaarne.exe model-host detect [--json] [--ollama-url URL] [--llama-server-url URL] [--version-timeout-ms N]`**
changes nothing: it looks for the two binaries on `PATH` and in their default folders, runs `<binary> --version`
under a hard timeout, and asks the default URLs (`http://127.0.0.1:11434`, `http://127.0.0.1:8080`) with GET requests
only. `wsl.exe` is looked up but never entered. Exit 0. On a machine with neither server:

```text
ollama:
  binary: not found
  server: not answering at http://127.0.0.1:11434
llama-server:
  binary: not found
  server: not answering at http://127.0.0.1:8080
wsl: wsl.exe present at C:\WINDOWS\system32\wsl.exe (never entered)
```

`--json` prints one object (`schema`, `ollama`, `llama_server`, `wsl`; each server has `binary` and `server`
blocks with `found`, `path`, `version`, `running`, `url`, `models`, `loaded`, `context_tokens`, `error`).

**`kaarne.exe model-host run [--config <path>] [--detach]`** is the long-lived process. It reads the desired-state
file (default `<KAARNE_HOME>/model-host.json`), starts each server, and re-reads the file by content every
half second: a changed entry's server is stopped and started again with the new numbers, other servers are left
alone, and an invalid file keeps the servers as they are and reports the error. With `--detach` it starts without a
window, like the daemon:

```text
Kaarne model host detached: pid=<PID>
  stdout/stderr:         <KAARNE_HOME>\model-host-stdout.log
  record:                <KAARNE_HOME>\model-host-process.json
  stop it with:          kaarne model-host stop
```

Without `--detach` it stays in the console and prints
`kaarne model-host: running pid=<PID> home=<KAARNE_HOME> config=<path> status=<path>`. Only one model host runs per
`KAARNE_HOME`: a second `run` prints `model-host-singleton: another model host owns KAARNE_HOME <dir> (pid <PID>) --
exiting` and exits 3; a second `run --detach` prints `already running` and exits 0.

**`kaarne.exe model-host status`** prints `<KAARNE_HOME>/model-host-status.json` (section 5) and exits 0. With no status
file it prints `kaarne model-host status: no status file at <path> (the model host has not run in this KAARNE_HOME)`
and exits 3. If the process that wrote the file is gone it adds a `note:` line.

**`kaarne.exe model-host stop`** stops the host and the servers it started, waits up to 30 seconds, and prints
`kaarne model-host stop: the model host stopped -- pid <PID> after <N> ms` then
`kaarne model-host stop: status stopped (<path>)`; exit 0. With nothing running: `kaarne model-host stop: no model
host is running for KAARNE_HOME <dir> (nothing to stop)`, exit 3.

**`kaarne.exe model-host register --server <url> --token-env <NAME>`** connects this host to a kaarne server
(section 6). Missing flags print the usage and exit 2; an unset variable prints
`the variable named by --token-env is not set (or is empty). Pass the NAME of the environment variable that holds
the token, never the token itself.` and exits 2.

**`kaarne.exe model-host pull <link>`** downloads a model into the model store through this device's own managed
Ollama (kaarne has no TLS; Ollama's `/api/pull` fetches and writes Ollama's layout into `modelStore`). It needs a
`model-host.json` entry of kind `ollama` that `status` shows `ready` and a `modelStore`; otherwise it says which is
missing and how to add it. The link is an Ollama name (`qwen3:8b`), `hf.co/<user>/<repo>[:<quant>]` or a
`https://huggingface.co/...` link; a direct `.gguf` URL is refused in v1. The steps:

1. **Resolve.** The pull starts and stops at Ollama's first progress line that carries `total` (Ollama keeps its
   `-partial` file and resumes from it). It prints link, name, size, store, free space and a fit verdict (F-1's
   estimate when `device.ramBudgetGb` is set, else `unknown`).
2. **Disk check.** Free space below size + 5 % is refused, naming both numbers -- before the yes and again after it.
3. **The yes.** One line is read from the terminal; only the literal `yes` continues. `--yes` is refused for pull
   (unlike `setup --yes`), and a stdin that is not a terminal (a pipe, a file) is refused: `a yes must be typed on
   this device`. Anything else downloads nothing more (exit 1).
4. **Download.** The pull is resumed; progress (`status`, `completed`, `total`) goes to
   `<KAARNE_HOME>/model-host-downloads.json`, which the model host shows as `downloads[]` in its status. A broken
   connection is retried 3 times (2 s, 4 s, 8 s), then the failure is recorded. Ctrl+C cancels.
5. **Verify and card.** Every blob the manifest names is hashed (sha256) and compared with its digest. A mismatch
   renames the blob to `<blob>.bad`, writes no card and records the error. Then the GGUF header is read and the kaarne
   card `<store>/kaarne/<name>__<tag>.json` is written (`addedBy: "yes typed on <device>"`).

Exit 0 downloaded, 1 refused or failed (or no yes), 2 usage (`--yes`, a refused link, stdin not a terminal).

For a first model on Windows, with Ollama installed but no model host configured, use an interactive terminal:

```powershell
kaarne.exe setup --yes --role model-host --model-kind ollama --context-tokens 32768
# Edit <KAARNE_HOME>/model-host.json and add an absolute "modelStore", e.g. "C:/KaarneModels".
kaarne.exe model-host run --detach
kaarne.exe model-host status                    # wait for the Ollama entry to say "ready"
kaarne.exe model-host pull qwen3:8b             # review size/free/fit, then type yes at its prompt
kaarne.exe model-host serve qwen3:8b --kind ollama --port 11435 --context-tokens 32768
kaarne.exe model-host status                    # the new server appears after the next host tick
```

Pull prints `link:`, `name:`, `size:`, `store:`, `free:` and the fit estimate, then
`Type yes to download ...`; a successful pull ends `kaarne model-host pull: done -- <ref> (... bytes), card <path>`.
Serve ends `kaarne model-host serve: added server "<name>" (ollama, <ref>, port <port>)`.
The example port 11435 must be free. A name already in use or an invalid entry leaves the file unchanged.

A download asked for by a kaarne server is **parked**, never started: it is kept in
`<KAARNE_HOME>/model-host-pending.json` (`id`, `link`, `requestedBy`, `requestedAt` -- nothing else; a link that
carries user-info or a query is refused, so no token can be stored) and listed in the status as
`pendingDownloads[]`. **`pull --confirm <id>`** on the device runs the same steps for it (a typed `yes` takes it off
the list; anything else leaves it parked); **`pull --deny <id>`** drops it. An unknown id exits 3.

**`kaarne.exe model-host serve <name> --kind ollama|llama-server --port P --context-tokens N [--runtime JSON] [--as S]`**
adds a server entry for a `ready` model of the store to `model-host.json`: an Ollama entry names the store ref
(`model: "qwen3:8b"`), a llama-server entry the model blob's path (a split model is Ollama-only). The whole new file
must pass the same validation `run` applies (a taken port, a bad runtime key, ... refuse it and leave the file as it
was). The default server name is `<name>__<tag>-ollama` / `-llama`. Nothing is downloaded; a running host starts the
new server on its next tick.

**`kaarne.exe model-host rm <name>`** deletes nothing: it **marks** the model for deletion with
`<store>/kaarne/<name>__<tag>.delete-mark.json` (`schema`, `name`, `markedAt`, `markedBy`). It is refused while a
server entry in `model-host.json` names the model. **`rm --cancel <name>`** removes the mark (exit 3: none);
**`rm --list`** lists the marks with the time each is deleted. The running model host clears a mark once it is
24 hours old (checked at most once a minute): if a server entry names the model by then, the mark is dropped and
nothing is deleted; otherwise it deletes the manifest, only the blobs no other manifest names, the card and the mark,
and logs each step. Any failure leaves the mark for the next pass. Nothing outside the store is ever deleted. The
status lists the marks as `markedForDeletion[]` (`name`, `markedAt`, `deleteAt`, `markedBy`).
`rm <name>` reports `marked for deletion` (not `deleted`); `rm --cancel <name>` reports
`is no longer marked for deletion`. Use `rm --list` before expecting a reaper action.

**`kaarne.exe setup --role model-host [--yes] [--model-kind ollama|llama_server] [--model NAME|PATH]
[--context-tokens N] [--model-host-config PATH]`** runs `detect`, shows the report, then writes (or extends)
`model-host.json` behind a dry-run diff and a yes. One candidate server resolves itself; none or two is asked, and
under `--yes` is an error that names the missing flag (`--model-kind`; a llama-server entry also needs `--model
<file.gguf>`). The starter has `contextTokens` 8192 unless you pass `--context-tokens`, a free loopback port
(11434 for Ollama, 8080 for llama-server, the next free one when taken), and `parallel` 1. An existing file is
never overwritten: a server of the same name is left as it is, others are kept, and a file the model host itself
would refuse stops setup with that reason. Re-running prints
`kaarne setup: model-host.json — already up to date, nothing to change.`; success ends with the command to start it.

```powershell
kaarne.exe setup --yes --role model-host --model-kind ollama --context-tokens 32768
kaarne.exe model-host run --detach
kaarne.exe model-host status
kaarne.exe model-host stop
```

### Run it from an installed copy

A model host started from a development `build\kaarne.exe` locks that file, and the redeploy script
(`scripts/dev/deploy-build.bat`) stops everything running from it. Run the model host from the unpacked package (or any
copy of `kaarne.exe` that no build overwrites) so redeploying the daemon never restarts the model server and reloads
the model. The daemon and the model host do not share a process; they share only `KAARNE_HOME` if you point them at
the same one.

#### Linux (and WSL): a systemd `--user` unit

Status: the unit and these steps are written and shipped; running a model host on Linux depends on the POSIX child
process work and has not yet been proved on a real machine. Read the steps as the
intended path until that proof is recorded here.

The supervisor on Linux is systemd, running the host in the foreground (never `--detach` in a unit), as an ordinary
user: no root, no dedicated account, no `/etc/systemd/system`. `model-host run --detach` and
`model-host stop` also work on Linux without systemd: `--detach` starts the host in its own session (setsid) with its
output in `model-host-stdout.log`, one host per `KAARNE_HOME` is enforced by a lock file under `$XDG_RUNTIME_DIR`
(else under `/tmp`), and `stop` sends SIGTERM to the recorded pid only after checking its start token.

1. Install the package with `install.sh` (see `docs/install.md`). It unpacks to `~/.kaarne/versions/<version>` and points
   `~/.kaarne/current` at it, so the binary is `~/.kaarne/current/kaarne` (Linux file names are case
   sensitive) and a later upgrade moves the link, not your unit. The archive also carries the unit at
   `service/systemd/kaarne-model-host.service`.
2. Write the desired state: `kaarne setup --role model-host` (section 3, Commands). Ollama or llama-server must already
   be installed by you; the wizard only detects them. For a script, `kaarne setup --yes --role model-host --model-kind
   ollama --context-tokens 32768`. `install.sh` puts `~/.kaarne/current` on `PATH` and installs `kaarne`; every command below uses `kaarne` (in a shell opened before the
   install, or if you skipped the PATH edit, type `~/.kaarne/current/kaarne` in full).
3. Install and start the unit:

   ```sh
   mkdir -p ~/.config/systemd/user
   cp ~/.kaarne/current/service/systemd/kaarne-model-host.service ~/.config/systemd/user/
   systemctl --user daemon-reload
   systemctl --user enable --now kaarne-model-host
   loginctl enable-linger "$USER"     # optional: keep it running after you log out
   ```

   The unit has no placeholders. It runs `~/.kaarne/current/kaarne model-host run` with `KAARNE_HOME=~/.kaarne`, restarts
   it on failure, and stops it with `model-host stop`. It sets no hardening keys (`ProtectHome`, `ProtectSystem`,
   `NoNewPrivileges` and the like) on purpose: the host writes its status, logs and servers' state under `~/.kaarne`,
   and a read-only home breaks that. If your install or `KAARNE_HOME` lives elsewhere, run
   `systemctl --user edit kaarne-model-host` and set `Environment=` and `ExecStart=` (an empty `ExecStart=` line first).
4. Check it: `kaarne model-host status` (section 5 shows what the file holds), and `journalctl --user -u
   kaarne-model-host` for the host's own output. `systemctl --user stop kaarne-model-host` stops the host and the
   servers it started.
5. Optional, to let a kaarne server control this host (section 6): put the token in an environment variable of the
   shell you type in, and register. The unit does not need the token; it is read once and stored in the owner-only
   `model-host-secrets.local.json`, then the unit is restarted so the host picks the registration up:

   ```sh
   read -rs KAARNE_MODEL_HOST_TOKEN && export KAARNE_MODEL_HOST_TOKEN   # paste the token; it is not echoed
   kaarne model-host register --server http://kaarne-server:8779 --token-env KAARNE_MODEL_HOST_TOKEN
   unset KAARNE_MODEL_HOST_TOKEN
   systemctl --user restart kaarne-model-host
   ```

   Pass the NAME of the variable, never the token itself.

**WSL.** A model host inside WSL2 is a second device. It cannot be reached at `localhost` from Windows unless
networking is mirrored, and the Windows daemon is not at `localhost` from inside WSL2 in the default NAT mode.
Two ways to reach the Windows daemon in `register --server`: the NAT gateway address (`ip route show default` inside
WSL prints it; it can change on each WSL restart), or `networkingMode=mirrored` in `%UserProfile%\.wslconfig` (then
`http://127.0.0.1:<port>` works both ways, on Windows 11 22H2 or later). Systemd must be on in the distribution
(`[boot] systemd=true` in `/etc/wsl.conf`, then `wsl --shutdown`); `kaarne-model-host` then starts with the distribution.
The kaarne daemon binds loopback by default, so a daemon that WSL must reach in NAT mode needs a LAN or gateway bind,
which kaarne only permits once a principal exists to guard it. Which of these works is not yet recorded; until then treat the WSL paragraph as unproven.

## 4. The file: `model-host.json`

Default `<KAARNE_HOME>/model-host.json` (`~/.kaarne` unless `KAARNE_HOME` is set). Strict: an unknown field, a
duplicate name or port, or an entry that does not render makes the whole file invalid.

```json
{
  "device": { "ramBudgetGb": 64 },
  "modelStore": "C:/KaarneModels",
  "servers": [
    {
      "name": "ollama",
      "kind": "ollama",
      "contextTokens": 32768,
      "parallel": 1,
      "bind": "127.0.0.1",
      "port": 11434,
      "runtime": { "temperature": 0.7, "topP": 0.9, "keepAlive": "30m" }
    },
    {
      "name": "llama-server",
      "kind": "llama_server",
      "model": "C:/models/qwen3-8b-q4.gguf",
      "contextTokens": 32768,
      "parallel": 1,
      "bind": "127.0.0.1",
      "port": 8080,
      "apiKeyRef": "LLAMA_API_KEY"
    }
  ]
}
```

| Field | Required | Meaning |
| --- | --- | --- |
| `name` | yes | 1-64 characters of `A-Z a-z 0-9 . _ -`; unique (case-insensitive). The control channel addresses a server by this name. |
| `kind` | yes | `ollama` or `llama_server` (`llama-server` is accepted). |
| `contextTokens` | yes | Context **per slot**, 1 to 16,777,216. Ollama gets `OLLAMA_CONTEXT_LENGTH`; llama-server gets `--ctx-size` = `contextTokens` x `parallel`. |
| `port` | yes | 1 to 65535; two entries may not share an address and port. |
| `model` | llama-server | Ollama loads models on demand, so it is optional there. For llama-server: a `.gguf` path, or with `modelSource` `hf_repo` a `<user>/<repo>[:<quant>]` that llama-server downloads itself. |
| `modelSource` | no | `file` (default) or `hf_repo`. |
| `parallel` | no | Slots, 1 to 256; default 1 (Ollama gets `OLLAMA_NUM_PARALLEL`). |
| `bind` | no | Default `127.0.0.1`. Must be loopback (`127.0.0.0/8`, `::1`, `localhost`); `0.0.0.0` is refused. |
| `binary` | no | Executable path or bare name; default `ollama` / `llama-server`. |
| `apiKeyRef` | no | The **name** of an environment variable holding the server's API key; read when the server starts, never written to the status file, a log or a command line. llama-server only: an Ollama entry with a key reference is refused (Ollama's API has no login, so a key would be silently unprotected). |

Three optional keys, absent = the behaviour above. `servers[].runtime` is an object of per-model settings checked by one
strict function: `temperature` (0-2), `topP` and `minP` (0-1), `topK` (>= 0), `repeatPenalty` (>= 0), `numPredict` (>= -1),
`gpuLayers` (>= 0 or `"auto"`), `threads` (>= 1 or `"auto"`), `kvCacheType` (`f16`, `q8_0`, `q4_0`), `flashAttention`
(bool) and `keepAlive` (digits then `s`, `m` or `h`, such as `30m`, at most 10 characters; or `-1`, given as the integer
`-1` or the string `"-1"`; `src/kaarne/ModelHost/Runtime.cpp:131-160` and `:280-296`). An unknown key or a wrong type is an error naming the entry and the key;
`kvCacheType` other than `f16` needs `flashAttention: true` on an Ollama entry, and `keepAlive` is refused on a
llama-server entry (a setting the server cannot honour is an error, not a silent drop). llama-server gets flags
(`--temp --top-p --top-k --min-p --repeat-penalty --n-predict -ngl -t --cache-type-k/-v --flash-attn`); Ollama gets
`OLLAMA_FLASH_ATTENTION`, `OLLAMA_KV_CACHE_TYPE` and `OLLAMA_KEEP_ALIVE` in its environment and the other values as
Modelfile `PARAMETER`s of a derived model (the flag spellings stay unverified against a live runtime). Top-level `"device":
{"ramBudgetGb": 64}` is the memory budget the model page draws (a warning, not a refusal), and `"modelStore": "C:\\KaarneModels"`
(an absolute path) becomes `OLLAMA_MODELS` on every Ollama server the host starts; a llama-server `model` written
`store:<name>[:tag]` is looked up in that store. For an entry with a `runtime` block the status file adds
`runtime.configured`, `runtime.applied` (per key: the value, how it reaches the server - `flag`, `env` or `modelfile` - and
the `effective` value read back from the server, `null` until something reads it) and `runtime.derivedModel`; a store or
budget adds top-level `modelStore` and `device`.

**Which store is used.** The store is one directory. Its single source is `modelStore` in `model-host.json`, and
`pull` and each Ollama server the host starts read that file only: `pull` lands in it and refuses without it
(`Pull.cpp:292-296`); each Ollama server gets `OLLAMA_MODELS` from it (`ModelHostProcess.cpp:394`,
`ServerRecipe.cpp:171-173`), so the environment never moves a running Ollama's store. The readers `serve`, `rm`, `detect`,
the device sampler and the host's 24-hour reaper take the first of: `modelStore` in `model-host.json`, then the
`KAARNE_MODEL_STORE` environment variable (when non-empty), then `model_store` in `<KAARNE_HOME>/config.json`. That one
order is `resolve_model_store` (`src/kaarne/ModelHost/Store.cpp`, `Store.hpp`), and every reader calls it. So with
`modelStore` set, the readers and `pull`/Ollama agree whatever `KAARNE_MODEL_STORE` holds. Set `modelStore` (an absolute
path, section 4 above); leave `KAARNE_MODEL_STORE` unset or set it to the same path, to keep it readable.
**No-file boundary:** with no `modelStore` in `model-host.json`, `pull` refuses, Ollama uses its own default directory
(`OLLAMA_MODELS` unset), and the readers fall back to `KAARNE_MODEL_STORE` and then `config.json`. The readers can then
act on a store that `pull` and Ollama do not use. This gap is not closed by code. `serve` for an `ollama` entry records
the resolved store in `modelStore` when the file has none (`Pull.cpp:1240`), which is the only place it is closed.

| `runtime{}` key | Accepted value | llama-server channel | Ollama channel |
| --- | --- | --- | --- |
| `temperature` | number 0..2 | `--temp` | Modelfile `temperature` |
| `topP` | number 0..1 | `--top-p` | Modelfile `top_p` |
| `topK` | integer >= 0 | `--top-k` | Modelfile `top_k` |
| `minP` | number 0..1 | `--min-p` | Modelfile `min_p` |
| `repeatPenalty` | number >= 0 | `--repeat-penalty` | Modelfile `repeat_penalty` |
| `numPredict` | integer >= -1 | `--n-predict` | Modelfile `num_predict` |
| `gpuLayers` | integer >= 0 or `"auto"` | `-ngl` | Modelfile `num_gpu` |
| `threads` | integer >= 1 or `"auto"` | `-t` | Modelfile `num_thread` |
| `kvCacheType` | `f16`, `q8_0`, `q4_0` | `--cache-type-k`, `--cache-type-v` | `OLLAMA_KV_CACHE_TYPE` |
| `flashAttention` | boolean | `--flash-attn` | `OLLAMA_FLASH_ATTENTION` |
| `keepAlive` | duration such as `"30m"`, or `-1` (integer) or `"-1"` (string) | refused | `OLLAMA_KEEP_ALIVE` |

This is the implemented rendering table, **unverified against a live runtime**. In particular,
do not assume an installed Ollama or llama.cpp version accepts every rendered spelling. `"auto"` omits the
corresponding numeric flag/parameter; `flashAttention: false` does not emit llama-server's flag.

The commands it runs: Ollama is `<binary> serve` with the environment above; llama-server is `<binary> -m <file>`
(or `-hf <repo>`) `--ctx-size <n> --parallel <n> --host <bind> --port <port> --jinja`, with the key (when the entry has one) in the
child's environment as `LLAMA_API_KEY` -- llama.cpp's documented spelling of `--api-key` ("(env: LLAMA_API_KEY)" in
`tools/server/README.md`) -- so it is never on a command line that a same-user process listing can read. The
`--jinja` chat-template flag is always passed; kaarne does not check that the chosen model's template supports tools.

A broken edit never takes a working server down. With the file above changed to `"bind": "0.0.0.0"`, the status
file says (the server list stays as it was):

```text
"configError": "<path>: servers[0] (\"bad\"): bind \"0.0.0.0\" is not a loopback address -- refused. Wave 1 of the model host serves this machine only; ...
```

## 5. Files in `KAARNE_HOME`

| File | Written by | Holds |
| --- | --- | --- |
| `model-host.json` | you, `kaarne setup`, or a control command | the desired state (section 4) |
| `model-host-status.json` | the host, atomically | state of the host and each server (below) |
| `model-host-process.json` | the host | pid, start time and image of the running host: what `stop` and the singleton read |
| `model-host-stdout.log` | a detached host | its console output |
| `model-host-logs/<name>.log` | the host | each server's output, size-capped and rotated |
| `model-host-client.json`, `model-host-secrets.local.json`, `model-host-commands.json` | `register` and the control client | server URL; the runner token (owner-only file); the newest 256 handled command ids |
| `model-host-pending.json` | a kaarne server's download request (parked), `pull --confirm/--deny` | `{"pending": [{id, link, requestedBy, requestedAt}]}` |
| `model-host-downloads.json` | `kaarne model-host pull` | the newest 20 pulls: state, progress, error |
| `<modelStore>/kaarne/<name>__<tag>.json` | verified pull | kaarne card: schema 1, store ref, origin, blob digest, size, optional GGUF facts and available runtimes; Ollama's `manifests/` and `blobs/` remain the model data |
| `<modelStore>/kaarne/<name>__<tag>.delete-mark.json` | `rm`, then the host reaper | 24-hour deletion mark (`schema`, `name`, `markedAt`, `markedBy`); not a model blob |

`model-host-status.json` carries, for the host: `state` (`running`, `stopping`, `stopped`), `pid`, `startToken`,
`config`, `configError` (null when the file is valid), `recovered` (servers a hard-killed predecessor left behind
that this host stopped), `updatedAt`, `control` while a control client runs, and `pendingDownloads[]`,
`downloads[]` (a pull whose process is gone reads `interrupted`) and `markedForDeletion[]` (section 3, `pull` and
`rm`). Per server: `state`
(`stopped`, `starting`, `loading`, `ready`, `backoff`, `failed`), `reason`, `pid` and `startToken` of the child it
holds, `contextTokens` (desired) and `effectiveContextTokens` (read from llama-server `/props` once ready; null for
Ollama, whose context is a per-request setting), `restarts`, `configRestarts`, `lastError`, `commandLine` (the
key redacted). Example, an entry whose binary does not exist:

```text
"state": "backoff",
"reason": "spawn failed: AgentProcess::spawn: CreateProcessW failed; restarting in 1000ms (failure 1 of 5)",
"commandLine": "C:/nonexistent/ollama.exe serve",
```

After five failed starts in a row the state becomes `failed` and stays there until the entry is changed or the host is
restarted. A port that something else already serves is also `failed` (`foreign`): the host reports it and never
starts over it or kills it.
If a host is killed hard, the next `run` reads the status file and stops any server it left behind, only when the pid
is still that very process (pid and start token both match); anything else is never touched.

## 6. Control from a kaarne server (optional)

The file is always the single truth. A kaarne server can also change it: the Settings page of an endpoint shows
"Managed by model host", the configured versus effective context, and Apply / Restart / Stop. The host calls the
server, never the other way round: no control port is opened on the model device.

1. An admin mints a token for the host once: `POST /api/runners` with `{"label":"GPU box","modelHost":true}`. The
   response (201) carries the 64-hex-digit `token`, shown once, stored on the server as a hash.
2. On the model-host machine, put the token in an environment variable and register:

   ```powershell
   $env:KAARNE_MODEL_HOST_TOKEN = "<token>"
   kaarne.exe model-host register --server http://kaarne-server:8779 --token-env KAARNE_MODEL_HOST_TOKEN
   ```

   The token is read once from the variable (never from the command line) and stored in
   `model-host-secrets.local.json`; the server URL goes to `model-host-client.json`. A running host picks the
   registration up when it is started again (`model-host stop`, then `run`).
3. Link the endpoint to that host and server name with `PUT /api/endpoints/:id/model-host`
   `{"runnerId","server"}` (admin). The Settings page on this tip shows a linked endpoint and offers Apply / Restart /
   Stop (Apply is `POST /api/endpoints/:id/apply-context`), but has no control for creating the link itself.

The host polls `GET /api/runners/me/commands` every 10 seconds (that is also its heartbeat; a runner reads as stale
after 60 seconds) and posts its status file to `POST /api/runners/me/model-host-status`. Commands: `model_apply`
merges `desired` onto the local entry of that name, validates the merged file with the same parser, and writes
`model-host.json` atomically; `model_stop` stops that server and holds it stopped (not persisted: a `model_apply` for
it, or a restart of the host, starts it again). A command for a server name not in the file is refused, never
created. A 401 stops polling for good until the host restarts (the status file shows `control.state`
`unauthorised`); the model servers keep running.

Three additional command kinds are shipped on `POST /api/runners/:id/commands` (admin):

| Kind | Payload | On the device |
| --- | --- | --- |
| `model_pull` | `{"link":"qwen3:8b"}` | Parks a request in `model-host-pending.json`; never downloads until `model-host pull --confirm <id>` and a typed `yes` on that device. `--deny <id>` discards it. |
| `model_serve` | `{"name":"qwen3:8b","kind":"ollama","port":11435,"contextTokens":32768}`; optional `parallel`, `runtime` | Validates a ready store model and adds a server entry to `model-host.json`; no download. API `kind` is `ollama` or `llama_server` (underscore). |
| `store_set` | `{"path":"C:/KaarneModels"}` (absolute) | Sets `modelStore` in `model-host.json`; refuses to repoint a running managed Ollama. |

`GET /api/local-models` is a read-only aggregate for the Local models page: `hosts[]` and `endpoints[]`.
It requires an admin and a loopback request; a remote browser receives 403. A host's `sameMachine` flag is
derived from the machine fingerprint, not from a browser claim. Store-changing actions still go through the
queued commands and the device-local typed-yes gate. No direct pull through the dashboard is possible.

Limits: read from the code, not exercised by a test: under `KAARNE_LAN_SCOPE=mobile` (LAN requests restricted to
paired phones) a model host on another machine may be refused; leave the scope at its default, `full`. A command is delivered at most once (no redelivery); a host that dies after a
poll reconciles from its own file.

## 7. What is not built

| Item | State |
| --- | --- |
| Live acceptance: a real Ollama / llama-server started with a chosen context, kept up through a daemon redeploy, on the owner's machine | not done; automated tests use stand-ins; a person has to be present for it |
| Child processes and the model host on Linux; WSL as the second device | Linux build proof shipped; actual WSL adoption and real-host smoke remain pending |
| A model host serving another device (non-loopback bind, key required) | refused today |
| Installing a model server and downloading a model after a yes on the device | Installer not built; `model-host pull` with local typed yes is built for an existing managed Ollama. Direct `.gguf` URLs are out. |
| `kaarne desktop` and one Ollama-layout model store shared by both runtimes | Built; live desktop/store acceptance pending. Remove is a 24-hour mark, not immediate deletion. |
| A wizard Storage step (SQLite preselected, Postgres by env-var name) | pending |
| Codex on a local endpoint; the live acceptance matrix against real Ollama and llama-server | built / not run |
| Windows service (`--service`), Scoop bucket, PWA | deferred or parked |
