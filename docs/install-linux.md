# Installing kaarne 1.4.0-beta on Linux (instructions for an agent)

This file is the complete, unattended install of kaarne 1.4.0-beta on Linux x86_64 (glibc 2.38 or newer). It is
written for an AI agent (Claude Code or Codex) to execute step by step, and for a human to read. It ships inside the
Linux release tarball as `INSTALL.md`. The Windows guide is `docs/install.md` in the source repository (PowerShell); it
is not part of this package and nothing in it applies here.

> The tarball, its checksum file and the installer script that this guide installs are available with the first
> tagged release; none is published yet. Until then, build kaarne from source (see `README.md`).

The binary is **`kaarne`**.

How to read it:

- Every step has **a command**, **the output it must produce**, and **what to do if the output differs**.
- Run the commands exactly as written, in order, in **one** `bash` session that stays open between steps (the token of
  step 5 lives in that shell's environment only, see rule 1). Do not improvise.
- Output is compared **line by line**. Text in `<ANGLE BRACKETS>` is a per-run value (a path, a pid, a timestamp, a
  commit id); the line after each output block says which placeholders vary and what shape they have. Everything else
  must match character for character, with one exception: where a line below shows an em dash (U+2014, `—`), kaarne
  prints that character; a terminal or log that cannot show it may deliver an ASCII hyphen `-`. Either one counts as a
  match; any other difference does not.
- If any step's output differs from what is shown: **stop, change nothing else, and report** the step number, the
  command, the expected output and the actual output. Do not try to repair the install and carry on.

## 0. Rules (read these before touching anything)

1. **Secrets are environment-variable NAMES, never values.** The kaarne token is held in the environment variable
   `KAARNE_TOKEN`. Provider keys are read from environment variables named in the steps (`ANTHROPIC_API_KEY`,
   `OPENAI_API_KEY`). A secret value is never written into a file you create, a command line, a log, a transcript or a
   report. Where a command prints a token, the step below captures the output into a variable and shows it redacted. If
   you ever see a token in plain text in your own output, say so in your report and treat that token as burned (see
   section 8, "Lost or leaked token"). Because the token is kept only in the shell's environment, a harness that starts a
   new shell per command loses it: use one persistent shell, or hand the token to the next shell through the owner's
   secret store, never through a file or a command line.
2. **Nothing is interactive.** Every command below runs to completion without a prompt. The setup wizard is always run
   with `--yes`. If a command waits for input, stop and report.
3. **Stop at the first difference.** See above. A "mostly the same" output is a difference.
4. **No judgement calls.** Where a value depends on the machine, a rule below picks it. If no rule applies, stop and
   report.
5. **Each block is self-contained.** Every command block after step 1 begins by loading the variables file that step 1
   writes, so a block can be re-run on its own. The variables file holds no secret.
6. **Only what is listed.** Do not install anything else, do not use `sudo`, do not change firewall or other security
   settings (kaarne binds `127.0.0.1` only and needs no change), do not touch another kaarne installation on this
   machine. Nothing here needs root.

## 1. Prerequisites and what you must be handed

| Needed | How to check |
| --- | --- |
| Linux on x86_64 | `uname -m` prints `x86_64` |
| **glibc 2.38 or newer** and libstdc++ from GCC 13 or newer (`GLIBCXX_3.4.32`) | `ldd --version \| head -1` ends in `2.38` or higher |
| `bash`, `tar`, `sha256sum` (coreutils) | `command -v tar sha256sum` prints two paths |
| `git`, and a git repository to wire kaarne to | `git --version` prints a version; `git -C <repo> rev-parse --git-dir` succeeds |
| Claude Code (`claude`) and/or Codex CLI (`codex`) | `claude --version` / `codex --version` print a version |
| No compiler, no Node, no Python, no root, no `curl` (the install below uses a local file) | nothing to check |

The binaries are built on Ubuntu 24.04 (glibc 2.39) and link only `libc`, `libm`, `libstdc++` and `libgcc_s`
dynamically; the highest symbol version they need is `GLIBC_2.38`. So:

- **Ubuntu 24.04, Arch/EndeavourOS and other current rolling distributions**: fine.
- **Ubuntu 22.04, Debian 12, RHEL/Rocky 9 and anything older**: the binary will not start (`version 'GLIBC_2.38' not
  found`). Stop at step 2 and report; there is no workaround short of a newer system or a build from source.
- Debian 13 and Fedora are expected to work by their symbol versions but have not been tested.

What each optional tool is needed for, and what to do when it is absent (a fresh VM may have none of the three):

| Tool | Needed for | When absent |
| --- | --- | --- |
| `git` | the project you wire: step 1 (`PROJECT` must be a git repository), registering it (step 5) and wiring it (step 9); kaarne's repository discovery and doctor read git | install git first. Without it, stop at step 1 and report; do not make up a project folder |
| `claude` (Claude Code) | step 13b only (the harness round trip); step 9 writes `.mcp.json` / `CLAUDE.md` / hooks as plain files and does not run it | skip step 13b; 13a still proves the MCP path |
| `codex` (Codex CLI) | step 13c only; step 10 writes `.codex/config.toml` as a plain file and does not run it | skip step 13c (and step 10 if the owner does not use Codex); 13a still proves the MCP path |
| `systemd --user` | step 6 and step 7a (the service route) | use the `--detach` route, step 7b, and skip the unit file |

The owner hands you **three files in one folder** (there is no public download in 1.4.0-beta, so `curl | sh` from
GitHub does not work for this package):

1. `kaarne-1.4.0-beta-linux-x64.tar.gz` — the package. This file, `INSTALL.md`, is inside it; if you are reading this
   from the unpacked package you already have the tarball's contents, but step 2 needs the tarball itself.
2. `kaarne-1.4.0-beta-linux-x64.tar.gz.sha256` — its SHA-256 (the installer verifies it).
3. `install.sh` — the installer script of the same release. It is **not** inside the tarball; it lives at the root of the
   tagged commit, so the owner copies it beside the tarball.

If any of the three is missing, stop and report. Copy the folder to a local disk first: a shared-folder mount can be
`noexec`.

## 2. Roles: which sections you follow

kaarne runs in combinable roles. Pick by the owner's instruction; if none was given, use **server + client on one
machine**, which is what the numbered steps below install.

| Role | What it is | Sections |
| --- | --- | --- |
| `server` | The long-lived daemon: database, dashboard, REST and MCP over HTTP on `127.0.0.1:8779` by default. On Linux it runs as a `systemd --user` unit (or detached, without one). | steps 1-8, 11, 12; section 5 |
| `client` | A machine that talks to a server over HTTP: only the project files (`.mcp.json`, `CLAUDE.md`, hooks) and a token. | steps 1-3, step 9a, step 13; section 5 |
| `local` | kaarne runs as a per-session stdio child of the agent, no daemon, no token. | section 5 |
| `dashboard` | The browser pointed at a server. There is no desktop shell in the Linux package. | section 5 |
| `model-host` | Runs a local model server for kaarne agents. | not covered here: see `docs/model-host.md` in the source repository; the package ships its unit as `service/systemd/kaarne-model-host.service` |

## 3. Install (steps 1-3)

### Step 1. Write the variables file

Replace the three `<...>` values with real absolute paths (the folder the owner gave you, and the git repository to
wire), then run the block. Nothing else in the block may be edited.

- `PROJECT` must be an existing directory that is a git repository, with no trailing slash.
- `PORT`: 8779 is the default. If something already listens on it the block picks the next free port by itself (8780,
  8781, ...). **Testing only:** run `PORT=18779` on a line before the block and the block keeps it unless it is busy.
- **Scratch mode (testing only, never for a real install):** start the whole session with `HOME=<an empty scratch
  directory> bash`. Everything below hangs off `$HOME` (install root, data root, database, unit), so a scratch `HOME`
  keeps a trial away from a real install. Use a free port that is not 8779.

```bash
SRC='<ABSOLUTE PATH of the folder holding the tarball and install.sh>'
PROJECT='<ABSOLUTE PATH of the git repository to wire>'
PORT="${PORT:-8779}"
while ss -ltn 2>/dev/null | grep -q "[:.]$PORT[[:space:]]"; do PORT=$((PORT + 1)); done
mkdir -p "$HOME/.kaarne"
cat > "$HOME/.kaarne/install-vars.sh" <<EOF
# Written by INSTALL.md step 1. Holds no secret. Source it at the top of every block.
for v in \$(env | cut -d= -f1 | grep -E '^KAARNE_' | grep -v '^KAARNE_TOKEN\$'); do unset "\$v"; done
unset CLAUDE_PROJECT_DIR
SRC='$SRC'
PROJECT='$PROJECT'
PORT=$PORT
WORKSPACE=main
REPOKEY=\$(basename "\$PROJECT" | tr 'A-Z' 'a-z' | sed 's/[^a-z0-9._-]/-/g')
INSTALL="\$HOME/.kaarne"
KAARNE_BIN="\$INSTALL/current/kaarne"
UNIT="\$HOME/.config/systemd/user/kaarned.service"
export PATH="\$INSTALL/current:\$PATH"
export KAARNE_HTTP_PORT=\$PORT
EOF
. "$HOME/.kaarne/install-vars.sh"
echo "port=$PORT repokey=$REPOKEY"
ls "$SRC" | sort
git -C "$PROJECT" rev-parse --git-dir
```

Expected output:

```text
port=<PORT> repokey=<REPO-KEY>
install.sh
kaarne-1.4.0-beta-linux-x64.tar.gz
kaarne-1.4.0-beta-linux-x64.tar.gz.sha256
<GIT-DIR>
```

`<GIT-DIR>` is `.git` (or a path, for a worktree). `<REPO-KEY>` is the project's folder name lower-cased with every
character outside `a-z 0-9 . _ -` replaced by `-`. The `ls` listing may carry other files the owner put there (for
example a `README`); the three above must be present. `KAARNE_HTTP_PORT` is exported so that `kaarne --stop` and
`kaarne doctor` use the same port as the daemon.

If it differs: stop and report.

### Step 2. Check glibc, verify the package and install it

`install.sh` verifies the SHA-256, unpacks the tarball into `~/.kaarne/versions/1.4.0-beta`, points
`~/.kaarne/current` at it, runs `kaarne --version` and refuses to say "Installed" unless that exits 0 and prints the
package's version, then adds `~/.kaarne/current` to your shell's rc file (`~/.bashrc`, `~/.zshrc` or `~/.profile` by
`$SHELL`). `KAARNE_SKIP_SETUP=1` stops it before it starts the interactive wizard (this guide runs the wizard itself with
`--yes`).

```bash
. "$HOME/.kaarne/install-vars.sh"
ldd --version | head -1
cd "$SRC" && sha256sum -c kaarne-1.4.0-beta-linux-x64.tar.gz.sha256
KAARNE_SKIP_SETUP=1 sh "$SRC/install.sh" --source "$SRC/kaarne-1.4.0-beta-linux-x64.tar.gz"
echo "exit=$?"
```

Expected output:

```text
ldd (<DISTRO-STRING>) <GLIBC>
kaarne-1.4.0-beta-linux-x64.tar.gz: OK
==> Installing kaarne from local source <SRC>/kaarne-1.4.0-beta-linux-x64.tar.gz into <HOME>/.kaarne
==> Verifying checksum
==> Checksum OK
==> Unpacking <SRC>/kaarne-1.4.0-beta-linux-x64.tar.gz
==> Installing into <HOME>/.kaarne/versions/1.4.0-beta
==> Verifying the installed binary: <HOME>/.kaarne/current/kaarne --version
==> Verified: kaarne 1.4.0-beta (<COMMIT>, built <UTC>)
==> Adding <HOME>/.kaarne/current to PATH via <RC-FILE>
==> Installed kaarne 1.4.0-beta to <HOME>/.kaarne/current
==> Open a new shell (or 'source <RC-FILE>') for PATH to pick it up there.
==> KAARNE_SKIP_SETUP=1 set — skipping 'kaarne setup'. Run it yourself with: <HOME>/.kaarne/current/kaarne setup
exit=0
```

`<GLIBC>` must be `2.38` or higher (for example `2.39`). `<COMMIT>` is 7-40 lower-case hex characters, or the word
`unknown` for a package built from a source archive that carries no git history (the version and the file name are
still the real ones); `<UTC>` is `YYYY-MM-DDTHH:MM:SSZ`. On a repeat run the `Adding` line reads `==> <HOME>/.kaarne/current already referenced in
<RC-FILE>`. The installer's own messages name the program `kaarne`.

If the glibc line is below 2.38, or the installer ends with `version 'GLIBC_2.38' not found` or `exit 127`: stop and
report the distribution and the `ldd` line.

### Step 3. Check the version and the package contents

```bash
. "$HOME/.kaarne/install-vars.sh"
kaarne --version
echo "exit=$?"
head -n 1 "$INSTALL/current/VERSION"
ls -1 "$INSTALL/current" | LC_ALL=C sort | tr '\n' ','; echo
```

Expected output:

```text
kaarne 1.4.0-beta (<COMMIT>, built <UTC>)
exit=0
1.4.0-beta
INSTALL.md,MANIFEST.json,VERSION,briefs,charts,codex,hooks,kaarne,kaarne-agent-host,kaarne-index,profiles,service,web,
```

A build that prints `1.4.0-dev` (or any `-dev` suffix) is a development build, not the release: stop and report. The
listing may also show extra links under former program names; ignore them. It has no `kaarne-interrupt-helper` (session interrupts on Linux are POSIX signals) and no desktop shell, and no
`install.sh`. `kaarne-agent-host` is the per-session agent host: kaarne finds it as a sibling of `kaarne`, so always run
`$HOME/.kaarne/current/kaarne` (or the symlinked name on `PATH`), never a copy of the binary moved elsewhere.

If it differs: stop and report. A missing `kaarne-agent-host` or `web` means the package is incomplete.

## 4. The daemon (steps 4-8)

### Step 4. Create the first administrator and keep its token

This prints a bearer token **once**. The block captures the output, keeps the token in `KAARNE_TOKEN` (this shell only)
and prints only a redacted copy. Never print `$KAARNE_TOKEN`.

```bash
. "$HOME/.kaarne/install-vars.sh"
out=$(kaarne --add-principal admin --admin --label 'Install admin' 2>/dev/null); code=$?
tok=$(printf '%s\n' "$out" | grep -E '^ +[0-9a-f]{64} *$' | tr -d ' ')
if [ "$code" -eq 0 ] && [ "${#tok}" -eq 64 ]; then export KAARNE_TOKEN="$tok"; fi
printf '%s\n' "$out" | sed -E 's/[0-9a-f]{64}/<TOKEN>/'
echo "exit=$code"
echo "token-length=${#KAARNE_TOKEN}"
unset out tok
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

`<TOKEN>` is literal here (the block replaced the real 64 hex characters with it). The first command creates the
database at `$HOME/.kaarne/kaarne.db` from any working directory: the default data root is `~/.kaarne`.

If it differs: stop and report. In particular `token-length=0` means no token was captured; do not mint further
principals to retry (see section 8, "Lost or leaked token").

### Step 5. Create the workspace, register the repository, make the administrator a member

```bash
. "$HOME/.kaarne/install-vars.sh"
kaarne --add-workspace "$WORKSPACE" --label 'Main'; echo "exit=$?"
kaarne --add-repo "$WORKSPACE" "$REPOKEY"; echo "exit=$?"
kaarne --set-member "$WORKSPACE" admin --role maintainer; echo "exit=$?"
kaarne --list-principals | cut -f1,2 | tr '\t' ' '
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

If it differs: stop and report. `constraint failed` on `--add-workspace` or `--add-repo` means the database already
holds that name: this is not a clean install. Do not continue.

### Step 6. Write the server unit (`kaarne setup --role server`)

The server runs as a `systemd --user` unit: it runs as you, so there is no dedicated account, no root and no
`/etc/systemd/system`. `kaarne setup --role server` fills the packaged template
(`$HOME/.kaarne/current/service/systemd/kaarned.service`) and writes it to a path you name. **`--unit-path` is required
together with `--yes` on Linux** (setup will not guess where to write the unit). Setup never runs `systemctl`. The same
command copies the two default briefs into the project (`--seed-briefs`).

Run this in the **same shell environment** as steps 4-5 (the unit records the data root that this shell's `kaarne`
resolves, see below), and with the `kaarne` from `$HOME/.kaarne/current`.

If this machine has no `systemd --user` (a container, WSL without systemd), skip this step and use step 7b.

```bash
. "$HOME/.kaarne/install-vars.sh"
mkdir -p "$(dirname "$UNIT")"
kaarne setup --yes --role server --seed-briefs --project-root "$PROJECT" --port "$PORT" --unit-path "$UNIT" | grep -E '^(kaarne setup:|-----|Write this|Environment=|ExecStart=|WorkingDirectory=)'
echo "exit=${PIPESTATUS[0]}"
grep -c '^Environment="KAARNE_REPO_ROOT=' "$UNIT"
```

Expected output:

```text
kaarne setup: detected state —
----- systemd user unit (<UNIT>) -----
WorkingDirectory=<HOME>/.kaarne/versions/1.4.0-beta
Environment="KAARNE_HTTP_PORT=<PORT>"
Environment="KAARNE_HTTP_BIND=127.0.0.1"
Environment="KAARNE_PROJECT_ROOT=<PROJECT>"
Environment="KAARNE_REPO_ROOT=<HOME>"
ExecStart="<HOME>/.kaarne/versions/1.4.0-beta/kaarne"
-----------------------------------------------------------------
Write this to <UNIT>? -- auto-confirmed (--yes)
kaarne setup: wrote <UNIT>
kaarne setup: copied 2 brief(s) into <PROJECT>/.kaarne/briefs
kaarne setup: done. Next steps —
exit=0
1
```

What the unit does, and why it is correct as written:

- `KAARNE_REPO_ROOT=<HOME>` pins the directory that holds the data root (`<HOME>/.kaarne/kaarne.db`): the one your shell's
  `kaarne` opens. The service and the commands you type therefore use **one** database, and the token of step 4 is
  accepted by the daemon. Do not delete this line, and do not add `KAARNE_HOME` to the unit. (Earlier
  builds wrote only the project-root line, which made the service open `<PROJECT>/.kaarne/kaarne.db` and reject that
  token with HTTP 401; the packaged template no longer has that defect, and no workaround is needed.)
- `KAARNE_PROJECT_ROOT=<PROJECT>` stays: it is the checkout the daemon treats as primary.
- The unit pins the **version directory** (`versions/1.4.0-beta`), not the `current` link: after an upgrade re-run this
  step (section 6).
- `NoNewPrivileges=true`, `Restart=on-failure`, `Type=simple` (the daemon runs in the foreground; the unit never uses
  `--detach`). The unit is a user unit with `WantedBy=default.target`.

The block shows only the setup lines, the unit's own key lines, and the confirmation line; setup prints the whole unit
text and the following "next steps" text as well (`1.` mint the first principal, `2.` roots, `3.` the `systemctl --user`
commands, `4.` stop it): this guide's steps 4 and 7 replace them. The em dash at the end of the first and last setup
lines is the em dash of the reading rule at the top. If the briefs are already there (a repeat run), the `copied` line
reads `kaarne setup: briefs — <PROJECT>/.kaarne/briefs already has every shipped brief, nothing to change.`; that is
fine.

If it differs: stop and report. `--unit-path is required together with --yes` means the flag was lost.
`could not find the systemd unit template` means the package is incomplete or `kaarne` was not run from
`$HOME/.kaarne/current`.

### Step 7. Start the daemon

Pick **one** route. The two never run together on the same port.

**7a. As a `systemd --user` service (the route when step 6 ran).**

```bash
. "$HOME/.kaarne/install-vars.sh"
systemctl --user daemon-reload
systemctl --user enable --now kaarned; echo "exit=$?"
sleep 3
systemctl --user is-active kaarned
curl -s -o /dev/null -w 'status-without-token=%{http_code}\n' "http://127.0.0.1:$PORT/api/status"
```

Expected output:

```text
Created symlink <HOME>/.config/systemd/user/default.target.wants/kaarned.service → <UNIT>.
exit=0
active
status-without-token=401
```

(The `Created symlink` line comes from systemd; its wording and arrow depend on the systemd version, and it is absent
when the unit was already enabled. `curl` is used here for a loopback check only; if it is missing, use step 8's
check from a tool you have.) `401` is correct: `/api/status` needs the token.

The service stops with the end of your login session unless lingering is on. To keep it running after you log out
(optional; this is a decision for the owner, it changes the machine's session policy):

```bash
loginctl enable-linger "$USER"
```

Stop it with `systemctl --user stop kaarned` (SIGTERM; the daemon drains as for `--stop`). Its log is
`journalctl --user -u kaarned`.

If `is-active` prints `failed` or `inactive`, or `systemctl --user` says it cannot connect to the bus ("Failed to
connect to bus"): stop and report the output of `systemctl --user status kaarned --no-pager` and
`journalctl --user -u kaarned -n 30 --no-pager`. A "Failed to connect to bus" means there is no user systemd in this
session; use 7b instead only if the owner agrees.

**7b. Detached, without a service (a container, WSL without systemd, or the owner's choice).**

```bash
. "$HOME/.kaarne/install-vars.sh"
kaarne --detach --port "$PORT"
echo "exit=$?"
```

Expected output:

```text
Kaarne data root: <HOME>/.kaarne (source=default)
Kaarne daemon detached: pid=<PID> port=<PORT> (http://127.0.0.1:<PORT>/api/status answered HTTP 401)
  server.log:            <HOME>/.kaarne/logs/recent/server.log
  stdout/stderr:         <HOME>/.kaarne/daemon-stdout.log
  record:                <HOME>/.kaarne/daemon-process.json
  stop it with:          kaarne --stop --port <PORT>
exit=0
```

`HTTP 401` is correct. Stop it with `kaarne --stop --port "$PORT"`, which prints `kaarne --stop: the daemon on port
<PORT> stopped -- stopped pid(s): <PID>; after <N> ms`. The detached daemon does not survive a reboot; use the service
route for that.

**Never start a daemon from the kaarne source checkout, from an agent session's shell, or from any shell that inherited
a kaarne session environment without a scratch `HOME`.** Step 1's variables file clears the `KAARNE_*`
variables for exactly that reason; do not export them again.

If it differs: stop and report. Common causes are in section 8 ("Port busy").

### Step 8. Check the running daemon

```bash
. "$HOME/.kaarne/install-vars.sh"
curl -s "http://127.0.0.1:$PORT/api/version" | grep -o '"version":"[^"]*"\|"schemaVersion":[0-9]*'
curl -s -o /dev/null -w 'status-with-token=%{http_code}\n' -H "Authorization: Bearer $KAARNE_TOKEN" "http://127.0.0.1:$PORT/api/status"
curl -s -H "Authorization: Bearer $KAARNE_TOKEN" "http://127.0.0.1:$PORT/api/status" | grep -o '"dataRoot":{[^}]*}\|"migrationsPending":[a-z]*'
curl -s -o /dev/null -w 'dashboard-http=%{http_code}\n' "http://127.0.0.1:$PORT/"
```

Expected output:

```text
"schemaVersion":<SCHEMA>
"version":"1.4.0-beta"
status-with-token=200
"dataRoot":{"path":"<HOME>/.kaarne","source":"<SOURCE>"}
"migrationsPending":false
dashboard-http=200
```

`<SCHEMA>` is the database schema number of this build (an integer). `<SOURCE>` is `default` when the daemon was started
with `--detach` (7b) and `repo-root` when it was started by the unit (7a): the unit sets `KAARNE_REPO_ROOT`, and the
path is `<HOME>/.kaarne` in both cases. That the path is the same in both is the point: one database. The lines
come in the order the keys appear in the reply (alphabetical on this build); the grep pulls each key out on its own. The dashboard is mounted from
`$HOME/.kaarne/current/web` without any extra setting; **first-run URL: `http://127.0.0.1:<PORT>/`**, sign in with the
administrator token.

If it differs: stop and report. A `401`/`403` for `status-with-token` means `KAARNE_TOKEN` is empty or wrong, or (service
route) the unit does not carry `KAARNE_REPO_ROOT` (step 6's last line printed something other than `1`) and the daemon
opened a different database.

## 5. Wire the project to the daemon (steps 9-10)

### Step 9. Claude Code: `.mcp.json`, `CLAUDE.md`, hooks

**9a. Wire the project (`--role client`).** It merges, never overwrites, three project files: `<PROJECT>/.mcp.json` (the
kaarne MCP server over HTTP, whose token is the text `${KAARNE_TOKEN}`, expanded by Claude Code from its environment, so
no secret is written), `<PROJECT>/CLAUDE.md` (the `<kaarne>` section) and `<PROJECT>/.claude/settings.json` (the guard and
digest hooks). A project that has none of them yet is fine: the wizard creates them. The daemon must be running (step 7)
and `KAARNE_TOKEN` set (step 4): the wizard probes the server first.

```bash
. "$HOME/.kaarne/install-vars.sh"
kaarne setup --yes --role client --port "$PORT" --url "http://127.0.0.1:$PORT" --token-env KAARNE_TOKEN --project-root "$PROJECT" --workspace "$WORKSPACE" --repo "$REPOKEY" | grep -E '^(kaarne setup:|kaarne-index --init)'
echo "exit=${PIPESTATUS[0]}"
```

Expected output:

```text
kaarne setup: detected state —
kaarne setup: probing http://127.0.0.1:<PORT>/api/me ...
kaarne setup: connected as "admin".
kaarne setup: wrote <PROJECT>/.mcp.json
kaarne setup: would create <PROJECT>/CLAUDE.md (0 existing byte(s), all preserved outside the block).
kaarne setup: wrote <PROJECT>/CLAUDE.md
kaarne-index --init --hooks: <PROJECT>/.claude/settings.json.kaarne-setup-preview.tmp now has the digest/capture/steering hook block for "main/<REPO-KEY>".
kaarne-index --init --hooks: <PROJECT>/.claude/settings.json now has the digest/capture/steering hook block for "main/<REPO-KEY>".
kaarne setup: wrote <PROJECT>/.claude/settings.json
kaarne setup: done. Next steps —
exit=0
```

The block shows only the lines starting `kaarne setup:` or `kaarne-index --init`; the wizard also prints the planned file
contents between them. The dash at the end of the `detected state` and `Next steps` lines is the em dash of the reading
rule. If the project already had a `CLAUDE.md`, the `would create` line reads `would prepend the <kaarne> block to` (no
`<kaarne>` block yet) or `would replace the Kaarne block (<kaarne>) in place within` (an older
block), with the file's size as the byte count; both are fine. The `.mcp.json` it writes registers the server under the
key `kaarne`.

If it differs: stop and report. `the server has no principals yet` means step 4 did not complete. `could not reach` /
`connection refused` means the daemon is not running (step 7).

*A client on another machine (no daemon there):* run only 9a, with `--url http://<SERVER-HOST>:<PORT>` and the token
already in the `KAARNE_TOKEN` environment variable of that machine. Its expected output is the same.

*`--role local` instead (no daemon, no token):* `kaarne setup --yes --role local --project-root "$PROJECT"` writes a
stdio `.mcp.json` whose command is `kaarne` (the brand binary name; `--command` overrides it), so Claude Code starts
kaarne itself as a per-session child. Without `--workspace` the `CLAUDE.md` section is skipped with `CLAUDE.md <kaarne>
section — skipped. cannot render ... macro(s) unavailable here ...: workspace`; pass `--workspace WS` (and `--repo KEY`)
on a registered repository to get it. This guide does not use `local` for its checks.

### Step 10. Codex: merge the kaarne MCP server into `.codex/config.toml`

Skip this step if the owner does not use Codex. Codex starts kaarne itself as a stdio child, so this wiring needs no
token and no daemon port; it needs the installed `kaarne`, the project folder and the kaarne home.

The package carries the template at `$HOME/.kaarne/current/codex/config.toml.example`. Its placeholders are
`/absolute/path/to/kaarne` (the installed binary: `$HOME/.kaarne/current/kaarne`), `/absolute/path/to/checkout` (`cwd`
and the project root: `$PROJECT`), `/absolute/path/to/primary-repository` (the repository-root variable: what holds the
database's folder, `$HOME` on a default install, so this stdio kaarne opens the daemon's database and not one under the
project) and `/absolute/path/to/kaarne-home` (`$HOME/.kaarne`). The block reads the template, replaces the four
placeholders and appends the result to `<PROJECT>/.codex/config.toml`. If that file already contains a kaarne table
(`[mcp_servers.kaarne]`), or the template is missing, it stops without writing (merge
by hand in the first case: keep the existing table and add any key the template has that it lacks).

```bash
. "$HOME/.kaarne/install-vars.sh"
dir="$PROJECT/.codex"; file="$dir/config.toml"; tpl="$INSTALL/current/codex/config.toml.example"
mkdir -p "$dir"
if [ ! -f "$tpl" ]; then
  echo 'codex-template-missing-STOP'
elif [ -f "$file" ] && grep -Eq '^\[mcp_servers\.kaarne\]' "$file"; then
  echo 'codex-config=already-has-kaarne-STOP'
else
  toml=$(sed -e "s|/absolute/path/to/kaarne-home|$INSTALL|g" -e "s|/absolute/path/to/kaarne|$KAARNE_BIN|g" -e "s|/absolute/path/to/checkout|$PROJECT|g" -e "s|/absolute/path/to/primary-repository|$HOME|g" "$tpl")
  if printf '%s\n' "$toml" | grep -Eq '/absolute/path/to/[A-Za-z]'; then
    echo 'codex-placeholder-left-STOP'
  else
    printf '\n%s\n' "$toml" >> "$file"
    echo 'codex-config=written'
  fi
fi
grep -E '^\[mcp_servers\.kaarne' "$file" | tr '\n' ' '; echo
```

Expected output:

```text
codex-config=written
[mcp_servers.kaarne] [mcp_servers.kaarne.env]
```

Codex reads a project's `.codex/config.toml` **only for a trusted project**. Trusting is a one-time decision of the
person who owns the Codex installation (Codex asks on first use in that folder, or the owner adds the project to
`[projects.'<PROJECT>']` with `trust_level = "trusted"` in `~/.codex/config.toml`); an agent does not do it on its own.
Without it Codex ignores the file and the kaarne tools are absent (step 13c shows how to tell).

If the first line is `codex-config=already-has-kaarne-STOP`, `codex-template-missing-STOP` or
`codex-placeholder-left-STOP`: stop and report; do not overwrite the existing table.

## 6. Roster and verification (steps 11-13)

### Step 11. Import the shipped agent profiles

The package carries nine default role profiles (Chief, Overseer, Planner, Implementer, Senior Implementer,
Investigator, Senior Investigator, Verifier, pre-Legal). They ship with `model` and `effort` blank, so they run on whatever the
endpoint default is. The import skips profiles that already exist, so it is safe to repeat.

```bash
. "$HOME/.kaarne/install-vars.sh"
kaarne --import-profiles "$WORKSPACE" "$INSTALL/current/profiles"; echo "exit=$?"
kaarne --import-profiles "$WORKSPACE" "$INSTALL/current/profiles"; echo "exit=$?"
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

(`kaarne --import-profiles <workspace> <dir> --dry-run` prints what would happen and writes nothing.) A release that
adds a `suggestedModel` field to the profile files changes the `create` lines only by that field; the `Imported:` line
and the nine names stay the same.

If it differs: stop and report.

### Step 12. `kaarne doctor`

```bash
. "$HOME/.kaarne/install-vars.sh"
kaarne doctor --port "$PORT" --project-root "$PROJECT"
echo "exit=$?"
```

Expected: the first line is `kaarne doctor -- kaarne 1.4.0-beta`, then one line per check, then a summary line, then the
exit line. On this install every check below must read `[ ok ]`:

`binaries` (lists `kaarne, kaarne-index, kaarne-agent-host in <HOME>/.kaarne/current`), `web_root`, `home`, `config` (may
read `[skip]` when no `config.json` exists yet), `database`, `daemon` (`running on 127.0.0.1:<PORT> (port from --port), version
1.4.0-beta, pid <PID>`), `daemon_job` (on Linux the daemon is never in a job object), `agent_hosts`, `admins` (`1 active
admin principal(s)`), `project_mcp_json` (`registers the kaarne server (http)`), `project_claude_md`, `project_hooks`,
`profiles` (`main: 9 (...)`), `briefs` (`2 brief(s); all 0 ref(s) the profiles name are present`) and the eight
`legacy_*` checks. `endpoints` and `remote_access` read `[skip]` (nothing configured). `daemon_witness` depends on the
route:

- **service route (7a):** `[skip]` (a foreground daemon starts no death witness).
- **`--detach` route (7b):** `[FAIL] daemon_witness ... no death witness is alive ... no witness record`. This is a known
  gap of the POSIX `--detach` (still open): with it the summary reads `some checks failed: <N> ok, <W> warn,
  1 failed, <M> skipped` and the exit is 1, and that single line is the only acceptable failure. Everything else must be
  as above.

The success summary is `all checks passed: <N> ok, <W> warn, 0 failed, <M> skipped` with `exit=0` (service route). Any other first
word, or any `[FAIL]` other than the `daemon_witness` line on route 7b, is a failure.

If it differs: stop and report the failing line(s). Each `[FAIL]` line is followed by a `fix:` line; section 8 lists the
most likely ones.

### Step 13. First round trip from the agent's own harness

A `ping` proves the whole MCP path (project file, token, daemon). Do **A** first (it needs no harness), then the harness
check for the agent you are.

**13a. Harness-independent check (MCP over HTTP).**

```bash
. "$HOME/.kaarne/install-vars.sh"
H=(-H "Authorization: Bearer $KAARNE_TOKEN" -H 'Accept: application/json, text/event-stream' -H 'Content-Type: application/json')
curl -s "${H[@]}" "http://127.0.0.1:$PORT/mcp" -d '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"ping","arguments":{}}}' | grep -o '"isError":[a-z]*\|"pong":[a-z]*\|"message":"pong"\|"version":"[^"]*"'
curl -s "${H[@]}" "http://127.0.0.1:$PORT/mcp" -d '{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"search","arguments":{"query":"kaarne","scope":"all"}}}' | grep -o '0 hit(s) for \\"kaarne\\"'
```

Expected output:

```text
"isError":false
"message":"pong"
"pong":true
"version":"1.4.0-beta"
0 hit(s) for \"kaarne\"
```

(`0 hit(s)` is right: nothing is indexed yet. The reply may arrive as a server-sent-events frame; the greps read the
fields out of either form. The order of the first four lines follows the reply's key order and may differ between
builds; all four must appear.)

**13b. Claude Code.** From the project folder, with `KAARNE_TOKEN` in the environment (step 4), run Claude Code
non-interactively and ask it to call the tool. Claude Code exposes the kaarne tools as `mcp__kaarne__<tool>`:

```bash
. "$HOME/.kaarne/install-vars.sh"
cd "$PROJECT"
o=$(claude -p 'Call the mcp__kaarne__ping tool once and reply with only the value of its message field.' --allowedTools mcp__kaarne__ping </dev/null 2>&1)
[ "$(printf '%s' "$o" | tr -d '[:space:]')" = "pong" ] && echo 'claude-ping=True' || echo 'claude-ping=False'
```

Expected output: `claude-ping=True`

Interactive Claude Code asks once to approve the project's `kaarne` MCP server (`claude mcp list` shows it as
`kaarne: http://127.0.0.1:<PORT>/mcp (HTTP) - ⏸ Pending approval` until then); approving is a decision for the person at
the keyboard, and the `-p` form above does not need it. After approval, the agent calls `mcp__kaarne__ping` and
`mcp__kaarne__search(query="kaarne", scope="all")` like any other tool; if the tools are deferred, load them with
`ToolSearch(query="select:mcp__kaarne__ping,mcp__kaarne__search")` first.

**13c. Codex.** Codex reads the kaarne server from the project's `.codex/config.toml` (step 10) once the project is
trusted; the check that works with or without trust passes the same keys on the command line, so it proves the Codex +
kaarne side on its own. From the project folder:

```bash
. "$HOME/.kaarne/install-vars.sh"
cd "$PROJECT"
o=$(codex exec --skip-git-repo-check -c "mcp_servers.kaarne.command='$KAARNE_BIN'" -c "mcp_servers.kaarne.cwd='$PROJECT'" -c "mcp_servers.kaarne.env.KAARNE_PROJECT_ROOT='$PROJECT'" -c "mcp_servers.kaarne.env.KAARNE_REPO_ROOT='$HOME'" -c "mcp_servers.kaarne.env.KAARNE_HOME='$INSTALL'" -c "mcp_servers.kaarne.tools.ping.approval_mode='approve'" 'Call the kaarne ping MCP tool once and reply with only the value of its message field.' </dev/null 2>&1)
printf '%s\n' "$o" | grep -qx 'pong' && echo 'codex-ping=True' || echo 'codex-ping=False'
```

Expected output: `codex-ping=True`

(`</dev/null` keeps `codex exec` from waiting on standard input.) To check the file route after the owner has trusted
the project, run the same `codex exec` without the `-c` options; it prints `codex-ping=True` too. If Codex instead says
the tool "isn't available", the project is not trusted yet (or step 10 did not write the file).

If it differs: stop and report. When 13a passes and 13b/13c do not, the daemon is fine and the harness wiring is not
(step 9a / step 10, `KAARNE_TOKEN` missing from the harness's environment, project not trusted).

**The install is complete when steps 1-9 and 11-13a printed exactly the expected output and `kaarne doctor` printed
`all checks passed` with exit 0 (route 7a), or failed only on `daemon_witness` (route 7b).**

## 7. The other roles

- **client** (this machine runs no daemon): run step 1, then step 2-3 (install), then step 9a with `--url
  http://<SERVER-HOST>:<PORT>`. Set `KAARNE_TOKEN` (a token minted on the server with `kaarne --add-principal <slug>
  --admin`) in the shell first. Ask the owner for the URL and the token; do not guess them. The server binds
  `127.0.0.1` unless its owner set `KAARNE_HTTP_BIND`; reaching it from another machine is the owner's networking
  decision.
- **local**: see the note under step 9a. No daemon, no token.
- **dashboard**: open `http://127.0.0.1:<PORT>/` (or the server URL) in a browser and sign in with a principal token. The
  Linux package has no desktop shell.
- **model-host**: not covered here. The package ships `service/systemd/kaarne-model-host.service`, a user unit that
  needs no placeholder (it uses systemd's `%h`); see `docs/model-host.md` in the source repository.

## 8. Troubleshooting, upgrade and removal

### Port busy (the daemon will not start)

`ss -ltn | grep ":<PORT> "` shows what listens. Do not stop a process you did not start. Re-run step 1 with `PORT=<a free
port>` set on a line before the block (it rewrites the variables file), then redo step 6 (the unit carries the port)
and step 7.

### Lost or leaked token

Tokens are shown once and stored only as a hash. If a token was printed in plain text anywhere, or lost: tell the owner.
A new administrator is minted with `kaarne --add-principal <new-slug> --admin` and the old one deactivated by the owner
from the dashboard or with `kaarne --list-principals` / the principal commands; do not mint further principals to
"retry" step 4.

### The service opens a different database than the shell (HTTP 401 with a fresh token)

Check the unit: `grep KAARNE_REPO_ROOT "$UNIT"` must print one `Environment="KAARNE_REPO_ROOT=<HOME>"` line, and
`<HOME>` must be the directory that holds the `.kaarne` folder your shell's `kaarne` uses. A unit written by an older
`kaarne setup` lacks the line: re-run step 6 with this package (it rewrites the unit), then `systemctl --user
daemon-reload && systemctl --user restart kaarned`. `kaarne --version` of the binary that wrote the unit decides; the
fix is in this package.

### Web root not found (the dashboard is not served)

`kaarne doctor` `web_root` FAIL: the daemon looks for `web/` beside the binary (the unit's `WorkingDirectory` is the
version directory, which holds `web/`). If the unit was edited, restore `WorkingDirectory=<HOME>/.kaarne/versions/1.4.0-beta`.

### Other doctor lines you may meet

- `daemon_witness` FAIL after `--detach`: see step 12 (known, route 7b only).

### Upgrade

1. `systemctl --user stop kaarned` (or `kaarne --stop --port "$PORT"` for 7b). Wait until the port is closed.
2. Run step 2 again with the new tarball (`install.sh` unpacks to a new `versions/<version>` directory and moves the
   `current` link; your database and `~/.kaarne` data are untouched).
3. Re-run step 6 (the unit pins the version directory), then `systemctl --user daemon-reload && systemctl --user start
   kaarned` (or step 7b).
4. Step 8 (`version` now reads the new version; `schemaVersion` may be higher; `migrationsPending` false) and step 12.

Nothing in steps 4, 5, 9-11 is repeated: they are already in the database and the project.

### Remove everything

```bash
. "$HOME/.kaarne/install-vars.sh"
systemctl --user disable --now kaarned 2>/dev/null     # only if you used 7a
kaarne --stop --port "$PORT" 2>/dev/null               # only if you used 7b
rm -f "$UNIT"
rm -rf "$HOME/.kaarne"
```

Then delete the `PATH` line `install.sh` added to your rc file (the one naming `<HOME>/.kaarne/current`) and the
project files step 9 wrote (`.mcp.json`, `.claude/settings.json`, the `<kaarne>` block in `CLAUDE.md`, `.kaarne/briefs`,
`.codex/config.toml`). `rm -rf ~/.kaarne` deletes the database too: do it only when the owner asked for removal.

## 9. Not covered or not supported in 1.4.0-beta

- Distributions with glibc older than 2.38 (the binary does not start). Only x86_64; no ARM64 Linux package.
- macOS: not supported.
- A desktop shell: the Linux package has none.
- Signatures: the package carries a SHA-256 for integrity only, no code signature.
- Anonymous or token-based download: the owner hands the files over.
- A second daemon on the same project database.
- Any storage backend other than SQLite (`postgres` is recognised and refused as "not available in this build"; see
  `docs/install.md` section 11 in the source repository, which applies to Linux too).
- What this guide has **not** verified end to end: `systemctl --user enable --now` on a machine with a real user
  session, `loginctl enable-linger` behaviour, a browser against the dashboard, agent sessions (Claude Code / Codex)
  driven by the daemon, the model host, and distributions other than Ubuntu 24.04.
