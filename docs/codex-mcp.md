# Use kaarne's MCP tools from Codex

This connects a normal Codex session to kaarne for search, work tracking, and
memory. Kaarne's orchestrator can also launch Codex sessions itself, via the
`harness` argument of `orchestrator(action="launch")` and the dashboard; see
[Kaarne-launched Codex sessions](#kaarne-launched-codex-sessions) below.

## Instructions and connection are separate

Codex reads the project's `AGENTS.md` for the shared agent workflow.
MCP configuration makes the tools available; an instruction file alone does not.

## Local stdio connection

Use the same kaarne executable and project root as your working Claude
`.mcp.json` configuration. Merge the following into `.codex/config.toml` in
this checkout, replacing paths for your machine. Preserve other settings.

```toml
[mcp_servers.kaarne]
command = '<repository>/build/kaarne.exe'
cwd = '<repository>'
startup_timeout_sec = 60
tool_timeout_sec = 1800

[mcp_servers.kaarne.env]
KAARNE_PROJECT_ROOT = '<repository>'
KAARNE_REPO_ROOT = '<repository>'
```

A portable template is in
[packaging/codex/config.toml.example](../packaging/codex/config.toml.example).
The real `.codex/config.toml` is machine-local and ignored by git.

Codex starts the stdio MCP process itself. Stdio requires no HTTP bearer token.
For a linked worktree, `cwd` and `KAARNE_PROJECT_ROOT` are the worktree path;
`KAARNE_REPO_ROOT` remains the primary repository path. Do not point a worktree's
project root at the primary checkout or replace an existing kaarne home/database
configuration with a different one. Keep the HTTP daemon's `KAARNE_HTTP_PORT`
out of the client environment so the child starts in stdio mode.

Kaarne tools that need the primary checkout do not take it from
`KAARNE_PROJECT_ROOT` verbatim in that case. The `git` tool (like the `build`
tool's primary guard) maps a `KAARNE_PROJECT_ROOT` that names a linked worktree
to that worktree's main checkout. So from a Codex worktree session,
`git action=log path=<primary>` reads the primary, and the session's own
worktree is its own worktree, not "the primary". Writes to the primary stay
refused for every role without primary write authority. A git-tool refusal
prints the primary it resolved and the caller's `working_dir`.

Project configuration is loaded only for trusted projects. Confirm this
checkout is trusted through Codex's normal trust flow; do not disable sandbox
or approval protections to enable MCP. The extended tool timeout accommodates
Kaarne's bounded build/orchestrator waits.

## Git guard rules (`.codex/rules/kaarne-guard.rules`, installed from the package)

The file `kaarne-guard.rules` forbids the twelve verbs the Claude
git guard refuses (`merge`, `checkout`, `reset`, `rebase`, `worktree`, `config`, `stash`,
`commit`, `push`, `update-ref`, `branch`, `symbolic-ref`) in Codex's exec policy. It applies only to
a project Codex trusts. A Codex worker uses the
kaarne `git` tool for these verbs; read-only `git status`/`log`/`diff` stay allowed.

**How it gets there.** Nothing under `.codex` is tracked in the repository (`/.codex/` is
git-ignored, and no `.codex` path is in the public export). The rules file ships in the release
package as `codex/rules/kaarne-guard.rules`, beside `codex/config.toml.example`; in a source
checkout it is `packaging/codex/rules/kaarne-guard.rules`. kaarne installs it **on need**, in the
places where it writes the Codex project config: a freshly provisioned worktree, a quick-chat
scratch directory, and (for a Codex launch) an already provisioned worktree that is reused or
resumed. The source is the installed package (`codex/rules` next to the kaarne executable, found the same
way as the guard hooks), else the source tree's `packaging/codex/rules`. A missing or differing target
is written; an identical one is left untouched.

**Never silent.** A Codex launch carries one line in its launch warnings:
`Codex guard rules: <path> written` / `unchanged` / `source missing (...)` / `not written (...)`.
A missing source or an unwritable target does not stop the launch; the line says the session runs
without the rules. A project folder kaarne did not provision (a `workingDir` of your own, no
worktree) is not touched: copy `codex/rules/kaarne-guard.rules` from the package into
`<project>/.codex/rules/` yourself if you want the rules there. Check a copy with
`codex execpolicy check --rules <file> git commit -m x` (it must report `forbidden`).
**Known gap ("plain verbs only"):** only the plain spelling
`git <verb>` is covered. `git.exe`, `git -C <path>`, `-c`, `--git-dir`, `--work-tree` and a nested
powershell wrapper are not; the real cover for both harnesses is T4-REF, after 1.4.0-beta.

## What kaarne provisions into `.codex/config.toml`

For every worktree kaarne provisions (and every quick-chat scratch dir),
`write_codex_config_stdio` regenerates the kaarne-owned part of the file:

- `[mcp_servers.kaarne]`: `command`, `cwd`, the two timeouts, and
  `env_vars = ["KAARNE_AGENT_SESSION_ID", "KAARNE_AGENT_ROLE", "KAARNE_DAEMON_URL", "KAARNE_DAEMON_TOKEN"]`.
  These are **names only**: Codex forwards the values from its own process
  environment to the nested kaarne, so a launched Codex session keeps its
  identity, role and daemon coordinates (Claude gets the same by plain env
  inheritance); no value is ever written to the file. The key name and shape
  (a string array under the stdio transport) were checked against the
  installed codex CLI with `codex mcp get kaarne --json`.
- `[mcp_servers.kaarne.env]`: `KAARNE_PROJECT_ROOT`, and `KAARNE_REPO_ROOT` when known.
- One `[mcp_servers.kaarne.tools.<tool>]` table with `approval_mode = "approve"`
  for **every registered kaarne tool** (a kaarne-launched
  Codex child gets the same tool access as a Claude worker). Under
  `approval_policy = "on-request"` Codex otherwise asks for each MCP call and
  kaarne's fail-closed decline path answers "user rejected MCP tool call". The
  list is generated from the tool registry (`Server::tool_registry()`, published
  to the writer by `Server::Server`), never hand-kept, so a new tool is
  approved automatically. The per-tool form is the one proven in a live turn;
  the server-level `default_tools_approval_mode` is not relied on.

Any other key or table under `mcp_servers.kaarne.*` that you add (for example
`enabled_tools`, extra `env` entries, or extra keys in a tool table) survives a
re-provision; only the keys listed above are regenerated. A tool table for a
tool kaarne does not register keeps its own `approval_mode`.

Limits: the names come from the running Server, so provisioning from a process
that has never constructed one (none exists today: both callers run inside the
daemon or a Server-backed stdio process) would emit no approval tables, which
fails closed. A hand-kept file in a primary checkout is not rewritten: add the
`[mcp_servers.kaarne.tools.<tool>]` approval tables there yourself, and add the
same `env_vars = [...]` line shown above under `[mcp_servers.kaarne]`, or a Codex
session started from that checkout will not pass its identity to kaarne.

## Kaarne-launched Codex sessions

When kaarne launches, resumes or respawns a Codex session (dashboard launch,
`orchestrator(action="launch")`, resume, post-interrupt respawn) it looks for a
`.codex/config.toml` declaring `[mcp_servers.kaarne]` in the launch directory or
above it. Kaarne always overlays the session's MCP identity and registered-tool
approvals on the app-server command line, whether or not that file exists.
With no kaarne table, the overlay supplies the full stdio entry. With an existing
table, it preserves command, args, cwd, timeouts, custom environment and other
transport settings; it fills only missing stdio defaults, merges the four
required kaarne environment-variable names with existing `env_vars`, and
intentionally sets `approval_mode = 'approve'` for every registered kaarne tool.
No owner TOML is rewritten. URL-only kaarne MCP configs are refused because they
cannot inherit the session process identity through stdio environment
forwarding.

```text
codex app-server --listen stdio://
  -c "mcp_servers.kaarne.command='<kaarne.exe>'"       (only if command is absent)
  -c "mcp_servers.kaarne.cwd='<dir>'"                 (only if cwd is absent)
  -c "mcp_servers.kaarne.startup_timeout_sec=60"      (only if absent)
  -c "mcp_servers.kaarne.tool_timeout_sec=1800"       (only if absent)
  -c "mcp_servers.kaarne.env.KAARNE_PROJECT_ROOT='<dir>'" (only if absent)
  -c "mcp_servers.kaarne.env.KAARNE_REPO_ROOT='<the daemon's repo>'" (only if absent)
  -c "mcp_servers.kaarne.env_vars=['KAARNE_AGENT_SESSION_ID','KAARNE_AGENT_ROLE','KAARNE_DAEMON_URL','KAARNE_DAEMON_TOKEN']"
  -c "mcp_servers.kaarne.tools.<tool>.approval_mode='approve'"   (one per registered tool)
```

The four required names merge with any custom `env_vars` in the owner file.
Existing env-table entries, args and transport settings remain untouched.
The per-tool approvals intentionally override owner values for registered
Kaarne tools. The managed AGENTS.md section rides in
`thread/start.developerInstructions` only when no ancestor AGENTS.md already
contains the kaarne section, preventing duplicates.

The command line carries **no secret**: the daemon token and the session
identity reach the nested kaarne only through `env_vars`, by name. The daemon
must first provide the Codex app-server with `KAARNE_DAEMON_URL` and
`KAARNE_DAEMON_TOKEN`; an MCP overlay cannot recover coordinates absent from
that parent process. The launch path adds the daemon's coordinates to the
app-server child environment when the daemon has them. Each value is
a TOML literal string inside a double-quoted argument. A value containing
`' " % ! ^ < > |`, a control character or a non-ASCII character cannot pass
through `cmd.exe /d /s /c` and the npm `codex.cmd` shim safely, so the
launch is refused with the reason. The session is never started without its
Kaarne tools. A line over cmd.exe's 8191-character limit is refused the same way.

The per-session overlay is reported in four places: the launch response's `warnings`
(and the MCP launch result text), one transcript note at session start, one
`server.log` line (`codex-launch-overrides ...`, also on resume and respawn),
and the session JSON's computed `codexLaunchOverrides: {injected, configPath}`.
The note distinguishes whether a kaarne config was found, explains the
session-only overlay and preservation behavior, and says kaarne did not write
Codex configuration files. The daemon sidecar `.kaarne/daemon.json` is still written
there, as for every launch. `codexLaunchOverrides` is computed when the session
JSON is read, not stored, so it shows what a spawn into that directory would do
at that moment.

The hermetic tests cover quoting and assignment construction, not every Codex
CLI version's runtime merge semantics. A live acceptance should launch and
resume from an incomplete existing TOML, confirm nested MCP identity with
`under="self"`, verify a child links to its Overseer, and check daemon-variable
presence at app-server and nested-MCP boundaries without logging the token.

### Resume and unresolved delivery recovery

On resume kaarne requests metadata-only app-server history (`excludeTurns: true`)
and retains the saved external thread id and kaarne transcript; it does not replay
the old provider turn. This bounds the resume handshake without discarding the
transcript kaarne already owns. Resume discards the session's unconfirmed wait
results itself, with a log line and a transcript marker for each, and puts a
message from a known sender back on the session's queue (see
`docs/codex-harness-core.md`). A resume refused with HTTP 409 means delivery
attempts for that Codex session remain unresolved, normally a user turn; it is
intentionally not safe to respawn until the operator reconciles them. Inspect the session's delivery
attempts using the existing `orchestrator(action="delivery_attempts",
sessionId=...)` surface. Resolve each applicable attempt with `resolution="retry"`
to queue it for the next delivery worker, or `resolution="discard"` to abandon
it; then retry resume. A stale/non-resolvable attempt is refused and does not
change state. Do not infer that a retry was delivered merely because it was
queued. This recovery path does not rewrite config or alter the saved thread.

These behaviors are covered hermetically through the registry and shared
delivery paths; they are not evidence that an owner-controlled live session
has resumed. Obtain owner approval before any live app-server/model call or
resume of an existing owner session. The per-observable evidence, the simulated-versus-live
labels, the exclusions (compaction, protection/POSIX, local endpoints, memory, wait-images,
fixture audit, attachments) and the owner-gated live-proof prerequisites are kept with the
test evidence; none of this claims unrestricted or full parity.

### The Claude twin: the instruction section on `--append-system-prompt`

A Claude session launched, resumed or respawned in a directory with no `.mcp.json`
declaring `mcpServers.kaarne` there or above (walking to the filesystem root; Claude
does not stop at `.git`) gets the kaarne entry as `--mcp-config <json>`
and, since it reads no kaarne CLAUDE.md and no hooks run there, also kaarne's instruction
section as its system-prompt addition: a three-line Claude preface
(the tools are named `mcp__kaarne__<tool>`; load deferred ones with
`ToolSearch(query="select:mcp__kaarne__search,mcp__kaarne__session,mcp__kaarne__work")`;
no hooks are installed, so call `session(action="digest")` yourself) followed by the
same AGENTS.md section Codex receives, byte for byte (at most 4000 bytes). It rides the
one `--append-system-prompt` value, for that session only and never stored: in
`append` instruction mode after the launch context and role (`"\n\n"`-joined), in
`replace` mode as its own `--append-system-prompt` while the role stays on
`--system-prompt` (live-checked: the CLI honours both flags at once). A session whose
endpoint sets its own base system prompt does not get the section, and a launch line
that would pass 30000 characters with it loses only the section (never cut text, the
MCP entry and role stay, the launch is not refused); both say so in a distinct launch
warning, in the notice (transcript note, `warnings`, `server.log` `claude-launch-overrides`)
and in a `claude-foreign-section` `server.log` line. A directory that already carries
the `.mcp.json` keeps exactly the launch line it had. There is no session JSON key for
this; the notice is the record.

### The Claude command-line guard

A Claude session is one direct `CreateProcessW` line (hard limit 32767 characters), and
the role text, the launch context, the `--mcp-config` JSON and the instruction section
above all ride on it. Every Claude launch, manual resume and interrupt-respawn (the
dashboard route, the `orchestrator(action="launch")` tool, `POST .../resume`, and the
respawn after `interrupt`) measures the rendered line as `CreateProcessW` sees it
(UTF-16 characters of the argv-quoted line) before spawning. Above 32000 characters
(`kClaudeCommandLineMax`; the 30000 section drop above runs first) the spawn is
refused, never truncated, with one message: the total, the limit, the largest
contributor by name (role text, launch context, endpoint system prompt, kaarne
instruction section, kaarne MCP configuration) with its size, the other contributors,
and, when the section drop had already fired, that it did and the line is still too
long. A launch or resume is answered `400` (launch: no session is created and a fresh
worktree is removed; resume: the row stays exited and the refusal is a transcript note);
the launch tool returns the same text as an invalid-params error; a respawn does not
come back (`respawned:false`) and says why in the session's transcript. All four write a
`claude-launch-refused` `server.log` line. Shorten the named part and try again; the
text is never cut for you.

## Check the connection

There are two different approval paths. The generated
`[mcp_servers.kaarne.tools.<tool>] approval_mode = "approve"` entries let a
Codex child call kaarne's MCP tools without an extra Codex prompt. Kaarne still
checks the caller's role, session ownership, worktree, and build gate on each
call. Those entries do not approve Codex shell commands, file changes, broader
filesystem or network access. When a kaarne-launched Codex child requests one
of those permissions, the app-server sends a server-to-client request. Kaarne's
Codex adapter holds these requests of the open turn for a human decision:
command (`item/commandExecution/requestApproval`) and file change
(`item/fileChange/requestApproval`) approvals, scoped permissions
(`item/permissions/requestApproval`), and MCP elicitation
(`mcpServer/elicitation/request`). `GET /api/agent-sessions/:id/codex-requests`
lists them, each with the `decisions` it takes. `POST
.../codex-requests/:requestId/decide` with `{"decision": ..., "generation":"<token
from the GET>"}` answers one (admin only):

- command / file change: `accept`, `acceptForSession`, `decline` or `cancel`;
- permissions: `accept` with `grant` (keys from the request's `grants`) and
  optional `scope` (`turn`, the default, or `session`), or `decline`. Only what
  was requested and selected is granted;
- MCP elicitation: `accept` with `content` (form field values; none for a url
  elicitation), `decline` or `cancel`.

A request is declined automatically if the turn ends or is interrupted, and
dropped if the process goes away. A dashboard UI for these routes is not built
yet. Tool user input (`item/tool/requestUserInput`) still gets the visible
`-32601` refusal plus a `request_declined` transcript line. The core flag
`capture_user_input_requests` that would hold it is inert: off by default and
off in production, with no route or UI that turns it on. Which human surface
answers it is a separate, undecided question.
Every other server request, and a request of one of the families above that
belongs to another thread or has a shape kaarne cannot read, is declined, and
the decline is reported in the transcript. A `ping` response proves the MCP path, not
that the approval bridge works.

A pending request is a pending question for the session's lead too. While a running Codex session's turn waits on one, its board row
(`GET /api/agent-sessions[/:id]`) and `orchestrator(action="get")` show
`needsInput: true`, `state: "needs_input"` and `pendingApproval`:
`{count, requests: [{requestId, kind, method, text, decisions}]}`. `text` is
one redacted line saying what Codex asks for, for example `Run command: git
status (in <work-dir>) -- <reason>`. The field is `null` on a Codex row with
nothing pending and absent on a Claude row. `orchestrator(action="wait")` with
`until="needs_input"` or `until="any"` returns for it, and its session row
carries the same `pendingApproval`. A nested lead reads all of this through the
daemon (`GET /internal/agent-processes/:id/codex-requests`), which owns the
live adapter. The lead answers with
`orchestrator(action="decide", sessionId, decision, requestId?)`. `decision`
is `allow_once` (accept this request only; a permissions request gets every
permission it asked for, for the turn) or `deny` (decline). `requestId` is
needed only while more than one request is pending. Who may decide is the same
rule as `send` with `interrupt=true`: the interrupt-children capability
(Chief/Overseer), a direct `spawned_by` child or, for the Chief, any session
under its lineage, and never itself. A worker role, any other session and a
Claude target are refused, and nothing is written. The decision goes through
the same `decide_request` as the dashboard's decide route (nested: `POST
/internal/agent-processes/:id/codex-requests/decide`). A user-input request
or an MCP form elicitation can only be denied this way; answering one needs the
dashboard. The approval policy itself (`approvalPolicy`, default
`on-request`) is unchanged.

The bridge should route app-server requests through the existing session
permission UI and answer the same request ID with the result shape for that
request method. In the installed 0.160.0 schema and the
[official app-server approval protocol](https://learn.chatgpt.com/docs/app-server#approvals),
command and file approvals
return `{"decision":"accept"|"acceptForSession"|"decline"|"cancel"}`; MCP
elicitation returns `{"action":"accept"|"decline"|"cancel","content":{...}|null,"_meta":null}`.
`item/permissions/requestApproval` returns a scoped
permission profile (`{"permissions":{...},"scope":"turn"|"session"}`) rather
than a blanket yes/no, and
`item/tool/requestUserInput` returns answers keyed by question ID. These
methods need separate handling; a generic allow response would be invalid.
Pending requests must be tied to the live process, thread and turn, and cleared
on completion, interruption or disconnect so a late UI click cannot approve a
new turn. Unsupported methods must still receive a visible refusal.

1. Run `codex mcp get kaarne` from this checkout to check that Codex recognizes
   the configuration. This parses configuration; it is not a connectivity test.
2. Restart/reload the Codex client and start a fresh session in this checkout.
   The CLI's `/mcp` view should show kaarne connected.
3. Ask the agent to perform these read checks through the actual MCP tools:
   - `session(action="digest", cwd=<checkout>)`
   - Search for a known indexed symbol using a repo key returned by kaarne.
     This checkout passed with `search(query="write_registry_log",
     scope="symbols", repo="kaarne/orchestrator")`. Check the returned symbol
     and `relaxed` flag; documentation hits or loose matches do not prove the
     intended code symbol is indexed.
   - `work(action="list", workspace="kaarne", limit=5)`
4. Have the agent create or update a real work item for the integration and
   read it back. Use the advertised `work` schema; do not leave test tasks in
   the live work board.

Successful checks mean the new session can use kaarne directly. Existing
conversations may retain their previous tool inventory until restarted.

## What a Codex session's transcript shows

Kaarne keeps the app-server's raw JSON-RPC frames in the transcript unchanged.
It also writes its own lines next to them, in the shapes the transcript, board
and usage readers already parse. `CodexSessionHarness` writes these lines. The
shapes below are from codex-cli 0.160.0 (`codex app-server generate-ts`).

### Turn outcomes

Each turn ends with exactly one outcome line. The line carries the turn id
(`turnId`).

| `turn/completed` status | Line | `turnCount` | Session JSON `lastTurnOutcome.outcome` |
|---|---|---|---|
| `completed` | `result`, `subtype:"success"`, `is_error:false`, `result`: the turn's answer | +1 | `success` |
| `interrupted` | `result`, `subtype:"interrupted"`, `is_error:false`, `result`: the answer so far, `interruptRequested`: whether kaarne sent `turn/interrupt` | +1 | `interrupted` |
| `failed` | a harness-error line, `subtype:"turn_failed"`, with the provider's redacted message. There is no `result` line. | unchanged | `error` |

- **Kaarne-requested interrupts.** If kaarne interrupts a turn, the turn is
  recorded as interrupted, never as an error. This also holds when the
  app-server then sends an `error` notification or ends the turn `failed`. The
  provider's text goes to server.log only (`codex-turn-error-after-interrupt`,
  `codex-turn-failed-after-interrupt`). If the app-server refuses the
  interrupt, the turn keeps running, and a later failure is a real error.
- **Process loss.** A turn ended by a lost process is also an `error` outcome.
  This is a harness-error line with `process_exited` or `transport_failed`
  that carries a `turnId`.
- **`lastTurnOutcome`.** The field is `{outcome, subtype, turnId, timestamp}`,
  or null before any turn has ended. Codex rows always have it. A live or
  recently active Claude row has it too (same shape, same decoder; plan
  AUTO-RESUME-AFTER-API-ERROR T2), and an old exited Claude row has no key.
- **`lastHarnessError`.** Any later `result` line clears it, whether success
  or interrupted.

### Streaming text

The app-server streams `item/agentMessage/delta` notifications
(`{threadId, turnId, itemId, delta}`). Kaarne does not turn them into
transcript lines. The completed `item/completed` `agentMessage` is the only
source of assistant text, with one line per item id. A repeated completion, or
a delta that arrives after it, adds nothing.

Limitation: if a message never completes (for example, its turn is
interrupted mid-message), its partial text is only in the raw delta frames.

### Token usage

The request calls this `token_count`. The actual notification is
`thread/tokenUsage/updated`
(`ThreadTokenUsageUpdatedNotification {threadId, turnId, tokenUsage}`), where
`tokenUsage` is `ThreadTokenUsage {total, last, modelContextWindow}`.

- `total` is the thread's cumulative `TokenUsageBreakdown`.
- `last` is the breakdown of the latest model call.

Kaarne writes `last` as one usage line for each distinct
`total.totalTokens`. A notification that repeats the same cumulative total is
a duplicate of the same model call and is dropped. As a result, the board's
totals are the sum of the `last` values, which equals the final cumulative
total. Kaarne never adds up the cumulative totals.

Codex's `inputTokens` includes cached tokens, so the fields are mapped as
follows:

| Usage field | Codex value |
|---|---|
| `input_tokens` | `inputTokens - cachedInputTokens - cacheWriteInputTokens` |
| `cache_read_input_tokens` | `cachedInputTokens` |
| `cache_creation_input_tokens` | `cacheWriteInputTokens` |
| `output_tokens` | `outputTokens` |

These usage lines feed the session's recorded context
(`usage_context_tokens`), which the context-rotation driver reads. So the
registry's `codex` capability list is `delivery_outcomes`,
`tool_result_receipts`, `protocol_interrupt`, `usage_events`, `resume`: with
`usage_events` a Codex variant with `context_mode=rotate` launches. It still
lacks `slash_compact`, so `context_mode=compact` is refused at launch with
`harness codex lacks required capability slash_compact`.

### Codex item kinds

The `mcpToolCall`, `commandExecution`, `fileChange` and `dynamicToolCall`
items become `tool_use`/`tool_result` lines, and `agentMessage` becomes
assistant text. This table covers the other kinds kaarne handles:

| Item `type` | What kaarne writes |
|---|---|
| `userMessage` | Dropped, because it is kaarne's own prompt echoed back (the prompt is already in the transcript as a user-message line). Writes one server.log line per item id: `codex-item-dropped type=userMessage`. |
| `reasoning` | Nothing, by design: no transcript line and no server.log line. |
| `plan` | One `item_note` line: `Codex plan: <text>`. |
| `contextCompaction` | One `item_note` line: `Codex compacted the conversation context.` |
| `webSearch` | One `item_note` line: `Codex web search: <query>`, or the action and URL when there is no query. |
| `collabAgentToolCall` | One `item_note` line: `Codex collaborator-agent call <tool> (<status>, <n> receiver threads): <prompt>`. |
| `subAgentActivity` | One `item_note` line: `Codex sub-agent <kind>: <agentPath>`. |

An `item_note` line has this shape:
`{"type":"<harness-note type>","harness":"codex","subtype":"item_note","itemType","itemId","message","threadId","turnId"}`.
Kaarne writes it on `item/completed`, once per item id. The `message` is
redacted with the provider-error redactor, folded to one line and capped at
500 bytes. The dashboard does not show harness-note lines yet; they
are visible in the raw transcript and through the API.

Every other item type (`hookPrompt`, `imageView`, `sleep`, `imageGeneration`,
review-mode items and so on) is still ignored.

## HTTP alternative

Codex also supports a Streamable HTTP MCP server. Use a principal token
authorized for the workspace, supplied to the Codex process through an
environment variable:

```toml
[mcp_servers.kaarne]
url = 'http://127.0.0.1:8779/mcp'
bearer_token_env_var = 'KAARNE_MCP_TOKEN'
tool_timeout_sec = 1800
```

Choose either stdio or HTTP for this entry. Do not put tokens into committed
files or paste them into chat. `.kaarne/daemon.json` holds an internal daemon
proxy token; it is not the principal bearer credential expected by `/mcp`.
HTTP calls must use existing workspace/repository identities and their granted
roles. Filesystem indexing differs between transports; consult README.md.

## Validation record (2026-09-27)

- Installed CLI identified as `codex-cli 0.157.1`.
- Existing Claude configuration points to the server executable in `build/` and
  this checkout, which the Codex stdio entry mirrors.
- The local `.codex/config.toml` is installed and git-ignored.
  `codex mcp get` for kaarne's entry confirms the enabled stdio entry, executable, working
  directory, environment keys, and timeouts.
- After the user started kaarne, the HTTP endpoint responded. A check using
  the internal daemon sidecar token returned HTTP 401, as expected for the
  wrong credential type. This is not proof of a working MCP connection.
- A fresh Codex session now discovers and calls kaarne directly. `ping`,
  `session(digest)`, `session(recall)`, `work(list)`, `git(status)`, and
  `index(stale)` all responded successfully through the connected MCP tools.
- Exact symbol search for `write_registry_log` in the orchestrator repo key
  returned the `Orchestrator` namespace's `write_registry_log` in
  `AgentSessionRegistry.cpp:71`, with `relaxed=false`.
  The earlier `HarnessRegistry` probe returned vault documentation unscoped
  and an unrelated relaxed match when scoped. Its local header exists;
  search success alone does not establish complete code-index coverage.
- Created a real validation task,
  updated its outcome note, and read it back with `work(get)`. This passes
  the live work write/read check without a disposable test task.
- The digest returned `repo=global` and no current session identity.
  Existing repo keys came from `index(stale)` on this project's workspace; no identity
  was invented. The digest also reported an automatic one-file desktop
  index repair, so this read check can trigger server-side maintenance.
- The same `codex mcp get` check passed again outside the command sandbox after the
  sandboxed invocation failed to resolve the home directory. This shell
  limitation did not prevent the connected MCP tools from working.
- These checks validate the configured stdio connection. Authenticated
  HTTP MCP, build execution, and orchestrated Codex lifecycle remain untested
  by this validation. No application/database code or services were changed.

See [official Codex MCP documentation](https://learn.chatgpt.com/docs/extend/mcp?surface=cli)
for configuration scope, project trust, and transport options.
