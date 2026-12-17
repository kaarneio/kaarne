// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Which model a Codex launch actually asks
// the app-server for. The model field is
// free text (launch form, roster editor, orchestrator(launch) `model`); a
// user can type the TUI's DISPLAY NAME "GPT-6-Sol", and thread/start would carry it
// verbatim -> 400 "The 'GPT-6-Sol' model is not supported when using Codex
// with a ChatGPT account" (the slug is "gpt-6-sol").
//
// Pure half (testable without a process): parsing a model/list page,
// resolving a requested name against it (slug, or case-insensitive
// slug/display name -> the canonical slug; anything else -> the provider's
// own refusal text), and reading the top-level `model` default out of
// ~/.codex/config.toml. Process half: a bounded `model/list` probe over the
// same AgentProcess/ProcessSeam spawn the session itself uses.
//
// ASSUMPTION (no live turn was spent; the real app-server's model/list shape
// is not in the evidence): modelled on the codex-cli app-server v2
// protocol -- request `model/list` {limit, includeHidden}, result
// {data:[{id, model, displayName, isDefault, hidden, ...}], nextCursor}.
// A probe that fails for ANY reason (codex missing, no model/list, malformed
// reply, timeout) is fail-open: the launch proceeds with the name as given
// and the provider's own 400 stays the backstop.

