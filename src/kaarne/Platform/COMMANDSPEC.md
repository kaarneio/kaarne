# CommandSpec -- where child command lines come from

`Platform::CommandSpec` (Process.hpp) is the one OS-agnostic description of a child process: program + args
(an argv), host, cwd, env overrides/removals, stdio mode. Windows gets one CreateProcessW command line from
`render_windows_command_line` (CommandLine.cpp, the ONLY place Windows quoting lives); POSIX gets
`posix_argv`. `AgentProcess::spawn(const CommandSpec&, ...)` renders once with `native_command_line` and
calls the existing string spawn, so a test spawn hook sees the same `SpawnRequest::command_line`.

Line numbers below are at the W1-C1 commit (base 2a4d1c16 + W1-A 9f836821).

## 1. The five hand-written quoting helpers (base) -- four conventions

| # | Helper (base file:line) | Convention | Now |
|---|---|---|---|
| 1 | `ClaudeHarness.cpp:14 quote_if_needed` | bare wrap when holding space/tab/quote; nothing escaped; empty stays empty | `WindowsQuoting::wrap_if_needed`; helper removed (builder migrated) |
| 2 | `ClaudeHarness.cpp:39 quote_arg_fully` | CommandLineToArgvW-exact (MS algorithm; quotes on empty or space/\t/\n/\v/quote) | `WindowsQuoting::argv`; helper removed |
| 3 | `Worktree.cpp:97 quote_arg` | wrap when empty or space/tab/quote; `"` -> `\"`; backslashes never doubled | `WindowsQuoting::escape_quotes`; helper removed (all 5 sites migrated) |
| 4 | `ToolsBuild.cpp:176 quote_arg` | identical to #3 | `WindowsQuoting::escape_quotes`; helper removed in W1-C2 (all build-tool sites migrated, §2b) |
| 5 | `DaemonControl.cpp:383 quote_windows_arg` (wide) | identical to #2 | still there (public, used by the golden test as the oracle); the --detach site no longer calls it |

Related, not a helper of its own: `ToolsGit.cpp:368 prepare_for_run_git_quoting` pre-doubles the backslashes
convention #3 forgets, so `run_git` round-trips; an always-bare-wrap form (`WindowsQuoting::always_wrap`) is
hand-written in Codex `-c "k=v"` (CodexLaunchOverrides.cpp:153), Terminal `wt -d "<dir>"` (Terminal.cpp:77) and
the interrupt helper (ProcessSupervisor.cpp:1156 at this commit).

Only `argv` is correct for an arbitrary argument. The legacy styles exist so that a migration is a pure,
byte-identical refactor; each should be retired call site by call site with its own behaviour test.

## 2. Migrated in W1-C1

| Site | Spec |
|---|---|
| `Worktree.cpp:142` run_git (all MCP git / worktree git) | `git` + args, escape_quotes, cwd |
| `Worktree.cpp:3089` cache_stats `--show-stats --stats-format=json` | exe + args, escape_quotes, cwd, env |
| `Worktree.cpp:3287` ensure_kaarne_sccache_server check | same |
| `Worktree.cpp:3343` `--stop-server` | same |
| `Worktree.cpp:3372` `--start-server` | same |
| `DaemonControl.cpp:987` `--detach` child (raw CreateProcessW stays; W4) | self exe + detached_child_args, argv |
| `DaemonControl.cpp` POSIX `launch_detached_child` (`--detach`, `model-host run --detach`) | self exe + child args as a CommandSpec -> `Platform::spawn_daemon` (`posix_argv`, execve, no shell) |
| `HarnessProbe.cpp:77` `<command> --version` (raw CreateProcessW stays; W6) | `CommandSpec::from_command_line(command)` + `--version` |
| `ClaudeHarness.cpp` `build_claude_command_line` (string API kept) | `build_claude_command_spec`: wrap_if_needed tokens, argv prompts |

## 2b. Migrated in W1-C2 (line numbers at the W1-C2 commit)

| Site | Spec |
|---|---|
| `ToolsBuild.cpp` run_job_to_completion spawn (every build job, gate phase and rerun) | the caller's spec + cwd + ENV RULE env_overrides/env_removals |
| `ToolsBuild.cpp` launcher lines (single action, `all` chain) and the gate test phase | `build_job_launcher_command` (ToolsBuild.hpp): `CommandHost::script`, escape_quotes, `and_then` for `all` |
| `ToolsBuild.cpp` gate reruns (one case, full) and `direct_command` | `build_job_rerun_command` / `from_command_line`: the configured line verbatim + always_wrap `-tc=<pattern>` |
| `CodexLaunchInstructions.hpp` constant app-server line | `codex_app_server_command_spec()`: `CommandHost::windows_cmd_shim`, argv (the `_WIN32` switch is gone) |
| `CodexLaunchOverrides.cpp` override line | `codex_app_server_command_spec(config)`: + `-c` and always_wrap values; the 8191 check measures the line the OS spawn gets. POSIX string kept byte-for-byte (registry still takes a string) |
| `CodexModels.cpp` model/list probe | `from_command_line(line)` + cwd + separate_stderr |

