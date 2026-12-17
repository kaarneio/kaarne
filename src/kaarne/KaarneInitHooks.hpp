// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace kaarne
{
    // The interpreter every registered hook command starts with. A named constant so
    // the tests that pin the registration string do not each carry a literal shell invocation.
    inline constexpr std::string_view kGuardHookInterpreter = "bash";

    // The `command` string a guard/denial hook is registered with.
    // Always `bash "<script>"` (never the bare path: the registration must not depend on the script's mode
    // bit, which a git archive / Windows checkout loses; the scripts are also committed 100755).
    // `<script>` is the INSTALLED-PACKAGE copy `<install_dir>/hooks/<script_name>` (forward slashes, so Git
    // Bash on Windows accepts it) when that file exists -- package-release.{sh,ps1} ship packaging/hooks/
    // there -- and otherwise the in-repo `${CLAUDE_PROJECT_DIR}/packaging/hooks/<script_name>` (in-repo dev,
    // foreign installs without the hooks dir). `install_dir` empty means "no installed package".
    [[nodiscard]] std::string guard_hook_command(std::string_view script_name, const std::filesystem::path& install_dir);

    // The same, with `install_dir` = the directory of this process's own executable (Platform::self_exe).
    [[nodiscard]] std::string guard_hook_command(std::string_view script_name);

    // kaarne-init grows a --hooks option writing the digest/capture/steering
    // hook block alongside the .mcp.json it already writes. Factored out of
    // KaarneIndex.cpp (the
    // same KaarneIndexRemote.cpp/AdminCli.cpp pattern: exe-only logic
    // exposed as a free function so kaarne_tests can call it directly
    // against a real temp file, no subprocess needed) rather than left
    // `static` inside run_init.
    //
    // `UserPromptSubmit` is the spine now (the only hook event that
    // reliably has an MCP client — see this function's own .cpp comment):
    // writes a `digest` entry (serve) and a `session_touch` entry (capture)
    // there. `SessionStart`'s own `digest` entry stays as a bonus path, now
    // also carrying `sessionId`/`trigger` so it shares the same
    // once-per-sitting guard. `SessionEnd`'s old `remember`-based capture
    // entry is REMOVED if present — the one subtractive edit this function
    // makes, matching only its own previously-written entry, never an
    // unrelated SessionEnd hook a user wrote. A `PreToolUse` block gets two
    // `nudge` entries (memory-category, search-category) — the PreToolUse
    // steering addendum.
    //
    // Merges additively into `settings_path`'s `hooks.*` arrays — existing
    // entries for other tools/plugins are preserved, and re-running this is
    // idempotent (a (server, tool[, discriminator]) entry already present is
    // updated in place, not duplicated). Scope, three shapes (workspace-only
    // is the shape that fits a project of several repos under ONE
    // workspace, where a composed "workspace/repo" key would name a repo
    // that was never indexed): `workspace` +
    // `repo_key` both non-empty bakes canonical "workspace/repo_key" into
    // the scoped hooks' `input.repo`; `workspace` alone bakes
    // `input.workspace` into them (the digest's/session_touch's own
    // workspace tier); both empty omits scoping entirely, falling back to
    // the tools' documented "globally-scoped only" behavior — an honest
    // degraded install, not a broken one. `repo_key` without `workspace` is
    // refused (a repo key alone can't be made canonical). Every `digest`
    // hook always carries `hookOutput: true` — without the hook-decision
    // JSON envelope it produces, Claude Code records the brief as hook
    // stdout and injects none of it. Creates `settings_path`'s parent
    // directory if needed. Returns the process exit code (0 = success, 1 =
    // any failure — malformed existing JSON, bad scope arguments, or the
    // file couldn't be written).
    //
    // `include_guard`
    // — false everywhere this function was called before that task
    // (`kaarne-index --init --hooks`'s own human-invoked CLI install onto a
    // PRIMARY checkout's own settings.json, and any pre-existing test): a
    // human's own root session must never be guarded against ITS OWN
    // checkout — only a spawned WORKER's worktree gets this. When true, an
    // additional `PreToolUse` group (matcher "^Bash$", `type: "command"`)
    // is added calling `${CLAUDE_PROJECT_DIR}/packaging/hooks/kaarne-guard-
    // git.sh` — that script is a tracked repo file, so a fresh `git
    // worktree add` already checks it out at the same relative path in
    // every worktree; no copy/generate manifest entry needed for it. The
    // script itself reads KAARNE_AGENT_ROLE/KAARNE_PROJECT_ROOT from its own
    // process environment at hook-fire time (set at spawn — Tools
    // Orchestrator.cpp's launch action, ApiRoutes.cpp's launch/respawn
    // sites) — nothing about WHICH role will eventually launch into this
    // worktree needs to be known at provisioning time, so this stays a
    // static, role-agnostic entry. Idempotent like every other block here:
    // matched by (type="command", command contains either file name), not
    // duplicated on a re-run; an entry naming the old file is re-pointed.
    //
    // Provisioning no longer relies on this `include_guard` path — see
    // write_claude_guard_hooks below for why it never fired.
    [[nodiscard]] int write_claude_settings_hooks(
        const std::string& settings_path, const std::string& workspace, const std::string& repo_key, bool include_guard = false);

    // Merges ONLY the PreToolUse guard groups (the same shapes
    // write_claude_settings_hooks' include_guard writes: matcher "^Bash$" →
    // "${CLAUDE_PROJECT_DIR}/packaging/hooks/kaarne-guard-git.sh" when
    // `git_guard`, matcher "^(Bash|PowerShell)$" → ".../kaarne-guard-kill.sh"
    // when `kill_guard`) into `settings_path`, preserving every other key
    // and hook group already there, creating the file (and its parent
    // directory) if absent. Idempotent per guard (has_command_hook's
    // needle). Refuses — returns the reason, leaves the file untouched — if
    // the existing file is not a JSON object or its hooks/PreToolUse have
    // the wrong type.
    //
    // WHY IT EXISTS: the only other writer of the guard entries
    // was the `.claude/settings.json` generator in Worktree.cpp's
    // provisioning manifest, and that generator only runs when the primary
    // checkout has NO settings.json of its own to copy — which it always
    // has (the file is untracked, so provisioning copies the
    // user's own file verbatim). Result: no worker session ever had the
    // guard. provision_worktree now calls this unconditionally against the
    // worktree's own `.claude/settings.local.json` (per-worktree, untracked,
    // merged by Claude Code with settings.json's hooks).
    //
    // STATIC ALLOWLIST NOTE (scope (e)): the primary
    // checkout's `.claude/settings.json` allows `Bash(git -C C:\Projects\app merge *)`
    // for every session that inherits it — Claude Code settings have no
    // per-role scope here and nothing in Kaarne's launch path passes per-
    // role permission rules (agent_profile.allowed_tools gates Kaarne MCP
    // tools only), so that allowlist string is necessarily broad. The
    // enforcement is this PreToolUse guard (runs BEFORE permission rules;
    // exit 2 blocks even an allowlisted command): only a Verifier's
    // attested `merge --ff-only` or the Chief gets through.
    [[nodiscard]] std::expected<void, std::string> write_claude_guard_hooks(
        const std::string& settings_path, bool git_guard, bool kill_guard);

    // Classifier hits beyond the `merge --ff-only` denials (a Verifier's
    // read-only `git merge-base`+`git log` combo, an Implementer's `git add`
    // naming a "Schema"-matched file) were otherwise visible only to a Lead
    // reading the denied worker's own transcript prose after the fact. Claude Code's
    // `PermissionDenied` hook fires whenever ITS OWN auto-mode classifier
    // (not either of the two Kaarne guard scripts above — those run
    // PreToolUse, before the classifier ever sees the call, and exit 2
    // themselves) refuses a tool call; this merges ONE such group into
    // `settings_path`, no matcher (fires for every denied tool — the whole
    // point is visibility into what the classifier itself chose to block,
    // sight unseen), `type: "command"` for the same reason the two guards
    // above are command hooks: it has to run even with this session's own
    // nested Kaarne MCP server unreachable, and PermissionDenied additionally
    // has no MCP-tool-call semantics at all (nothing was ever allowed to
    // execute). The script (packaging/hooks/kaarne-report-denial.sh) reads
    // the event JSON off stdin and POSTs {sessionId, toolName, toolInput,
    // reason, timestamp} to POST /internal/permission-denials — a dumb
    // audit trail only, same posture as kaarne-guard-git.sh's own
    // post_guard_log (never a second gate; the classifier's own denial
    // already happened by the time this fires). Idempotent (has_command_hook
    // needle: either file name), same "merge into whatever's there,
    // create the file/parent dir if absent" contract as
    // write_claude_guard_hooks. Home is `settings.local.json`, NOT
    // `settings.json` — settings.local.
    // json is the only home that actually reaches a worker (see write_
    // claude_guard_hooks' own WHY IT EXISTS above: the settings.json
    // generator in Worktree.cpp's manifest never runs in practice, because
    // provisioning copies the primary's own untracked settings.json
    // instead) — this follows that same registration pattern.
    [[nodiscard]] std::expected<void, std::string> write_claude_denial_hook(const std::string& settings_path);
} // namespace kaarne