#include <chrono>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Orchestrator
{
    struct CodexModelInfo
    {
        std::string slug;         // the provider model id thread/start takes ("gpt-6-sol")
        std::string display_name; // the TUI label ("GPT-6-Sol"); rendering only, never sent
        bool is_default = false;
        bool hidden = false;
        // model/list `supportedReasoningEfforts[].reasoningEffort`
        // in advertised order (open strings -- "xhigh" included when the model
        // offers it). Empty = the entry advertised none (the caller falls back
        // to the fixed minimal|low|medium|high list).
        std::vector<std::string> supported_efforts;
        // model/list `defaultReasoningEffort` ("" = none advertised).
        std::string default_effort;
    };

    // One model/list result page ({data:[...], nextCursor}). Entries with no
    // usable slug are skipped; a result with no data array yields an error.
    struct CodexModelPage
    {
        std::vector<CodexModelInfo> models;
        std::string next_cursor; // empty = last page
    };
    [[nodiscard]] std::expected<CodexModelPage, std::string> parse_codex_model_list_page(std::string_view result_json);

    // ---- The advertised-effort cache --------------------------
    // Kaarne had no model/list cache (every launch probes and discards the
    // catalogue), so the smallest one: a process-wide, mutex-guarded map filled
    // by every SUCCESSFUL probe_codex_models (launch, respawn) and read by the
    // effort validators, which must not spawn a child (they run under the
    // dispatch lock / on a live effort change). A successful probe REPLACES the
    // map. nullopt = no entry for that model (cache empty, model not listed, or
    // the entry advertised no levels) -> the caller uses the fixed fallback list.
    // `model` matches a slug, else case-insensitively a slug or display name.
    void codex_model_cache_store(const std::vector<CodexModelInfo>& models);
    void codex_model_cache_clear();
    [[nodiscard]] std::optional<std::vector<std::string>> codex_advertised_efforts(std::string_view model);

    // The cache is persisted so a redeploy starts warm: every store writes
    // <kaarne_home_dir()>/codex-models-cache.json (a model/list-shaped page,
    // tmp + rename, best effort -- a failed write never fails a probe), and the
    // first cache read of a process whose memory was never populated loads it.
    // No DB, no schema. clear() empties memory and marks it loaded (the file is
    // not re-read); the forget hook below simulates a restart.
    [[nodiscard]] std::filesystem::path codex_model_cache_file();
    void codex_model_cache_forget_memory_for_tests();
    // A copy of the cached catalogue (empty = nothing known), for the read route.
    [[nodiscard]] std::vector<CodexModelInfo> codex_model_cache_snapshot();
    // The entry `model` resolves to (slug, else case-insensitive slug/display
    // name), nullopt when the cache has none.
    [[nodiscard]] std::optional<CodexModelInfo> codex_model_cache_find(std::string_view model);

    // codex_advertised_efforts, but a model with NO cache entry first fetches
    // model/list on demand (probe_codex_models: stores + persists). Bounded by
    // `timeout`; ONE in-flight fetch per model (a concurrent caller waits for the
    // leader, then re-reads the cache); a model still unknown after a fetch --
    // or a failed fetch -- is not re-fetched for 60 s. The internal mutexes are
    // never held across the probe, but it BLOCKS up to `timeout` and spawns a
    // child: the caller must not hold the dispatch lock (unlock_dispatch_for_
    // slow_io first). nullopt = unknown even after the fetch (fixed fallback).
    [[nodiscard]] std::optional<std::vector<std::string>> codex_advertised_efforts_fetching(std::string_view model,
        const std::string& command_line, const std::filesystem::path& cwd, std::string_view client_version,
        std::chrono::milliseconds timeout = std::chrono::seconds(10));
    // The same single-flight fetch for a cold WHOLE cache (the read route).
    void codex_model_cache_ensure_loaded(const std::string& command_line, const std::filesystem::path& cwd,
        std::string_view client_version, std::chrono::milliseconds timeout = std::chrono::seconds(10));

    // The provider's own refusal text for a model the account cannot use.
    [[nodiscard]] std::string codex_model_not_supported_message(std::string_view requested);

    // `requested` -> the canonical slug: exact slug, else case-insensitive
    // slug, else case-insensitive display name. Unknown -> the provider
    // refusal text, then the slugs that ARE available.
    [[nodiscard]] std::expected<std::string, std::string> resolve_codex_model(
        std::string_view requested, const std::vector<CodexModelInfo>& models);

    // Provider slugs are lowercase single tokens ("gpt-6-sol"); a name with an
    // uppercase letter or whitespace is a display label the TUI showed.
    [[nodiscard]] bool codex_model_looks_like_label(std::string_view model);

    // The top-level `model = "..."` of a config.toml (before the first
    // [table]); nullopt when absent/empty/not a string.
    [[nodiscard]] std::optional<std::string> codex_config_default_model(std::string_view toml_text);
    // Same reader for any top-level string key (`approval_policy`,
    // `sandbox_mode`, ...).
    [[nodiscard]] std::optional<std::string> codex_config_top_level_string(std::string_view toml_text, std::string_view key);

    // $CODEX_HOME, else <HOME|USERPROFILE>/.codex. Reads config.toml there.
    [[nodiscard]] std::filesystem::path codex_home_dir();
    [[nodiscard]] std::optional<std::string> read_codex_config_default_model();

    // ---- Launch policy parity ----------------
    // A Kaarne-launched Codex child ran approval=never +
    // read-only (CodexThreadOptions' hard-coded defaults) while the user's
    // .codex/config.toml says on-request / workspace-write, so it could neither
    // edit files nor ask. thread/start now carries the CONFIGURED policy.
    //
    // PRECEDENCE, per field (approval_policy, sandbox_mode independently):
    //   1. <cwd>/.codex/config.toml, found by walking up from the launch
    //      directory to the repo root (the project layer codex itself honours;
    //      a Kaarne-provisioned worktree gets one from provisioning);
    //   2. $CODEX_HOME|~/.codex/config.toml (the user layer);
    //   3. the safe default (read-only / never).
    // The agent profile has NO such field, so there is no profile layer. The first layer that SETS
    // a key decides it; a value outside the allow-list is NEVER passed through
    // or widened -- the safe default is used and a warning names the value.
    // A configured danger-full-access / never is passed through only because it
    // is the user's own explicit config.
    inline constexpr std::string_view kCodexDefaultApprovalPolicy = "never";
    inline constexpr std::string_view kCodexDefaultSandbox = "read-only";
    // The codex-cli 0.160.0 AskForApproval STRING enum: untrusted|on-request|never.
    // `on-failure` is rejected (thread/start refuses it) with a named warning + the safe
    // default. `granular` (a TOML table in 0.160) is NOT passed through: the policy is a
    // plain string in CodexThreadOptions / the proxy wire / agent_session.codex_approval_policy,
    // so a table needs a harness+route+schema change (out of scope) -> rejected with a
    // "not supported yet" warning. No version gate: the CLI version is only known after
    // initialize, long after the policy is resolved, so 0.160.0 semantics apply.
    [[nodiscard]] bool codex_approval_policy_valid(std::string_view value); // untrusted|on-request|never
    // True when a config.toml sets approval_policy as a table (inline `{...}`, dotted key, or
    // an `[approval_policy...]` header) -- i.e. the 0.160 `granular` form.
    [[nodiscard]] bool codex_config_approval_policy_is_table(std::string_view toml_text);
    [[nodiscard]] bool codex_sandbox_mode_valid(std::string_view value);    // read-only|workspace-write|danger-full-access
    struct CodexLaunchPolicy
    {
        std::string approval_policy{kCodexDefaultApprovalPolicy};
        std::string sandbox{kCodexDefaultSandbox};
        // "project" | "user" | "default" -- which layer decided each field.
        std::string approval_source = "default";
        std::string sandbox_source = "default";
        std::vector<std::string> warnings; // rejected values; surfaced on the launch response
    };
    // Pure half: `project_toml` / `user_toml` are file texts (empty = absent).
    [[nodiscard]] CodexLaunchPolicy resolve_codex_launch_policy(std::string_view project_toml, std::string_view user_toml);
    // I/O half: reads the two layers for a launch directory.
    [[nodiscard]] CodexLaunchPolicy read_codex_launch_policy(const std::filesystem::path& cwd);
    // A resume/respawn re-reads the layers like a launch (`fs`), then,
    // per field, the policy the session was LAUNCHED with (agent_session.
    // codex_approval_policy / codex_sandbox, v93) replaces a value only the
    // DEFAULT layer decided -- a reaped worktree loses its provisioned
    // config.toml, which must not silently drop the session to never/read-only.
    // An explicit project/user value still wins; an absent row value, or one
    // outside the allow-list above, never passes through (`fs` stays). A field
    // taken from the row reports source "row". Pure.
    [[nodiscard]] CodexLaunchPolicy resolve_resume_launch_policy(const CodexLaunchPolicy& fs,
        const std::optional<std::string>& row_approval_policy, const std::optional<std::string>& row_sandbox);

    // The installed codex-cli version out of the app-server's initialize
    // result `userAgent` ("<originator>/<version> (<os>; <arch>) ..."), e.g.
    // "kaarne/0.173.0 (Windows 10.0.26300; x86_64) xterm-256color (kaarne; 1.0)" -> "0.173.0".
    // nullopt when no `<name>/<semver-ish>` token leads it (a stand-in's
    // "fake-codex" has none). ASSUMPTION: the live initialize response shape is
    // not in the evidence; this follows the codex-cli user-agent format
    // (originator/version) and degrades to nullopt, never to a wrong value.
    [[nodiscard]] std::optional<std::string> codex_cli_version_from_user_agent(std::string_view user_agent);

    // True when `toml_text` has a real `[mcp_servers.kaarne]` table header (the
    // active key only: a table under the old key does not count):
    // whitespace around the dots/brackets and quoted key parts are tolerated
    // (`[ mcp_servers . "kaarne" ]`, trailing `# comment`); a commented-out line,
    // `[mcp_servers.kaarneX]`, `[[mcp_servers.kaarne]]` and the text inside a value
    // are not. (A header-looking line inside a multi-line string is not told apart.)
    [[nodiscard]] bool codex_config_declares_kaarne_mcp(std::string_view toml_text);

    // Result of find_codex_kaarne_mcp_config: `path` is the config.toml that
    // declares the table (empty when !found).
    struct CodexKaarneMcpConfig
    {
        bool found = false;
        std::filesystem::path path;
    };
    // Is there a `.codex/config.toml` declaring `[mcp_servers.kaarne]` at or above
    // `dir`, and which file? The same walk as read_codex_launch_policy (nearest
    // first, stops after the repo root, bounded), but it keeps walking past a
    // config that lacks the table. Pure filesystem read; the user-level
    // $CODEX_HOME config is not part of the walk.
    [[nodiscard]] CodexKaarneMcpConfig find_codex_kaarne_mcp_config(const std::filesystem::path& dir);

    // A Codex session outside a Kaarne-provisioned worktree or quick-chat dir
    // has no Kaarne-provisioned MCP server or AGENTS.md from provisioning (such
    // launches landed in the primary checkout). Returns the visible
    // launch line, or nullopt when `working_dir` resolves under
    // central_worktrees_root() or central_quick_chat_root(). When a walk-up
    // project config declares [mcp_servers.kaarne] (find_codex_kaarne_mcp_config)
    // the line is informational -- it names that file and says it is not
    // Kaarne-provisioned -- and does not claim the MCP server is missing; with
    // none found it names what is missing. A WARNING only.
    [[nodiscard]] std::optional<std::string> codex_launch_directory_warning(const std::filesystem::path& working_dir);

    // Spawns `command_line`, runs initialize -> initialized -> model/list
    // (following nextCursor, bounded), and kills the child. Error = the probe
    // itself failed (callers treat that as fail-open).
    [[nodiscard]] std::expected<std::vector<CodexModelInfo>, std::string> probe_codex_models(
        const std::string& command_line, const std::filesystem::path& cwd, std::string_view client_version,
        std::chrono::milliseconds timeout = std::chrono::seconds(20));

    // True for a Claude model name (`claude-*`, or the opus/sonnet/haiku aliases
    // with an optional `[1m]`-style suffix) -- never a valid Codex slug.
    [[nodiscard]] bool looks_like_claude_model(std::string_view model);

    // The one call both launch routes make, BEFORE anything is spawned for
    // the session. Empty `requested` -> the config.toml default slug (or ""
    // = omit the field; a config default is the slug Codex itself accepts, so
    // it is not re-validated). Non-empty -> probe + resolve: the canonical
    // slug, or Error with the provider message (launch refused).
    //
    // A FAILED probe (or an empty catalogue) cannot verify the name. It is
    // refused (Error) when `refuse_unverified` is set -- a gate-bearing role's
    // launch -- or when the name looks like a Claude model (a profile's Claude
    // model must never reach Codex). Otherwise `requested` passes through
    // unchanged and `*unverified_note` (when given) says so, for the caller to
    // log and surface on the session's launch result.
    [[nodiscard]] std::expected<std::string, std::string> resolve_codex_launch_model(std::string_view requested,
        const std::string& command_line, const std::filesystem::path& cwd, std::string_view client_version,
        bool refuse_unverified = false, std::string* unverified_note = nullptr);
} // namespace kaarne::Orchestrator