Still strings: the agent session registry (start/restart) and its callers, which hand the Codex/Claude lines over as text. (W3-B added `start(CommandSpec)`, used only by the /internal route; restart and the local callers keep strings.)

## 2c. POSIX spawn

`AgentProcess::spawn(CommandSpec)` on POSIX hands `posix_argv(spec)` to execve unrendered (the hook still sees
`native_command_line(spec)`, as on Windows). The legacy string entry splits a plain word list (blanks, `'...'`,
`"..."`, backslash escapes -- the shape `native_command_line` produces) into an argv and runs anything
shell-shaped (any of `| & ; < > ( ) $ * ? [ ~ #` or a backquote, a leading `NAME=value`, a newline) through `/bin/sh -c`.

## 2d. run_git and the build launcher

| Site | Spec |
|---|---|
| `Worktree.cpp` run_git (all MCP git / worktree git) | `git` + args, **argv** (was escape_quotes), cwd. The sccache spawns (cache_stats, ensure/stop/start server) keep escape_quotes |
| `ToolsGit.cpp` prepare_for_run_git_quoting | deleted together with the run_git change; `add` paths and the `commit -m` message go to run_git raw |
| `ToolsBuild.cpp` launcher file choice (`kaarne-build.bat` / `.sh`) | `Platform::build_launcher_file_name()` (Shell.hpp); the `_WIN32` switches are gone |

Windows bytes of a run_git line change only for an argument holding a backslash run before a quote or at the end of a
quoted argument, or a `\n`/`\v` -- exactly the arguments escape_quotes used to mangle.

## 2e. `/internal/agent-processes` takes an argv

The daemon's proxied-launch route no longer accepts a command-line string. The contract (both halves in
`RegistryProxyClient.hpp`: `proxy_command_json` / `command_spec_from_proxy_json`):

| Field | Meaning |
|---|---|
| `argv` | required, non-empty array of strings; `argv[0]` the program, non-empty; no NUL. Each element is exactly one child argument -- never re-split, never seen by a shell |
| `host` | optional: `direct` (default; no shell on any OS) or `windows_cmd_shim` (an npm `.cmd` shim: Windows `cmd.exe /d /s /c "<line>"`, POSIX the program directly). For the shim, on every OS, an element holding `"`, `%`, `!` or a control character is refused; an element of `[A-Za-z0-9-_./:@+\]` is written bare, any other is wrapped in quotes (cmd.exe's `& \| < > ^ ( )` are literal inside) and refused when it ends in `\` |
| `commandLine` | REMOVED -- a request carrying it is a 400 naming PLAT-Q5; nothing is spawned for any refused body |

| Site | Spec |
|---|---|
| `ApiRoutes.cpp` POST `/internal/agent-processes` | decodes the argv, fills cwd/env from `workingDir`/`envOverrides`, `AgentSessionRegistry::start(CommandSpec)` -> `AgentProcess::spawn(CommandSpec)` (Windows renders once; POSIX execs `posix_argv`, no `/bin/sh` hop) |
| `RegistryProxyClient.cpp` `proxy_start` | takes a `CommandSpec`; a `command_line`-host spec (the `KAARNE_TEST_HARNESS_COMMAND` override) travels as `Platform::command_line_argv` (Windows: `split_windows_command_line`, POSIX: `/bin/sh -c`); a `script` host is refused |
| `ToolsOrchestrator.cpp` launch -> `registry_start` | the proxied branch sends the real spec (Claude: the spec the line builder rendered last; Codex: `CodexSessionLaunch::command`); the local branch still spawns its string, unchanged |

Windows bytes of every proxied Claude/Codex launch are unchanged.

## 3. Remaining (W1-C2 and later waves)

| Site | Why not in W1-C1 | Target |
|---|---|---|
| `AgentSessionRegistry.cpp:1583` start / `:1639` restart | take a string from ApiRoutes.cpp:8342/10365/11464 and ToolsOrchestrator.cpp:5356 (other lanes' files) | C2: registry takes a CommandSpec; callers pass `build_claude_command_spec` |
| `GitDiscovery.cpp:279/496/519` (wide literals) + POSIX `run_process` argv | POSIX arm uses `git -C <dir>` because posix_spawn has no portable chdir; a spec with `cwd` needs the W2 POSIX spawn | W2 |
| `ProcessSupervisor.cpp:1156` interrupt helper | inside the Windows spawn machinery (this slice may add the overload only) | Windows-only; POSIX needs none (W2: SIGINT to the direct child) |
| `Terminal.cpp:77` `build_wt_command`, `:109` cmd.exe fallback | Windows-only feature, wide-string API | W6 |
| `BuildJobStore.cpp` | no spawn site (stop/identity only; re-checked in W1-C2) | W2 (ProcessTable) |
