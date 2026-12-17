// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The `.mcp.json` merge convention, factored out of
// KaarneIndex.cpp's `run_init` (`kaarne-index --init`) so `kaarne setup`
// (SetupWizard.cpp, in the Kaarne executable) can write the identical
// shape without a second, drifting implementation: reuse
// kaarne-index --init's existing writer/merge logic rather than
// duplicating it. `kaarne-index --init`
// itself now calls write_mcp_json_stdio below instead of carrying the
// logic inline.

#include <cstddef>
#include <filesystem>
#include <expected>
#include <optional>
#include <string>
#include <vector>

namespace kaarne
{
    // Local/stdio role (today's dogfood shape — MCP spawns the binary
    // directly via path): an existing `mcpServers.kaarne` entry gains/
    // updates its `env.KAARNE_PROJECT_ROOT` key (and `env.KAARNE_REPO_ROOT`
    // too, when `repo_root` is non-empty); every other field (`command`,
    // `args`, `type`, other env vars) is preserved untouched. A missing
    // `.mcp.json`, or a missing/non-object `kaarne` entry, gets a minimal
    // stdio stub instead of an error — `command` names what to put there
    // since this function has no reliable way to know where the real
    // Kaarne binary lives on the caller's PATH.
    //
    // `repo_root`: a session's own
    // working location (`project_root`) and the shared repo its database
    // lives under (`repo_root`) are two distinct things, not one — a
    // worktree's project_root is its own path, but its repo_root is the
    // repo it was created FROM. `kaarne-index --init`,
    // `kaarne setup` and a quick-chat scratch dir pass the data root's holder
    // here when the database is not under the project (own_database_root_env,
    // generated_config_repo_root; ProjectRoot.hpp). An empty `repo_root`
    // deliberately does NOT write/clear KAARNE_REPO_ROOT at all, so `resolve_database_path`'s own KAARNE_PROJECT_ROOT
    // fallback covers it.
    [[nodiscard]] std::expected<void, std::string> write_mcp_json_stdio(
        const std::string& mcp_json_path, const std::string& project_root, const std::string& command, const std::string& repo_root = "");

    // The two roots the kaarne stdio entry of an existing .mcp.json holds -- the
    // entry write_mcp_json_stdio would update, each value under its KAARNE_ name. Empty strings for a
    // missing file, entry or key, a non-string value, or unreadable JSON. `repo_root` is exactly
    // what write_mcp_json_stdio keeps when it is called with an empty repo_root.
    struct McpJsonStdioRoots
    {
        std::string project_root;
        std::string repo_root;
    };
    [[nodiscard]] McpJsonStdioRoots read_mcp_json_stdio_roots(const std::string& mcp_json_path);

    // Refresh only Codex's Kaarne MCP tables. Other project settings and MCP
    // servers remain byte-for-byte intact; no daemon credential is written.
    //
    // Owned keys (regenerated on every call): [mcp_servers.<key>] command/cwd/
    // startup_timeout_sec/tool_timeout_sec/env_vars, [mcp_servers.<key>.env]
    // KAARNE_PROJECT_ROOT/KAARNE_REPO_ROOT, and approval_mode inside each
    // [mcp_servers.<key>.tools.<t>] of an approved tool. Any OTHER key or table
    // under mcp_servers.<key>.* survives a re-provision untouched.
    // `env_vars` lists NAMES only (KAARNE_AGENT_SESSION_ID, KAARNE_AGENT_ROLE,
    // KAARNE_DAEMON_URL, KAARNE_DAEMON_TOKEN); no value is ever written.
    // The 4-argument form approves the tool names published through
    // set_codex_approved_tool_names (empty = no approval tables, fail-closed);
    // the 5-argument form takes the list explicitly (hermetic tests).
    [[nodiscard]] std::expected<void, std::string> write_codex_config_stdio(
        const std::string& config_path, const std::string& project_root, const std::string& command,
        const std::string& repo_root);
    [[nodiscard]] std::expected<void, std::string> write_codex_config_stdio(
        const std::string& config_path, const std::string& project_root, const std::string& command,
        const std::string& repo_root, const std::vector<std::string>& approved_tools);

    // CODEX-RULES-PACKAGED: the Codex guard rules are NOT tracked in the
    // repository. They ship in the release package (codex/rules/kaarne-guard.rules, beside codex/config.toml.example)
    // and are written into `<project_dir>/.codex/rules/` wherever kaarne writes a Codex project config.
    //
    // Source: `<install_dir>/codex/rules/kaarne-guard.rules` (the installed package, resolved the way the guard hooks
    // are: guard_hook_command), else `<dev_root>/packaging/codex/rules/kaarne-guard.rules` for the first dev root
    // that has it (a source checkout). Target: `<project_dir>/.codex/rules/kaarne-guard.rules`.
    //   written       the target was missing or its bytes differed; it now holds the source's bytes.
    //   unchanged     the target already holds the source's bytes (nothing is touched, mtime included).
    //   source_missing  no source was found; nothing was written (the caller proceeds and says so).
    //   failed        the target could not be written (`detail` says why); the caller proceeds and says so.
    enum class CodexRulesStatus
    {
        written,
        unchanged,
        source_missing,
        failed,
    };
    struct CodexRulesResult
    {
        CodexRulesStatus status = CodexRulesStatus::source_missing;
        std::filesystem::path target;
        std::filesystem::path source; // empty for source_missing
        std::string detail;           // failed: the reason; source_missing: where it looked
    };
    inline constexpr const char* kCodexRulesFileName = "kaarne-guard.rules";
    [[nodiscard]] CodexRulesResult provision_codex_rules(
        const std::filesystem::path& project_dir, const std::filesystem::path& install_dir,
        const std::vector<std::filesystem::path>& dev_roots);
    // The same with `install_dir` = the directory of this process's own executable (Platform::self_exe).
    [[nodiscard]] CodexRulesResult provision_codex_rules(
        const std::filesystem::path& project_dir, const std::vector<std::filesystem::path>& dev_roots);
    // The one-line report both launch routes surface (never silent): "Codex guard rules: <path> written|unchanged|...".
    [[nodiscard]] std::string describe_codex_rules(const CodexRulesResult& result);

    // Layering seam: this file is also linked into kaarne-index (kaarne_core only,
    // never kaarne_mcp) and is called from kaarne_orchestrator, both of which sit
    // below the MCP tool registry. Server::Server publishes the registered tool
    // names here (thread-safe, idempotent: every Server publishes the same
    // list), so the approval tables are generated from the registry, never
    // hand-kept.
    void set_codex_approved_tool_names(std::vector<std::string> names);
    [[nodiscard]] std::vector<std::string> codex_approved_tool_names();

    // The daemon-coordinate
    // propagation fix, and the ONLY channel it uses for the secret half
    // of it. STEP 1 found the nested per-session kaarne.exe reading
    // KAARNE_DAEMON_URL/KAARNE_DAEMON_TOKEN (Server.cpp) can't reliably
    // depend on env_overrides surviving from the daemon's CreateProcessW
    // call all the way through Claude Code's own (out-of-repo,
    // unverifiable from here) stdio MCP child-spawn. write_mcp_json_stdio
    // ABOVE was the first design considered for delivering these two
    // values instead — writing them into `.mcp.json`'s own "env" block —
    // but that was rejected on security
    // grounds: `.mcp.json` is the one file every provisioning path already
    // touches, and while THIS repo's own .gitignore happens to exclude it
    // today, a fix that puts a live bearer credential into a file whose
    // git-safety depends on .gitignore staying correct forever, in every
    // repo this pattern gets dogfooded into, is a needless hazard for
    // zero benefit — this sidecar sidesteps the question entirely.
    // `<worktree_path>/.kaarne/daemon.json` (a plain `{"daemon_url": ...,
    // "daemon_token": ...}` object) is read back by Server::create
    // (Server.cpp) ONLY when the env vars themselves came up empty for a
    // nested process, via a path derived from KAARNE_PROJECT_ROOT alone
    // (already reliably in `.mcp.json`'s env block, unrelated to this
    // task, and NOT itself a secret) — no pointer of any kind needs to go
    // into `.mcp.json`, so this task's provisioning changes never touch
    // that file's contents at all. `.kaarne/` is ALSO in this repo's own
    // .gitignore (a second, independent reason this file can never be
    // accidentally committed), but the real safety property is simpler
    // than either .gitignore line: this function is the ONLY place that
    // ever writes the token to disk, and it is never called with a path
    // under a location this codebase asks git to track.
    // A no-op (returns success without writing anything) when `daemon_url`,
    // `daemon_token`, AND `primary_checkout_root` are all empty — the
    // "nothing to hand down" convention every provisioning call site with
    // no daemon coordinates already relies on (kaarne-index --init,
    // SetupWizard, and any caller that runs with no HTTP dashboard at all).
    //
    // `primary_checkout_root` —
    // the fourth field this sidecar now carries,
    // default "" (unchanged behavior for every one of this function's
    // pre-existing call sites, none of which pass it). This is THIS
    // daemon's own resolved primary checkout root (Server.cpp's own
    // startup "KAARNE_PROJECT_ROOT is known" signal — never KAARNE_REPO_ROOT,
    // which names the shared repo a session's DATABASE is bound to, not
    // necessarily an actual git checkout on disk), handed down read-only so
    // a nested process that cannot identify a primary checkout from its OWN
    // environment (ToolsGit.cpp's primary_checkout_root(): neither
    // KAARNE_PROJECT_ROOT nor KAARNE_REPO_ROOT resolves to a real git
    // checkout — the quick-chat scratch-dir shape)
    // has one more, daemon-served place to consult before
    // failing closed. Merge, not overwrite: an empty `primary_checkout_root`
    // here does NOT clear a value a previous call already wrote to this
    // same sidecar (same for `daemon_url`/`daemon_token` — see the .cpp for
    // why this is safe for every existing caller), so a later, unrelated
    // refresh of just the daemon coordinates (e.g. HttpServer.cpp's
    // periodic backfill, which never learned about this field) can never
    // silently erase it.
    [[nodiscard]] std::expected<void, std::string> write_daemon_sidecar(
        const std::string& worktree_path, const std::string& daemon_url, const std::string& daemon_token,
        const std::string& primary_checkout_root = "");

    // The daemon's OWN boot
    // refresh of the user-profile sidecar. `home_dir` is
    // Orchestrator::kaarne_home_dir() (`%USERPROFILE%\.kaarne`, or $KAARNE_HOME):
    // the file written is `<home_dir>/daemon.json` -- exactly what a nested
    // process whose cwd is the profile reads as `./.kaarne/daemon.json`.
    // Unlike write_daemon_sidecar this is a FULL overwrite (no merge): the
    // daemon is the only legitimate author of that file, and a field a
    // previous author left behind (a test daemon's url/token, a foreign
    // primary_checkout_root) must not survive a restart. Same atomic
    // tmp+rename write and test-only write guard seam as write_daemon_
    // sidecar. A no-op when `home_dir`, `daemon_url` or `daemon_token` is empty.
    [[nodiscard]] std::expected<void, std::string> write_home_daemon_sidecar(
        const std::filesystem::path& home_dir, const std::string& daemon_url, const std::string& daemon_token);

    // True iff `dir` IS the raw user profile directory (%USERPROFILE% or
    // $HOME, resolved and compared the same way the guard seam below
    // compares paths). write_daemon_sidecar declines such a target: the
    // profile's own `.kaarne/daemon.json` is authored only by
    // write_home_daemon_sidecar at daemon boot.
    [[nodiscard]] bool daemon_sidecar_dir_is_raw_profile(const std::filesystem::path& dir);

    // The read-side counterpart to
    // write_daemon_sidecar just above, factored out here so it has exactly
    // ONE implementation shared by every caller that needs to re-consult a
    // sidecar AFTER startup: Server::refresh_nested_daemon_coords()
    // (Mcp/Server.cpp, called at the start of orchestrator(launch)) and
    // RegistryProxyClient.cpp's own bounded 401/connection-refused retry
    // (a proxy call's own one-shot recovery, independent of Server's
    // cache). Both need "read back whatever `<dir>/.kaarne/daemon.json`
    // currently says" with no candidate-selection logic of their own —
    // that stays each caller's job (which directory to try, and in what
    // order); this is deliberately NOT Server.cpp's own read_daemon_
    // sidecar/read_daemon_sidecar_at (its cwd-first startup-time candidate
    // order predates this task, is unrelated, and stays exactly as it
    // was — this is a new, second, narrower helper, not a replacement).
    // Empty result (both fields nullopt) on ANY failure — a missing `dir`,
    // a missing file, an unreadable one, malformed JSON, or wrong field
    // types — same silent, best-effort contract write_daemon_sidecar's own
    // siblings already use: a refresh path must never make an ordinary
    // tool call noisier than simply finding nothing new.
    struct DaemonSidecarCoords
    {
        std::optional<std::string> daemon_url;
        std::optional<std::string> daemon_token;
        // The read-side counterpart of write_daemon_sidecar's own new
        // parameter above. Same "empty on any failure" contract as the two
        // fields above.
        std::optional<std::string> primary_checkout_root;
    };

    [[nodiscard]] DaemonSidecarCoords read_daemon_sidecar(const std::string& dir);

    // Test-only seam: counts every real attempt read_
    // daemon_sidecar makes to open `<dir>/.kaarne/daemon.json` (whether or
    // not the file actually exists) — never consulted by any production
    // code path, so it costs nothing outside a test that wants to prove
    // "no extra file reads happen on an unchanged sidecar" without
    // guessing from timing. Monotonically increasing for the process's
    // whole life; a test snapshots it before/after the operation under
    // test and compares the delta, never the absolute value.
    [[nodiscard]] std::size_t daemon_sidecar_read_attempts_for_tests();

    // The test-only WRITE-side guard seam, next to the read-side counter
    // above. Every write_daemon_sidecar call classifies its target
    // directory: is it under the process temp dir, KAARNE_TEST_ROOT or
    // KAARNE_HOME (the roots every kaarne_tests run is already required to
    // isolate under -- tests/support/env_isolation_guard.hpp)? A write
    // anywhere else bumps a counter (and remembers the last offending
    // directory) that tests/support/hermetic_home_guard.cpp's doctest
    // listener asserts is still zero at the end of every test case. This is
    // the class of bug that once rewrote a developer's real
    // %USERPROFILE%\.kaarne\daemon.json (a test daemon's url/token) -- KAARNE_
    // HOME never redirects the sidecar, only the working_dir does. Never
    // consulted by production code paths; costs one env read + one path
    // compare per sidecar write.
    //
    // Pure classifier, exposed so it can be unit tested on path strings
    // alone (no filesystem write anywhere): true iff `dir` resolves at or
    // strictly under at least one of `allowed_roots` (both sides
    // weakly_canonical'd; case-insensitive on Windows). Empty `dir` and an
    // empty allowed_roots list are both "not scoped".
    [[nodiscard]] bool daemon_sidecar_dir_is_test_scoped(
        const std::filesystem::path& dir, const std::vector<std::filesystem::path>& allowed_roots);

    // Classify `dir` against the live process roots (temp_directory_path,
    // KAARNE_TEST_ROOT, KAARNE_HOME) and count it when NOT scoped. Called by
    // write_daemon_sidecar itself; also callable directly by a test that
    // wants to prove the guard fires WITHOUT touching a real path (it only
    // classifies -- it never creates or writes anything).
    void note_daemon_sidecar_write_target(const std::filesystem::path& dir);

    // Monotonic-until-reset count of sidecar writes whose directory was not
    // test-scoped, and the last such directory ("" if none).
    [[nodiscard]] std::size_t daemon_sidecar_writes_outside_test_roots_for_tests();
    [[nodiscard]] std::string daemon_sidecar_last_outside_write_for_tests();
    // Zeroes both -- only for a test that deliberately provoked the guard.
    void reset_daemon_sidecar_outside_writes_for_tests();
    // Extra directories the seam treats as test-scoped IN ADDITION to
    // temp/KAARNE_TEST_ROOT/KAARNE_HOME -- tests/support/hermetic_home_guard.cpp
    // registers the test process's own launch cwd (the build dir, where dozens
    // of real-spawn cases legitimately use current_path() as their working dir)
    // unless that cwd IS the real profile directory.
    void add_daemon_sidecar_test_scoped_root_for_tests(const std::filesystem::path& root);

    // Client role (an MCP client pointing at an existing kaarne server —
    // the "team shape" web/views/members.js's own token panel documents):
    // an existing `mcpServers.kaarne` entry gains/updates only its `url`
    // and `headers.Authorization` fields; every other field is preserved
    // untouched. A missing/non-object `kaarne` entry gets a minimal
    // `{"type": "http", "url": ..., "headers": {"Authorization": "Bearer
    // ${<token_env_var>}"}}` stub. `token_env_var` names the environment
    // variable the header interpolates (conventionally "KAARNE_TOKEN") —
    // the literal token itself is never written to disk by this function,
    // matching the dashboard's own token panel, which shows the raw
    // secret once and writes only the env-var reference into the JSON.
    [[nodiscard]] std::expected<void, std::string> write_mcp_json_http(
        const std::string& mcp_json_path, const std::string& server_url, const std::string& token_env_var);
} // namespace kaarne
